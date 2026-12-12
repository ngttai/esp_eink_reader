#include "diag.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "platform/platform.hpp"
#include "radio.hpp"

namespace {

const char *TAG = "diag";
constexpr size_t LOST = 8 * 1024;        // this much more gone: dump
constexpr size_t BIG = 2048;             // blocks listed in a dump; under it: "small"
constexpr int MAX_BLOCKS = 96;
constexpr int MAX_SMALL = 4096;          // small blocks remembered (addresses, in PSRAM)
constexpr int MAX_SIZES = 32;            // distinct sizes counted among the new small blocks
constexpr int MAX_SAMPLES = 24;          // new small blocks printed
constexpr int SAMPLES_PER_SIZE = 3;
constexpr int SAMPLE_BYTES = 24;
constexpr uint32_t POLL_MS = 60 * 1000;
constexpr uint32_t LINE_MS = 10 * 60 * 1000;

struct Mark {
    const char *what;
    size_t free;
};
Mark s_marks[8];
portMUX_TYPE s_marks_mux = portMUX_INITIALIZER_UNLOCKED;

// Requests from other tasks, served by diag_poll() in the UI loop while the panel is idle: walking the heap holds
// its lock with interrupts off, and a walk during a refresh starved the LCD stream ("line buffer underrun").
std::atomic<const char *> s_req_snap{nullptr}; // session start: remember the small blocks
std::atomic<const char *> s_req_diff{nullptr}; // session end: what small blocks are new
std::atomic<const char *> s_req_dump{nullptr}; // full dump
TaskHandle_t s_ui_task;

struct Block {
    uintptr_t addr;
    uint32_t size;
};
struct SizeCount {
    uint32_t size, count;
};
struct Sample {
    uintptr_t addr;
    uint32_t size;
    uint8_t bytes[SAMPLE_BYTES];
};

// Filled under the heap lock: no allocation, no logging there.
struct Walk {
    Block big[MAX_BLOCKS];
    int big_count;
    uint32_t big_skipped;
    uint32_t used_bytes, used_count;
    uint32_t bucket_count[6], bucket_bytes[6]; // <=16, <=32, <=64, <=128, <=512, <2048
    uintptr_t *cur;                            // small block addresses (PSRAM, MAX_SMALL)
    int cur_count;
    bool cur_full;
    uint32_t new_count, new_bytes;             // small blocks not in the base
    SizeCount sizes[MAX_SIZES];
    int size_count;
    Sample samples[MAX_SAMPLES];
    int sample_count;
};
Walk s_walk;
uintptr_t *s_base;     // sorted small block addresses at the last snapshot (PSRAM, MAX_SMALL)
int s_base_count = -1; // -1: none yet
const char *s_base_what = "";
uint32_t s_base_ms;

size_t s_idle_best;    // most internal RAM free seen with the radio idle
size_t s_idle_dumped;  // free at the last idle dump (0: none since the best)
uint32_t s_poll_ms, s_line_ms;

size_t internal_free() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }
uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

int bucket(size_t size)
{
    static constexpr size_t top[] = {16, 32, 64, 128, 512};
    for (int i = 0; i < 5; ++i) {
        if (size <= top[i]) {
            return i;
        }
    }
    return 5;
}

bool in_base(uintptr_t addr)
{
    return s_base_count > 0 && std::binary_search(s_base, s_base + s_base_count, addr);
}

void note_new(uintptr_t addr, size_t size)
{
    Walk &w = s_walk;
    ++w.new_count;
    w.new_bytes += size;
    int same = 0;
    for (int i = 0; i < w.size_count; ++i) {
        if (w.sizes[i].size == size) {
            same = static_cast<int>(++w.sizes[i].count);
            break;
        }
    }
    if (same == 0 && w.size_count < MAX_SIZES) {
        w.sizes[w.size_count++] = {static_cast<uint32_t>(size), 1};
        same = 1;
    }
    if (same <= SAMPLES_PER_SIZE && w.sample_count < MAX_SAMPLES) {
        Sample &s = w.samples[w.sample_count++];
        s.addr = addr;
        s.size = static_cast<uint32_t>(size);
        std::memset(s.bytes, 0, sizeof(s.bytes));
        std::memcpy(s.bytes, reinterpret_cast<const void *>(addr), std::min<size_t>(size, SAMPLE_BYTES));
    }
}

bool walker(walker_heap_into_t, walker_block_info_t block, void *)
{
    if (!block.used) {
        return true;
    }
    Walk &w = s_walk;
    const auto addr = reinterpret_cast<uintptr_t>(block.ptr);
    w.used_bytes += block.size;
    ++w.used_count;
    if (block.size >= BIG) {
        if (w.big_count < MAX_BLOCKS) {
            w.big[w.big_count++] = {addr, static_cast<uint32_t>(block.size)};
        } else {
            ++w.big_skipped;
        }
        return true;
    }
    const int b = bucket(block.size);
    ++w.bucket_count[b];
    w.bucket_bytes[b] += block.size;
    if (w.cur_count < MAX_SMALL) {
        w.cur[w.cur_count++] = addr;
    } else {
        w.cur_full = true;
    }
    if (s_base_count >= 0 && !in_base(addr)) {
        note_new(addr, block.size);
    }
    return true;
}

// The UI loop only, with the panel idle.
bool walk()
{
    if (s_walk.cur == nullptr) {
        s_walk.cur = static_cast<uintptr_t *>(heap_caps_malloc(MAX_SMALL * sizeof(uintptr_t), MALLOC_CAP_SPIRAM));
        s_base = static_cast<uintptr_t *>(heap_caps_malloc(MAX_SMALL * sizeof(uintptr_t), MALLOC_CAP_SPIRAM));
        if (s_walk.cur == nullptr || s_base == nullptr) {
            heap_caps_free(s_walk.cur);
            heap_caps_free(s_base);
            s_walk.cur = s_base = nullptr;
            ESP_LOGE(TAG, "no PSRAM for the block lists");
            return false;
        }
    }
    uintptr_t *cur = s_walk.cur;
    std::memset(&s_walk, 0, sizeof(s_walk));
    s_walk.cur = cur;
    heap_caps_walk(MALLOC_CAP_INTERNAL, walker, nullptr);
    std::sort(s_walk.cur, s_walk.cur + s_walk.cur_count);
    return true;
}

void rebase(const char *what)
{
    std::swap(s_base, s_walk.cur);
    s_base_count = s_walk.cur_count;
    s_base_what = what;
    s_base_ms = now_ms();
}

void log_new(const char *what)
{
    const Walk &w = s_walk;
    if (s_base_count < 0) {
        return;
    }
    // Most frequent sizes first
    SizeCount sizes[MAX_SIZES];
    std::copy(w.sizes, w.sizes + w.size_count, sizes);
    std::sort(sizes, sizes + w.size_count, [](const SizeCount &a, const SizeCount &b) { return a.count > b.count; });
    char line[200];
    int used = snprintf(line, sizeof(line), "%s: %u small blocks new since %s (%lu s ago), %u B; sizes", what,
                        (unsigned)w.new_count, s_base_what, (unsigned long)((now_ms() - s_base_ms) / 1000),
                        (unsigned)w.new_bytes);
    for (int i = 0; i < w.size_count && i < 8 && used < 130; ++i) {
        used += snprintf(line + used, sizeof(line) - used, " %ux%u", (unsigned)sizes[i].size,
                         (unsigned)sizes[i].count);
    }
    ESP_LOGI(TAG, "%s%s", line, w.cur_full ? " (list full)" : "");
}

void log_samples()
{
    const Walk &w = s_walk;
    for (int i = 0; i < w.sample_count; ++i) {
        const Sample &s = w.samples[i];
        // 6 words (pointers to flash or RAM show who allocated) and the same bytes as text
        uint32_t words[SAMPLE_BYTES / 4];
        std::memcpy(words, s.bytes, sizeof(words));
        char text[SAMPLE_BYTES + 1];
        const uint32_t n = std::min<uint32_t>(s.size, SAMPLE_BYTES);
        for (uint32_t k = 0; k < SAMPLE_BYTES; ++k) {
            const uint8_t c = s.bytes[k];
            text[k] = k >= n ? ' ' : (c >= 0x20 && c < 0x7f && c != '|') ? static_cast<char>(c) : '.';
        }
        text[SAMPLE_BYTES] = 0;
        ESP_LOGW(TAG, "new %08x:%u %08lx %08lx %08lx %08lx %08lx %08lx |%s|", (unsigned)s.addr, (unsigned)s.size,
                 (unsigned long)words[0], (unsigned long)words[1], (unsigned long)words[2],
                 (unsigned long)words[3], (unsigned long)words[4], (unsigned long)words[5], text);
        vTaskDelay(pdMS_TO_TICKS(5)); // the card log takes 8 KB a second
    }
}

void do_snapshot(const char *what)
{
    if (!walk()) {
        return;
    }
    if (s_base_count >= 0) {
        log_new(what); // what came between the last snapshot and this one
    }
    ESP_LOGI(TAG, "%s: snapshot, internal used %u B in %u blocks (%u small)", what, (unsigned)s_walk.used_bytes,
             (unsigned)s_walk.used_count, (unsigned)s_walk.cur_count);
    rebase(what);
}

void do_diff(const char *what)
{
    if (!walk()) {
        return;
    }
    log_new(what);
    ESP_LOGI(TAG, "%s: internal used %u B in %u blocks (%u small)", what, (unsigned)s_walk.used_bytes,
             (unsigned)s_walk.used_count, (unsigned)s_walk.cur_count);
    if (s_walk.new_count >= 64) {
        log_samples();
    }
    rebase(what);
}

void do_dump(const char *why)
{
    ESP_LOGW(TAG, "dump (%s): internal free %u, min %u, largest %u; PSRAM free %u", why,
             (unsigned)internal_free(), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // Tasks (the array in PSRAM)
    const UBaseType_t want = uxTaskGetNumberOfTasks() + 4;
    auto *tasks = static_cast<TaskStatus_t *>(heap_caps_malloc(want * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM));
    UBaseType_t task_count = 0;
    if (tasks != nullptr) {
        task_count = uxTaskGetSystemState(tasks, want, nullptr);
        char line[200]; // entries under 40 chars, a line printed past 95: under the card log's 160 with the prefix
        int used = 0;
        for (UBaseType_t i = 0; i < task_count; ++i) {
            const TaskStatus_t &t = tasks[i];
            used += snprintf(line + used, sizeof(line) - used, " %s/%u/%c%08x/%u", t.pcTaskName,
                             (unsigned)t.uxCurrentPriority, esp_ptr_internal(t.pxStackBase) ? 'i' : 'p',
                             (unsigned)reinterpret_cast<uintptr_t>(t.pxStackBase),
                             (unsigned)t.usStackHighWaterMark);
            if (used > 95 || i + 1 == task_count) {
                ESP_LOGW(TAG, "tasks:%s", line);
                used = 0;
            }
        }
    }

    if (!walk()) {
        heap_caps_free(tasks);
        return;
    }
    const Walk &w = s_walk;
    ESP_LOGW(TAG, "internal used: %u bytes in %u blocks; %d blocks >= %u B listed (+%u more)", (unsigned)w.used_bytes,
             (unsigned)w.used_count, w.big_count, (unsigned)BIG, (unsigned)w.big_skipped);
    ESP_LOGW(TAG, "small: <=16 %u/%u, <=32 %u/%u, <=64 %u/%u, <=128 %u/%u, <=512 %u/%u, <2K %u/%u (blocks/bytes)",
             (unsigned)w.bucket_count[0], (unsigned)w.bucket_bytes[0], (unsigned)w.bucket_count[1],
             (unsigned)w.bucket_bytes[1], (unsigned)w.bucket_count[2], (unsigned)w.bucket_bytes[2],
             (unsigned)w.bucket_count[3], (unsigned)w.bucket_bytes[3], (unsigned)w.bucket_count[4],
             (unsigned)w.bucket_bytes[4], (unsigned)w.bucket_count[5], (unsigned)w.bucket_bytes[5]);
    char line[200];
    int used = 0;
    for (int b = 0; b < w.big_count; ++b) {
        const char *owner = "";
        for (UBaseType_t i = 0; i < task_count; ++i) {
            const auto base = reinterpret_cast<uintptr_t>(tasks[i].pxStackBase);
            if (base >= w.big[b].addr && base < w.big[b].addr + w.big[b].size) {
                owner = tasks[i].pcTaskName;
                break;
            }
        }
        used += snprintf(line + used, sizeof(line) - used, " %08x:%u%s%s", (unsigned)w.big[b].addr,
                         (unsigned)w.big[b].size, owner[0] ? "=" : "", owner);
        if (used > 95 || b + 1 == w.big_count) {
            ESP_LOGW(TAG, "blocks:%s", line);
            used = 0;
        }
    }
    heap_caps_free(tasks);
    log_new(why);
    log_samples();
    rebase(why);
}

bool can_walk_here()
{
    return s_ui_task != nullptr && xTaskGetCurrentTaskHandle() == s_ui_task && !plat::display_busy();
}

} // namespace

namespace plat {

void diag_mark(const char *what)
{
    const size_t free = internal_free();
    portENTER_CRITICAL(&s_marks_mux);
    Mark *slot = nullptr;
    for (Mark &m : s_marks) {
        if (m.what != nullptr && std::strcmp(m.what, what) == 0) {
            slot = &m;
            break;
        }
    }
    for (Mark &m : s_marks) {
        if (slot == nullptr && m.what == nullptr) {
            slot = &m;
        }
    }
    if (slot == nullptr) {
        slot = &s_marks[0];
    }
    slot->what = what;
    slot->free = free;
    portEXIT_CRITICAL(&s_marks_mux);
    ESP_LOGI(TAG, "%s: start, internal free %u, largest %u", what, (unsigned)free,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (can_walk_here()) {
        do_snapshot(what);
    } else {
        s_req_snap = what;
    }
}

void diag_check(const char *what)
{
    const size_t free = internal_free();
    size_t before = 0;
    portENTER_CRITICAL(&s_marks_mux);
    for (Mark &m : s_marks) {
        if (m.what != nullptr && std::strcmp(m.what, what) == 0) {
            before = m.free;
            m.what = nullptr;
            break;
        }
    }
    portEXIT_CRITICAL(&s_marks_mux);
    if (before == 0) {
        return;
    }
    const int diff = static_cast<int>(free) - static_cast<int>(before);
    ESP_LOGI(TAG, "%s: end, internal free %u -> %u (%+d), largest %u", what, (unsigned)before, (unsigned)free, diff,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    const bool dump = diff <= -static_cast<int>(LOST);
    if (can_walk_here()) {
        dump ? do_dump(what) : do_diff(what);
    } else if (dump) {
        s_req_dump = what;
    } else {
        s_req_diff = what;
    }
}

void diag_dump(const char *why) { s_req_dump = why; }

void diag_poll()
{
    if (s_ui_task == nullptr) {
        s_ui_task = xTaskGetCurrentTaskHandle();
    }
    if (plat::display_busy()) {
        return; // walks wait for the panel; the 60 s checks too, at most a refresh late
    }
    if (const char *what = s_req_snap.exchange(nullptr)) {
        do_snapshot(what);
    }
    if (const char *why = s_req_dump.exchange(nullptr)) {
        s_req_diff = nullptr;
        do_dump(why);
    } else if (const char *what = s_req_diff.exchange(nullptr)) {
        do_diff(what);
    }

    const uint32_t now = now_ms();
    if (now - s_poll_ms < POLL_MS) {
        return;
    }
    s_poll_ms = now;
    if (s_base_count < 0 && walk()) {
        rebase("boot"); // the first look, a minute after boot
    }
    const size_t free = internal_free();
    if (now - s_line_ms >= LINE_MS) {
        s_line_ms = now;
        const bool walked = walk();
        ESP_LOGI(TAG, "up %lu s: internal free %u (min %u, largest %u), used blocks %d, radio user %d, idle best %u",
                 (unsigned long)(now / 1000), (unsigned)free,
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 walked ? static_cast<int>(s_walk.used_count) : -1, static_cast<int>(radio_user()),
                 (unsigned)s_idle_best);
        if (walked) {
            log_new("up"); // creep since the last snapshot; the base stays
        }
    }
    if (radio_user() != RadioUser::None) {
        return; // a session holds RAM on purpose; its diag_check() tells what stayed
    }
    if (free > s_idle_best) {
        s_idle_best = free;
        s_idle_dumped = 0;
        return;
    }
    const size_t ref = s_idle_dumped != 0 ? s_idle_dumped : s_idle_best;
    if (ref - free >= LOST) {
        ESP_LOGW(TAG, "idle: internal free %u, %u below the best %u", (unsigned)free, (unsigned)(s_idle_best - free),
                 (unsigned)s_idle_best);
        s_idle_dumped = free;
        do_dump("idle");
    }
}

} // namespace plat

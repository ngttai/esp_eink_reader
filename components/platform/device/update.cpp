// Settings > Device > Update: an app image from <card>/update/ written to the other OTA slot (esp_ota_*), checked
// (image header, app description: this project and chip), then made the boot slot. The bootloader starts it pending
// verification; app_confirm() marks it valid once Home is up, else a reset rolls back (CONFIRM_BY_APP).
// The same from the Internet: the latest GitHub release of the project, its esp_reader.bin read over HTTPS into the
// slot (a saved Wi-Fi network is joined for the check and again for the download).
#include "platform/platform.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <vector>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "diag.hpp"
#include "radio.hpp"
#include "sta_fetch.h"

namespace plat {
void flash_gate(bool hold); // platform_device.cpp
void restart_prepare();
} // namespace plat

namespace {

const char *TAG = "update";
constexpr size_t CHUNK = 16 * 1024;

std::atomic<int> s_state{static_cast<int>(plat::UpdateState::Idle)};
std::atomic<int> s_percent{0};
std::string s_path;

void fail(const char *why, esp_err_t err)
{
    ESP_LOGE(TAG, "%s: %s", why, esp_err_to_name(err));
    s_state.store(static_cast<int>(plat::UpdateState::Failed));
}

// The end of a write (from the card or the Internet): check the whole image, make its slot the boot slot.
void finish(esp_ota_handle_t ota, const esp_partition_t *slot, esp_err_t err, long total)
{
    if (err != ESP_OK) {
        esp_ota_abort(ota);
        fail("write", err);
        return;
    }
    err = esp_ota_end(ota); // checks the whole image (segments, hash)
    if (err == ESP_OK) {
        plat::flash_gate(true);
        err = esp_ota_set_boot_partition(slot);
        plat::flash_gate(false);
    }
    if (err != ESP_OK) {
        fail("check / boot slot", err);
    } else {
        ESP_LOGI(TAG, "%ld bytes written to %s; it starts at the next boot", total, slot->label);
        s_state.store(static_cast<int>(plat::UpdateState::Done));
    }
}

void writer(void *)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
    FILE *f = slot != nullptr ? std::fopen(s_path.c_str(), "rb") : nullptr;
    if (f == nullptr) {
        fail("no slot or no file", ESP_FAIL);
        vTaskDelete(nullptr);
        return;
    }
    std::fseek(f, 0, SEEK_END);
    const long total = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    esp_ota_handle_t ota = 0;
    esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    auto *buf = static_cast<uint8_t *>(std::malloc(CHUNK));
    long done = 0;
    while (err == ESP_OK && buf != nullptr && done < total) {
        const size_t n = std::fread(buf, 1, CHUNK, f);
        if (n == 0) {
            err = ESP_FAIL; // a short read (card removed?)
            break;
        }
        plat::flash_gate(true); // not while the panel refreshes
        err = esp_ota_write(ota, buf, n);
        plat::flash_gate(false);
        vTaskDelay(1); // let the idle task run (the task watchdog warned on IDLE0 for the whole write)
        done += static_cast<long>(n);
        s_percent.store(static_cast<int>(done * 100 / std::max(1L, total)));
    }
    std::fclose(f);
    std::free(buf);
    finish(ota, slot, buf == nullptr ? ESP_ERR_NO_MEM : err, total);
    vTaskDelete(nullptr);
}

// --- from the Internet -------------------------------------------------------------------------------------------
constexpr char REPO_DEFAULT[] = "ngttai/esp_eink_reader";
constexpr char ASSET[] = "esp_reader"; // the attached image: esp_reader.bin or esp_reader-<version>.bin
constexpr size_t REPLY = 48 * 1024; // the release description: its notes, then the attached files

std::atomic<int> s_online{static_cast<int>(plat::OnlineCheck::Idle)};
std::string s_online_version; // written by the worker before s_online says UpToDate / Found
std::string s_online_url;
size_t s_online_size = 0;

void online(plat::OnlineCheck state) { s_online.store(static_cast<int>(state)); }

// The value after "key": in a JSON text, from `from` on; nullptr when the key is not there.
const char *value_of(const char *from, const char *key)
{
    const std::string quoted = std::string("\"") + key + "\"";
    const char *at = std::strstr(from, quoted.c_str());
    if (at == nullptr) {
        return nullptr;
    }
    at += quoted.size();
    while (*at == ' ' || *at == ':') {
        ++at;
    }
    return at;
}

std::string string_at(const char *at)
{
    if (at == nullptr || *at != '"') {
        return "";
    }
    const char *end = std::strchr(at + 1, '"');
    return end != nullptr ? std::string(at + 1, end) : "";
}

// "v1.2.3" or "1.2.3" as three numbers.
bool newer(const std::string &tag, const char *running)
{
    int a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    std::sscanf(tag.c_str() + (tag[0] == 'v' || tag[0] == 'V' ? 1 : 0), "%d.%d.%d", &a[0], &a[1], &a[2]);
    std::sscanf(running + (running[0] == 'v' || running[0] == 'V' ? 1 : 0), "%d.%d.%d", &b[0], &b[1], &b[2]);
    return std::lexicographical_compare(b, b + 3, a, a + 3);
}

void check_work(void *)
{
    char *reply = static_cast<char *>(std::malloc(REPLY));
    const std::string url = "https://api.github.com/repos/" + plat::update_repo() + "/releases/latest";
    if (reply == nullptr || !sta_get(url.c_str(), reply, REPLY)) {
        ESP_LOGW(TAG, "online: no answer for %s", url.c_str());
        std::free(reply);
        online(plat::OnlineCheck::Failed);
        return;
    }
    const std::string tag = string_at(value_of(reply, "tag_name"));
    // The attached image (ASSET....bin): its size and address follow its name in the same object.
    const char *asset = nullptr;
    for (const char *at = reply; (at = value_of(at, "name")) != nullptr;) {
        const std::string name = string_at(at);
        if (name.size() > 4 && name.compare(0, sizeof(ASSET) - 1, ASSET) == 0 &&
                name.compare(name.size() - 4, 4, ".bin") == 0) {
            asset = at;
            break;
        }
    }
    const char *size = asset != nullptr ? value_of(asset, "size") : nullptr;
    const std::string address = asset != nullptr ? string_at(value_of(asset, "browser_download_url")) : "";
    const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
    s_online_version = tag;
    s_online_size = size != nullptr ? std::strtoul(size, nullptr, 10) : 0;
    s_online_url = address;
    std::free(reply);
    ESP_LOGI(TAG, "online: latest %s, %u bytes", tag.c_str(), static_cast<unsigned>(s_online_size));
    if (tag.empty()) {
        online(plat::OnlineCheck::Failed);
    } else if (!newer(tag, esp_app_get_description()->version)) {
        online(plat::OnlineCheck::UpToDate);
    } else if (address.compare(0, 8, "https://") != 0 || s_online_size == 0 || slot == nullptr ||
               s_online_size > slot->size) {
        online(plat::OnlineCheck::NoImage);
    } else {
        online(plat::OnlineCheck::Found);
    }
}

void check_task(void *)
{
    plat::diag_mark("update check");
    if (!sta_session(check_work, nullptr)) {
        online(plat::OnlineCheck::NoNetwork);
    }
    plat::diag_check("update check");
    plat::radio_give(plat::RadioUser::Fetch);
    vTaskDelete(nullptr);
}

// The start of an app image: this chip and this project.
bool image_ok(const uint8_t *data, size_t size)
{
    esp_image_header_t image;
    esp_app_desc_t desc;
    const size_t desc_at = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (size < desc_at + sizeof(desc)) {
        return false;
    }
    std::memcpy(&image, data, sizeof(image));
    std::memcpy(&desc, data + desc_at, sizeof(desc));
    return image.magic == ESP_IMAGE_HEADER_MAGIC && image.chip_id == CONFIG_IDF_FIRMWARE_CHIP_ID &&
           desc.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           std::strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) == 0;
}

void download_work(void *)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
    esp_http_client_config_t config{};
    config.url = s_online_url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = 15000;
    config.user_agent = "eink-reader";
    config.buffer_size = 4096; // the download address redirects to a long signed one
    config.buffer_size_tx = 4096;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    long total = 0;
    for (int hop = 0; client != nullptr && hop < 4; ++hop) {
        if (esp_http_client_open(client, 0) != ESP_OK) {
            break;
        }
        const long length = static_cast<long>(esp_http_client_fetch_headers(client));
        const int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            total = length;
            break;
        }
        if (status / 100 != 3 || esp_http_client_set_redirection(client) != ESP_OK) {
            ESP_LOGW(TAG, "online: HTTP %d", status);
            break;
        }
        esp_http_client_close(client);
    }
    auto *buf = static_cast<uint8_t *>(std::malloc(CHUNK));
    if (total <= 0 || slot == nullptr || static_cast<size_t>(total) > slot->size || buf == nullptr) {
        fail("download: no file, no slot or too large", ESP_FAIL);
    } else {
        esp_ota_handle_t ota = 0;
        esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
        long done = 0;
        while (err == ESP_OK && done < total) {
            size_t n = 0; // a full chunk, or what is left
            const size_t want = std::min(static_cast<long>(CHUNK), total - done);
            while (n < want) {
                const int got = esp_http_client_read(client, reinterpret_cast<char *>(buf) + n, static_cast<int>(want - n));
                if (got <= 0) {
                    break;
                }
                n += static_cast<size_t>(got);
            }
            if (n < want || (done == 0 && !image_ok(buf, n))) {
                err = n < want ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_VERSION; // the link dropped / not this firmware
                break;
            }
            plat::flash_gate(true); // not while the panel refreshes
            err = esp_ota_write(ota, buf, n);
            plat::flash_gate(false);
            vTaskDelay(1);
            done += static_cast<long>(n);
            s_percent.store(static_cast<int>(done * 100 / total));
        }
        finish(ota, slot, err, total);
    }
    std::free(buf);
    if (client != nullptr) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
}

void download_task(void *)
{
    plat::diag_mark("update download");
    if (!sta_session(download_work, nullptr) && s_state.load() == static_cast<int>(plat::UpdateState::Writing)) {
        fail("download: no network", ESP_FAIL);
    }
    plat::diag_check("update download");
    plat::radio_give(plat::RadioUser::Fetch);
    vTaskDelete(nullptr);
}

} // namespace

namespace plat {

std::string update_repo()
{
    std::string repo;
    if (sd_mounted()) {
        if (FILE *f = std::fopen((sd_root() + "/update/repo.txt").c_str(), "rb")) {
            char line[100] = "";
            if (std::fgets(line, sizeof(line), f) != nullptr) {
                repo = line;
            }
            std::fclose(f);
        }
    }
    while (!repo.empty() && (repo.back() == '\n' || repo.back() == '\r' || repo.back() == ' ')) {
        repo.pop_back();
    }
    // "owner/name" only: it becomes part of an address.
    const bool plain = std::all_of(repo.begin(), repo.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/';
    });
    const size_t slash = repo.find('/');
    if (!plain || slash == std::string::npos || slash == 0 || slash + 1 == repo.size() ||
            repo.find('/', slash + 1) != std::string::npos) {
        return REPO_DEFAULT;
    }
    return repo;
}

bool update_online_check()
{
    if (s_online.load() == static_cast<int>(OnlineCheck::Checking) || !radio_take(RadioUser::Fetch)) {
        return false;
    }
    online(OnlineCheck::Checking);
    if (xTaskCreate(check_task, "update_check", 8192, nullptr, 3, nullptr) != pdPASS) {
        online(OnlineCheck::Failed);
        radio_give(RadioUser::Fetch);
        return false;
    }
    return true;
}

UpdateOnline update_online()
{
    UpdateOnline o;
    o.state = static_cast<OnlineCheck>(s_online.load());
    if (o.state == OnlineCheck::UpToDate || o.state == OnlineCheck::Found) {
        o.version = s_online_version;
        o.size = s_online_size;
    }
    return o;
}

bool update_online_start()
{
    if (s_state.load() == static_cast<int>(UpdateState::Writing) ||
            s_online.load() != static_cast<int>(OnlineCheck::Found) || !radio_take(RadioUser::Fetch)) {
        return false;
    }
    s_percent.store(0);
    s_state.store(static_cast<int>(UpdateState::Writing));
    if (xTaskCreate(download_task, "update_get", 8192, nullptr, 3, nullptr) != pdPASS) {
        s_state.store(static_cast<int>(UpdateState::Failed));
        radio_give(RadioUser::Fetch);
        return false;
    }
    return true;
}

} // namespace plat

namespace {

// The image header, its first segment header, then the app description (esp_app_format.h).
plat::UpdateCheck check_file(const std::string &path, plat::UpdateFile &out)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return plat::UpdateCheck::Unreadable;
    }
    esp_image_header_t image{};
    esp_image_segment_header_t segment{};
    esp_app_desc_t desc{};
    const bool read = std::fread(&image, sizeof(image), 1, f) == 1 && std::fread(&segment, sizeof(segment), 1, f) == 1 &&
                      std::fread(&desc, sizeof(desc), 1, f) == 1;
    std::fseek(f, 0, SEEK_END);
    out.size = static_cast<size_t>(std::max(0L, std::ftell(f)));
    std::fclose(f);
    if (!read || image.magic != ESP_IMAGE_HEADER_MAGIC || image.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
            desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return plat::UpdateCheck::NotApp;
    }
    const esp_app_desc_t *running = esp_app_get_description();
    out.version = std::string(desc.version, strnlen(desc.version, sizeof(desc.version)));
    out.built = std::string(desc.date, strnlen(desc.date, sizeof(desc.date))) + " " +
                std::string(desc.time, strnlen(desc.time, sizeof(desc.time)));
    if (std::strncmp(desc.project_name, running->project_name, sizeof(desc.project_name)) != 0) {
        return plat::UpdateCheck::OtherProject;
    }
    const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
    if (slot == nullptr || out.size > slot->size) {
        return plat::UpdateCheck::TooLarge;
    }
    if (std::memcmp(desc.app_elf_sha256, running->app_elf_sha256, sizeof(desc.app_elf_sha256)) == 0) {
        return plat::UpdateCheck::Same;
    }
    return plat::UpdateCheck::Found;
}

} // namespace

namespace plat {

UpdateFile update_find()
{
    UpdateFile best;
    if (!sd_mounted()) {
        return best;
    }
    const std::string dir = sd_root() + "/update";
    std::vector<std::string> bins;
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            const char *dot = std::strrchr(e->d_name, '.');
            if (e->d_name[0] != '.' && dot != nullptr && strcasecmp(dot, ".bin") == 0) {
                bins.push_back(dir + "/" + e->d_name);
            }
        }
        closedir(d);
    }
    std::sort(bins.begin(), bins.end());
    // The first image that can be installed; else the first one with what is wrong with it.
    for (const auto &path : bins) {
        UpdateFile f;
        f.path = path;
        f.check = check_file(path, f);
        if (best.check == UpdateCheck::None || f.check == UpdateCheck::Found) {
            best = f;
        }
        if (f.check == UpdateCheck::Found) {
            break;
        }
    }
    return best;
}

bool update_start(const std::string &path)
{
    if (s_state.load() == static_cast<int>(UpdateState::Writing)) {
        return false;
    }
    s_path = path;
    s_percent.store(0);
    s_state.store(static_cast<int>(UpdateState::Writing));
    if (xTaskCreate(writer, "update", 6144, nullptr, 3, nullptr) != pdPASS) {
        s_state.store(static_cast<int>(UpdateState::Failed));
        return false;
    }
    return true;
}

UpdateProgress update_poll()
{
    UpdateProgress p;
    p.state = static_cast<UpdateState>(s_state.load());
    p.percent = s_percent.load();
    return p;
}

void restart()
{
    restart_prepare();
    esp_restart();
}

void app_confirm()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running != nullptr && esp_ota_get_state_partition(running, &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "new app confirmed (%s)", running->label);
        (void)esp_ota_mark_app_valid_cancel_rollback();
    }
}

} // namespace plat

/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `storage`: microSD (`fs_sdcard`) through FileSystemIface + brookesia_hal_metalio storage.
 *
 *   sd info                     card, FAT type, capacity (also through FileSystemIface)
 *   sd ls [path]                list a directory (default: mount point)
 *   sd bench [async]            write/read/verify a 4 MB file in <mount>/.bmtest/ (internal RAM, then PSRAM
 *                               buffer), then delete it; `async` runs it in a task (console stays free)
 *   sd claim <owner>            owner: reader | usb_msc | wifi
 *   sd release <owner>
 *   sd check                    poll the card (no card-detect pin): unmount if lost, mount if inserted
 *   sd raw                      USB MSC owner only: open the raw card (no FAT) and print it; `sd raw close`
 *                               (required before `sd release usb_msc`)
 *   sd gate [hold <ms>]         take and release the flash-write gate; `hold` keeps it <ms> in a task, so an
 *                               `epd gray` typed meanwhile must wait
 *
 * Selftest: device + FileSystemIface + read the root directory. No file writes (f_getfree may refresh FSInfo).
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "sdmmc_cmd.h"
#include "brookesia/hal_metalio/board/storage.h"
#include "bm_test.h"

#define BENCH_BYTES   (4 * 1024 * 1024)
#define BENCH_CHUNK   (32 * 1024)
#define BENCH_DIR     ".bmtest"
#define LS_MAX        (100)

bool bm_test_storage_iface_report(const char *mount_point, bool *capacity_ok); /* storage_iface.cpp */

static const char *event_name(esp_metalio_storage_event_t event)
{
    switch (event) {
    case ESP_METALIO_STORAGE_EVENT_MOUNTED:
        return "MOUNTED";
    case ESP_METALIO_STORAGE_EVENT_UNMOUNTING:
        return "UNMOUNTING";
    case ESP_METALIO_STORAGE_EVENT_UNMOUNTED:
        return "UNMOUNTED";
    case ESP_METALIO_STORAGE_EVENT_CARD_LOST:
        return "CARD_LOST";
    }
    return "?";
}

static void on_event(esp_metalio_storage_event_t event, void *ctx)
{
    (void)ctx;
    bm_test_log("sd: event %s", event_name(event));
}

/* Initialize `fs_sdcard` through the adaptor StorageDevice (FileSystemIface); fall back to the device. */
static bool ensure_device(void)
{
    static bool s_subscribed;
    if (!s_subscribed) {
        s_subscribed = esp_metalio_storage_add_event_cb(on_event, NULL) == ESP_OK;
    }
    if (esp_metalio_storage_get_mount_point() == NULL) {
        bool capacity_ok = false;
        (void)bm_test_storage_iface_report("/sdcard", &capacity_ok);
    }
    if (esp_metalio_storage_get_mount_point() == NULL) {
        (void)bm_test_get_device("fs_sdcard");
    }
    if (esp_metalio_storage_get_mount_point() == NULL) {
        bm_test_log("sd: fs_sdcard not initialized (look for 'fs_sdcard ops not set' at boot)");
        return false;
    }
    return true;
}

static const char *fat_name(uint8_t type)
{
    switch (type) {
    case 1:
        return "FAT12";
    case 2:
        return "FAT16";
    case 3:
        return "FAT32";
    case 4:
        return "exFAT";
    default:
        return "?";
    }
}

static int print_info(void)
{
    esp_metalio_storage_info_t info;
    const esp_err_t ret = esp_metalio_storage_get_info(&info);
    bm_test_log("sd: %s, owner %s (depth %u), mounted %d, lost %d, parked %d, raw %d, io_users %u, gen %u, "
                "io_error %d, last %s", info.mount_point, esp_metalio_storage_owner_name(info.owner),
                (unsigned)info.claim_depth, info.mounted, info.card_lost, info.parked, info.raw_card_open,
                (unsigned)info.io_users, (unsigned)info.mount_generation, info.io_error,
                esp_err_to_name(info.last_error));
    if (!info.mounted) {
        return 1;
    }
    bm_test_log("sd: card '%s' %llu MB, %d-bit, %u kHz", info.card_name,
                (unsigned long long)(info.card_bytes >> 20), info.bus_width, (unsigned)info.freq_khz);
    if (ret != ESP_OK) {
        bm_test_log("sd: f_getfree failed");
        return 1;
    }
    bm_test_log("sd: %s volume %llu MB, free %llu MB", fat_name(info.fat_type),
                (unsigned long long)(info.total_bytes >> 20), (unsigned long long)(info.free_bytes >> 20));
    return 0;
}

static int list_dir(const char *path, int *count)
{
    *count = 0;
    /* Short access without a claim: tell the storage module, so an unmount waits for it. */
    const bool io = esp_metalio_storage_get_owner() == ESP_METALIO_STORAGE_OWNER_NONE;
    if (io && (esp_metalio_storage_io_begin() != ESP_OK)) {
        bm_test_log("sd: %s: not mounted (or card lost / unmount pending)", path);
        return 1;
    }
    DIR *dir = opendir(path);
    if (dir == NULL) {
        bm_test_log("sd: opendir %s: errno %d", path, errno);
        if (io) {
            esp_metalio_storage_io_end();
        }
        return 1;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (*count < LS_MAX) {
            char full[300];
            struct stat st;
            snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
            if (stat(full, &st) == 0) {
                bm_test_log("  %c %10ld  %s", S_ISDIR(st.st_mode) ? 'd' : '-', (long)st.st_size, entry->d_name);
            } else {
                bm_test_log("  ? %10s  %s", "", entry->d_name);
            }
        }
        (*count)++;
    }
    closedir(dir);
    if (io) {
        esp_metalio_storage_io_end();
    }
    bm_test_log("sd: %s: %d entr%s%s", path, *count, (*count == 1) ? "y" : "ies",
                (*count > LS_MAX) ? " (first 100 shown)" : "");
    return 0;
}

static uint8_t pattern(uint32_t offset)
{
    return (uint8_t)((offset * 2654435761u) >> 24);
}

/* Write, sync, read back and verify `path` with `buf` (internal DMA RAM: direct; PSRAM: bounce buffer). */
static int bench_pass(const char *path, uint8_t *buf, const char *label)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        bm_test_log("sd: bench[%s]: fopen %s: errno %d", label, path, errno);
        return 1;
    }
    int64_t start = esp_timer_get_time();
    for (uint32_t off = 0; off < BENCH_BYTES; off += BENCH_CHUNK) {
        for (uint32_t i = 0; i < BENCH_CHUNK; i++) {
            buf[i] = pattern(off + i);
        }
        if (fwrite(buf, 1, BENCH_CHUNK, f) != BENCH_CHUNK) {
            bm_test_log("sd: bench[%s]: write at %u: errno %d", label, (unsigned)off, errno);
            fclose(f);
            return 1;
        }
    }
    const bool synced = (fflush(f) == 0) && (fsync(fileno(f)) == 0);
    const bool closed = fclose(f) == 0;
    if (!synced || !closed) {
        bm_test_log("sd: bench[%s]: flush/close: errno %d", label, errno);
        return 1;
    }
    int64_t us = esp_timer_get_time() - start;
    bm_test_log("sd: bench[%s] write %d KB in %lld ms = %lld KB/s", label, BENCH_BYTES / 1024,
                (long long)(us / 1000), (long long)((int64_t)BENCH_BYTES * 1000000 / 1024 / (us > 0 ? us : 1)));

    f = fopen(path, "rb");
    if (f == NULL) {
        bm_test_log("sd: bench[%s]: reopen: errno %d", label, errno);
        return 1;
    }
    start = esp_timer_get_time();
    uint32_t mismatches = 0;
    for (uint32_t off = 0; off < BENCH_BYTES; off += BENCH_CHUNK) {
        if (fread(buf, 1, BENCH_CHUNK, f) != BENCH_CHUNK) {
            bm_test_log("sd: bench[%s]: read at %u: errno %d", label, (unsigned)off, errno);
            fclose(f);
            return 1;
        }
        for (uint32_t i = 0; i < BENCH_CHUNK; i++) {
            mismatches += (buf[i] != pattern(off + i)) ? 1 : 0;
        }
    }
    fclose(f);
    us = esp_timer_get_time() - start;
    bm_test_log("sd: bench[%s] read %d KB in %lld ms = %lld KB/s, %u mismatched bytes", label, BENCH_BYTES / 1024,
                (long long)(us / 1000), (long long)((int64_t)BENCH_BYTES * 1000000 / 1024 / (us > 0 ? us : 1)),
                (unsigned)mismatches);
    return (mismatches == 0) ? 0 : 1;
}

static int bench(void)
{
    const char *mount = esp_metalio_storage_get_mount_point();
    /* Hold the card as the reader for the run (fails if USB MSC / Wi-Fi owns it). */
    esp_err_t ret = esp_metalio_storage_claim(ESP_METALIO_STORAGE_OWNER_READER);
    if (ret != ESP_OK) {
        bm_test_log("sd: bench: claim reader: %s", esp_err_to_name(ret));
        return 1;
    }
    int result = 1;
    char dir[32];
    char path[48];
    snprintf(dir, sizeof(dir), "%s/" BENCH_DIR, mount);
    snprintf(path, sizeof(path), "%s/bench.bin", dir);
    uint8_t *ram = heap_caps_malloc(BENCH_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED);
    uint8_t *psram = heap_caps_malloc(BENCH_CHUNK, MALLOC_CAP_SPIRAM);
    if (!esp_metalio_storage_is_mounted()) {
        bm_test_log("sd: bench: not mounted");
    } else if ((ram == NULL) || (psram == NULL)) {
        bm_test_log("sd: bench: no memory");
    } else if ((mkdir(dir, 0775) != 0) && (errno != EEXIST)) {
        bm_test_log("sd: bench: mkdir %s: errno %d", dir, errno);
    } else {
        result = bench_pass(path, ram, "ram");
        result |= bench_pass(path, psram, "psram");
        if ((unlink(path) != 0) && (errno != ENOENT)) {
            bm_test_log("sd: bench: unlink %s: errno %d", path, errno);
            result = 1;
        }
        if (rmdir(dir) != 0) {
            bm_test_log("sd: bench: rmdir %s: errno %d (left in place)", dir, errno);
        }
    }
    heap_caps_free(ram);
    heap_caps_free(psram);
    (void)esp_metalio_storage_release(ESP_METALIO_STORAGE_OWNER_READER);
    bm_test_log("sd: bench %s", (result == 0) ? "PASS" : "FAIL");
    return result;
}

static void bench_task(void *arg)
{
    (void)arg;
    (void)bench();
    vTaskDelete(NULL);
}

static int bench_async(void)
{
    /* Internal-RAM stack: FatFs and the SDMMC driver are called from it. */
    if (xTaskCreate(bench_task, "sd_bench", 6144, NULL, 4, NULL) != pdPASS) {
        bm_test_log("sd: bench async: no task");
        return 1;
    }
    bm_test_log("sd: bench started in a task");
    return 0;
}

static void gate_hold_task(void *arg)
{
    const uint32_t hold_ms = (uint32_t)(uintptr_t)arg;
    const esp_err_t ret = esp_metalio_storage_flash_lock(5000);
    if (ret == ESP_OK) {
        bm_test_log("sd: gate held for %u ms (an EPD refresh now waits)", (unsigned)hold_ms);
        vTaskDelay(pdMS_TO_TICKS(hold_ms));
        esp_metalio_storage_flash_unlock();
        bm_test_log("sd: gate released");
    } else {
        bm_test_log("sd: gate hold -> %s", esp_err_to_name(ret));
    }
    vTaskDelete(NULL);
}

static int raw(const char *arg)
{
    if ((arg != NULL) && (strcmp(arg, "close") == 0)) {
        const esp_err_t ret = esp_metalio_storage_raw_card_close();
        bm_test_log("sd: raw close -> %s", esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    sdmmc_card_t *card = NULL;
    const esp_err_t ret = esp_metalio_storage_raw_card_open(&card);
    bm_test_log("sd: raw open -> %s", esp_err_to_name(ret));
    if (ret != ESP_OK) {
        return 1;
    }
    sdmmc_card_print_info(stdout, card);
    return 0;
}

static int gate(int argc, char **argv)
{
    if ((argc > 2) && (strcmp(argv[2], "hold") == 0)) {
        const long hold_ms = (argc > 3) ? strtol(argv[3], NULL, 10) : 3000;
        if ((hold_ms <= 0) || (hold_ms > 30000)) {
            bm_test_log("sd: gate hold <1..30000 ms>");
            return 1;
        }
        if (xTaskCreate(gate_hold_task, "sd_gate", 3072, (void *)(uintptr_t)hold_ms, 4, NULL) != pdPASS) {
            bm_test_log("sd: gate hold: no task");
            return 1;
        }
        return 0;
    }
    int64_t start = esp_timer_get_time();
    const esp_err_t ret = esp_metalio_storage_flash_lock(5000);
    const int64_t wait_us = esp_timer_get_time() - start;
    if (ret == ESP_OK) {
        esp_metalio_storage_flash_unlock();
    }
    bm_test_log("sd: flash gate -> %s after %lld us", esp_err_to_name(ret), (long long)wait_us);
    return (ret == ESP_OK) ? 0 : 1;
}

static int cmd_sd(int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : "info";
    if (!ensure_device()) {
        return 1;
    }
    const char *mount = esp_metalio_storage_get_mount_point();
    if (strcmp(sub, "info") == 0) {
        bool capacity_ok = false;
        const bool listed = bm_test_storage_iface_report(mount, &capacity_ok);
        if (!listed) {
            bm_test_log("sd: %s not listed by FileSystemIface", mount);
        }
        return print_info();
    }
    if (strcmp(sub, "ls") == 0) {
        int count = 0;
        return list_dir((argc > 2) ? argv[2] : mount, &count);
    }
    if (strcmp(sub, "bench") == 0) {
        return ((argc > 2) && (strcmp(argv[2], "async") == 0)) ? bench_async() : bench();
    }
    if ((strcmp(sub, "claim") == 0) || (strcmp(sub, "release") == 0)) {
        esp_metalio_storage_owner_t owner;
        if ((argc < 3) || !esp_metalio_storage_parse_owner(argv[2], &owner)) {
            bm_test_log("sd: %s reader|usb_msc|wifi", sub);
            return 1;
        }
        const esp_err_t ret = (sub[0] == 'c') ? esp_metalio_storage_claim(owner) :
                              esp_metalio_storage_release(owner);
        bm_test_log("sd: %s %s -> %s; owner %s, mounted %d", sub, esp_metalio_storage_owner_name(owner),
                    esp_err_to_name(ret), esp_metalio_storage_owner_name(esp_metalio_storage_get_owner()),
                    esp_metalio_storage_is_mounted());
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "check") == 0) {
        const esp_err_t ret = esp_metalio_storage_check();
        bm_test_log("sd: check -> %s, mounted %d", esp_err_to_name(ret), esp_metalio_storage_is_mounted());
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "raw") == 0) {
        return raw((argc > 2) ? argv[2] : NULL);
    }
    if (strcmp(sub, "gate") == 0) {
        return gate(argc, argv);
    }
    bm_test_log("sd: unknown '%s' (info|ls|bench|claim|release|check|raw|gate)", sub);
    return 1;
}

static esp_err_t selftest(void)
{
    if (!ensure_device()) {
        return ESP_ERR_INVALID_STATE;
    }
    const char *mount = esp_metalio_storage_get_mount_point();
    bool capacity_ok = false;
    if (!bm_test_storage_iface_report(mount, &capacity_ok)) {
        bm_test_log("sd: %s not listed by FileSystemIface", mount);
        return ESP_ERR_NOT_FOUND;
    }
    if (esp_metalio_storage_get_owner() == ESP_METALIO_STORAGE_OWNER_USB_MSC) {
        bm_test_log("sd: owned by USB MSC; run 'sd release usb_msc' first");
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_metalio_storage_is_mounted()) {
        bm_test_log("sd: not mounted (card inserted? FAT32?)");
        return ESP_ERR_NOT_FOUND;
    }
    if (!capacity_ok || (print_info() != 0)) {
        return ESP_FAIL;
    }
    int count = 0;
    return (list_dir(mount, &count) == 0) ? ESP_OK : ESP_FAIL;
}

void bm_test_register_storage(void)
{
    static const esp_console_cmd_t cmd = {
        .command = "sd",
        .help = "microSD: info | ls [path] | bench [async] | claim <owner> | release <owner> | check | raw [close] |"
        " gate [hold <ms>]",
        .hint = NULL,
        .func = cmd_sd,
    };
    (void)bm_test_register_cmd(&cmd);
    (void)bm_test_add_selftest("storage", selftest);
}

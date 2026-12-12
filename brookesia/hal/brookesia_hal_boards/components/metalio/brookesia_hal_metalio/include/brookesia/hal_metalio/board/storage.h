/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sd_protocol_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief microSD card of the board (`fs_sdcard` in board_devices.yaml): mount, card ownership, raw card for
 *        USB MSC, and a flash-write gate against EPD refreshes.
 *
 * The Board Manager device `fs_sdcard` (standard fs_fat/sdmmc YAML) is initialized and deinitialized through
 * this module (board_devices_storage.cpp replaces the generic ops). The device always initializes, with or
 * without a card; the FAT volume is mounted when a card answers and no USB MSC owner holds it. Files go through
 * VFS at the mount point (FileSystemIface of brookesia_hal_adaptor lists it). FAT12/16/32 only (no exFAT in
 * IDF 6.2 FATFS). There is no card-detect pin: call esp_metalio_storage_check() after an I/O error, a resume,
 * or when the user says a card was inserted.
 *
 * File rules (CONFIG_FATFS_FS_LOCK is 0: an unmount frees the FatFs objects under open files):
 * - A task that keeps files or directories open holds a READER or WIFI claim; a USB MSC claim is refused then.
 * - Short accesses while the card is free (NONE) go between esp_metalio_storage_io_begin() and _io_end(). Every
 *   unmount (USB MSC claim, card lost, sleep, deinit) first waits up to 2 s for these to end, otherwise it is
 *   refused (ESP_ERR_INVALID_STATE) and nothing is unmounted.
 * - A lost card is unmounted only by the owner task (its check() or its last release); check() from another task
 *   only flags it (CARD_LOST, io_begin refused).
 * - After an unmount every old FILE* / DIR* is dead: drop it, never fclose()/fwrite()/closedir() it (its file
 *   descriptor may already belong to a file opened after the next mount).
 * - Sleep (power feature hook): the card is unmounted and its pins held low before sleep, and mounted again after
 *   light-sleep wake-up (new mount_generation). Claims are kept; owners close their files on UNMOUNTING. Refused
 *   while USB MSC owns the card.
 *
 * Every function is thread safe. Lock order: storage -> I2C bus. Do not call these functions while holding the
 * I2C bus lock, the power-rail lock or a panel block.
 */

/** @brief Card owner. One owner at a time; the same owner may claim again (nested). */
typedef enum {
    ESP_METALIO_STORAGE_OWNER_NONE = 0, /*!< Free: mounted when a card is present, any task may use files */
    ESP_METALIO_STORAGE_OWNER_READER,   /*!< Reader app: mounted */
    ESP_METALIO_STORAGE_OWNER_USB_MSC,  /*!< USB Mass Storage: FAT unmounted, host released, raw card on request */
    ESP_METALIO_STORAGE_OWNER_WIFI,     /*!< Wi-Fi transfer: mounted */
    ESP_METALIO_STORAGE_OWNER_MAX,
} esp_metalio_storage_owner_t;

/** @brief Mount state changes, delivered to subscribers. */
typedef enum {
    ESP_METALIO_STORAGE_EVENT_MOUNTED = 0, /*!< FAT mounted at the mount point */
    ESP_METALIO_STORAGE_EVENT_UNMOUNTING,  /*!< About to unmount: close every file and directory now (if the unmount
                                                fails before teardown, UNMOUNTED does not follow) */
    ESP_METALIO_STORAGE_EVENT_UNMOUNTED,   /*!< Unmounted (USB MSC claim, card lost, or deinit) */
    ESP_METALIO_STORAGE_EVENT_CARD_LOST,   /*!< The card stopped answering (removed); UNMOUNTING follows */
} esp_metalio_storage_event_t;

/**
 * @brief Subscriber callback. Runs in the task that changes the state, with the storage lock held: it may call
 *        the getters of this module, but must not claim/release, must not block on another task that uses
 *        this module, and must be short.
 */
typedef void (*esp_metalio_storage_event_cb_t)(esp_metalio_storage_event_t event, void *user_ctx);

/** @brief Maximum number of subscribers. */
#define ESP_METALIO_STORAGE_EVENT_CB_MAX (4)

/** @brief Size of the internal-RAM DMA bounce buffer (PSRAM buffers are relayed through it, as stock on S31). */
#define ESP_METALIO_STORAGE_BOUNCE_BYTES (4096)

/** @brief Parameters of the SD card device, converted from the fs_fat YAML (see board_devices_storage.cpp). */
typedef struct {
    const char *mount_point;          /*!< VFS base path, e.g. "/sdcard"; copied (max 15 characters) */
    int slot;                         /*!< SDMMC_HOST_SLOT_0 / _1 */
    int bus_width;                    /*!< 1 or 4 */
    uint32_t slot_flags;              /*!< SDMMC_SLOT_FLAG_* */
    int clk;                          /*!< GPIO numbers; -1 when not used */
    int cmd;
    int d0;
    int d1;
    int d2;
    int d3;
    int cd;                           /*!< Card detect, -1 on this board */
    int wp;                           /*!< Write protect, -1 on this board */
    uint32_t max_freq_khz;            /*!< Data clock (SDMMC_FREQ_DEFAULT = 20000) */
    bool format_if_mount_failed;      /*!< Must be false (true is rejected: user cards are never formatted) */
    uint32_t max_files;               /*!< Open files at the same time */
    uint32_t allocation_unit_size;    /*!< Only used when formatting */
} esp_metalio_storage_config_t;

/** @brief Snapshot from esp_metalio_storage_get_info(). */
typedef struct {
    bool attached;                       /*!< `fs_sdcard` device initialized */
    bool mounted;                        /*!< FAT mounted at mount_point */
    bool raw_card_open;                  /*!< Raw card handed to the USB MSC owner */
    bool io_error;                       /*!< A data read/write failed since the last mount or check */
    bool card_lost;                      /*!< Card stopped answering, unmount pending (owner task) */
    bool parked;                         /*!< Parked for sleep */
    uint32_t io_users;                   /*!< Running io_begin() sections */
    esp_metalio_storage_owner_t owner;
    uint32_t claim_depth;                /*!< Nested claims of the owner */
    uint32_t mount_generation;           /*!< Incremented at every mount: drop caches when it changes */
    esp_err_t last_error;                /*!< Last mount / card init error (ESP_OK when none) */
    char mount_point[16];
    /* Valid while mounted */
    char card_name[8];                   /*!< CID product name */
    uint64_t card_bytes;                 /*!< Card capacity */
    uint32_t freq_khz;                   /*!< Real data clock */
    int bus_width;
    uint8_t fat_type;                    /*!< 1 FAT12, 2 FAT16, 3 FAT32 (FatFs FS_FATxx), 0 unknown */
    uint64_t total_bytes;                /*!< Volume size */
    uint64_t free_bytes;
} esp_metalio_storage_info_t;

/**
 * @brief Device init (`fs_sdcard`): store the configuration and mount when a card answers (never formats). Succeeds
 *        without a card.
 *
 * @param[in] config Parameters.
 * @param[out] device_handle Receives an opaque handle (not a dev_fs_fat_handle_t).
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized), ESP_ERR_NOT_SUPPORTED
 *         (format_if_mount_failed).
 */
esp_err_t esp_metalio_storage_init(const esp_metalio_storage_config_t *config, void **device_handle);

/**
 * @brief Device deinit: notify subscribers, unmount, forget the configuration. The owner is kept.
 *
 * @return ESP_OK, or ESP_ERR_INVALID_STATE while the USB MSC owner still has the raw card open.
 */
esp_err_t esp_metalio_storage_deinit(void *device_handle);

/**
 * @brief Take the card for `owner`.
 *
 * - From NONE: READER / WIFI mount the card if needed (the claim succeeds without a card; check
 *   esp_metalio_storage_is_mounted()); the calling task becomes the owner task. USB_MSC waits for io_begin()
 *   users (2 s), sends UNMOUNTING, unmounts and releases the SDMMC host; then get the card with
 *   esp_metalio_storage_raw_card_open().
 * - Same owner again: nested (count incremented).
 * - Another owner holds the card: ESP_ERR_INVALID_STATE, no waiting.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (other owner, parked, `fs_sdcard` not initialized,
 *         or I/O users did not finish: the claim is then not taken).
 */
esp_err_t esp_metalio_storage_claim(esp_metalio_storage_owner_t owner);

/**
 * @brief Release one claim of `owner`. At the last one the card becomes free (NONE); after USB_MSC the FAT is
 *        mounted again (fresh FatFs object: the host may have changed anything).
 *
 * USB MSC order: tinyusb_msc_delete_storage(), esp_metalio_storage_raw_card_close(), then this release.
 *
 * @return ESP_OK (the mount result is in esp_metalio_storage_is_mounted()), ESP_ERR_INVALID_ARG,
 *         ESP_ERR_INVALID_STATE (`owner` does not hold the card, or the last USB_MSC release while the raw card
 *         is still open).
 */
esp_err_t esp_metalio_storage_release(esp_metalio_storage_owner_t owner);

/** @brief Current owner. */
esp_metalio_storage_owner_t esp_metalio_storage_get_owner(void);

/** @brief Short name: "none", "reader", "usb_msc", "wifi" ("?" when out of range). */
const char *esp_metalio_storage_owner_name(esp_metalio_storage_owner_t owner);

/** @brief Parse an owner name (as printed by esp_metalio_storage_owner_name(), also "usb", "msc"). */
bool esp_metalio_storage_parse_owner(const char *name, esp_metalio_storage_owner_t *owner);

/** @brief True while the FAT is mounted. */
bool esp_metalio_storage_is_mounted(void);

/** @brief Mount point ("/sdcard"), or NULL before the device is initialized. */
const char *esp_metalio_storage_get_mount_point(void);

/**
 * @brief Fill a snapshot. Volume fields need a mount; the first call after a mount may scan the FAT (seconds on
 *        large cards without a valid FSInfo), with the storage lock held. FileSystemIface::get_capacity() of the
 *        adaptor reads the volume without this lock: call it under a READER/WIFI claim.
 */
esp_err_t esp_metalio_storage_get_info(esp_metalio_storage_info_t *info);

/**
 * @brief Poll the card (no card-detect pin on this board).
 *
 * Mounted: send CMD13; no answer -> CARD_LOST, UNMOUNTING, unmount, UNMOUNTED. Not mounted, attached and not
 * owned by USB MSC: try to mount (MOUNTED on success). Clears the I/O error flag.
 *
 * A lost card while READER/WIFI owns it and the caller is not the owner task: only flagged (CARD_LOST once,
 * io_begin refused, ESP_ERR_NOT_FOUND); the owner task's check() or last release unmounts it.
 *
 * @return ESP_OK when mounted after the check, ESP_ERR_NOT_FOUND (no card / not FAT / lost), ESP_ERR_INVALID_STATE
 *         (USB MSC owner, parked, not initialized, or I/O users did not finish so the lost card stays mounted).
 */
esp_err_t esp_metalio_storage_check(void);

/**
 * @brief Start a short file access while not holding a claim (lock-free counter). Unmounts wait for it.
 *        Do not call other functions of this module (except the lock-free getters is_mounted, get_owner,
 *        get_mount_point) until io_end(): an unmount waiting for this section holds the storage lock.
 * @return ESP_OK, or ESP_ERR_INVALID_STATE (not mounted, card lost, parked, or an unmount is waiting).
 */
esp_err_t esp_metalio_storage_io_begin(void);

/** @brief End a section started by esp_metalio_storage_io_begin() (only after it returned ESP_OK). */
void esp_metalio_storage_io_end(void);

/**
 * @brief For the USB MSC owner: initialize the SDMMC host and the card without a filesystem (stock
 *        InitRawCardForMsc), for tinyusb_msc_new_storage_sdmmc(). The card stays owned by this module.
 *
 * @param[out] card Receives the card; valid until esp_metalio_storage_raw_card_close().
 * @return ESP_OK (also when already open), ESP_ERR_INVALID_STATE (owner is not USB_MSC), ESP_ERR_NO_MEM, or the
 *         card init error.
 */
esp_err_t esp_metalio_storage_raw_card_open(sdmmc_card_t **card);

/** @brief Close the raw card (USB MSC owner), after TinyUSB stopped using it. Required before the release. */
esp_err_t esp_metalio_storage_raw_card_close(void);

/**
 * @brief Subscribe to mount events. @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already added),
 *        ESP_ERR_NO_MEM.
 */
esp_err_t esp_metalio_storage_add_event_cb(esp_metalio_storage_event_cb_t cb, void *user_ctx);

/** @brief Unsubscribe. @return ESP_OK or ESP_ERR_NOT_FOUND. */
esp_err_t esp_metalio_storage_remove_event_cb(esp_metalio_storage_event_cb_t cb, void *user_ctx);

/**
 * @brief Gate for internal flash writes (NVS, OTA, coredump erase): waits for a running EPD waveform, then keeps
 *        waveforms out until esp_metalio_storage_flash_unlock() (stock EpdFlashGuard + NvsAccessGuard).
 *
 * A flash write disables the cache and starves the EPD LCD DMA. The first call registers a panel refresh guard
 * that takes the same gate around every waveform. Order: gate, then esp_metalio_i2c_bus_lock_for_flash() at the
 * outermost level (drains I2C1). Nested calls from the same task are allowed. The guard is added at the SD device
 * init; when flash_lock is used before it, the first call adds it (untimed: waits for a running waveform).
 * Calling it while this task holds the I2C bus lock fails only after the gate wait (no core API to check first). While holding it, do not call the
 * panel, esp_metalio_panel_* or esp_metalio_power_rail_*, and do not wait for another task that does; do not call
 * it while holding the power-rail lock or a panel block (a waveform takes panel -> guard -> gate). SD card
 * writes do not need it (SDMMC does not disable the cache).
 *
 * @param timeout_ms Total wait for the gate and the bus; negative waits forever.
 * @return ESP_OK, ESP_ERR_TIMEOUT (also when the task already holds the I2C bus lock outside the gate), or the
 *         guard registration error (ESP_ERR_NO_MEM: four guards already registered).
 */
esp_err_t esp_metalio_storage_flash_lock(int32_t timeout_ms);

/** @brief Undo one esp_metalio_storage_flash_lock() of the current task. */
void esp_metalio_storage_flash_unlock(void);

#ifdef __cplusplus
}
#endif

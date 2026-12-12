/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * microSD card (`fs_sdcard`): mount with an internal-RAM DMA bounce buffer, card ownership (reader / USB MSC /
 * Wi-Fi), raw card for USB MSC, flash-write gate. Behaviour follows the stock SdCardManager (v2.0.83, MIT),
 * rewritten.
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_vfs_fat.h"
#include "diskio_sdmmc.h"
#include "ff.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/storage.h"
#include "esp_private/esp_gpio_reserve.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#if CONFIG_IDF_TARGET_ESP32S31
#include "soc/cnnt_io_mux_struct.h"
#endif
/* Sleep hook of the power feature (branch bm-power); without it the SD card is not parked for sleep. */
#if __has_include("brookesia/hal_metalio/board/power.h")
#include "brookesia/hal_metalio/board/power.h"
#define STORAGE_HAS_POWER_HOOK 1
#else
#define STORAGE_HAS_POWER_HOOK 0
#endif
#if STORAGE_HAS_POWER_HOOK && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag.h"
#include "esp_private/periph_ctrl.h"
#include "hal/usb_serial_jtag_ll.h"
#endif

static const char *TAG = "metalio_storage";

#define INIT_FREQ_RETRY_KHZ (100) /* Stock: second card init attempt at 100 kHz */
#define IO_DRAIN_MS         (2000) /* Wait for io_begin/io_end users before an unmount */
#define IO_DRAIN_STEP_MS    (10)

typedef struct {
    esp_metalio_storage_event_cb_t cb;
    void *ctx;
} subscriber_t;

typedef struct {
    bool attached;
    esp_metalio_storage_config_t cfg;
    char mount_point[16];
    sdmmc_card_t *card;          /* Mounted card (owned by esp_vfs_fat) or raw card (owned here) */
    bool mounted;
    bool raw_open;
    void *bounce;                /* DMA bounce buffer, allocated while the host is up */
    bool card_lost;              /* CMD13 failed while mounted; unmount deferred to the owner task */
    bool parked;                 /* Unmounted and pins held low for sleep */
    esp_metalio_storage_owner_t owner;
    TaskHandle_t owner_task;     /* Task of the first READER/WIFI claim */
    uint32_t depth;
    uint32_t generation;
    esp_err_t last_error;
    subscriber_t subs[ESP_METALIO_STORAGE_EVENT_CB_MAX];
} storage_t;

static storage_t s_st;
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex; /* Recursive: state, mount transitions and subscriber calls */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
/* Read by the transaction hook in the SDMMC caller's context */
static volatile uint32_t s_init_freq_khz = SDMMC_FREQ_PROBING;
static volatile bool s_io_error;

/* Lock-free view for io_begin/io_end and the simple getters (written under s_mutex, read anywhere) */
static portMUX_TYPE s_io_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_io_count;
static bool s_io_draining;
static bool s_pub_io_open;       /* mounted && !card_lost && !parked */
static bool s_pub_mounted;
static esp_metalio_storage_owner_t s_pub_owner;
static const char *s_pub_mount_point;

/* Flash-write gate */
static StaticSemaphore_t s_gate_storage;
static SemaphoreHandle_t s_gate;  /* Recursive */
static StaticSemaphore_t s_guard_reg_storage;
static SemaphoreHandle_t s_guard_reg; /* Serializes the one-time guard registration */
static bool s_guard_added;
static uint32_t s_gate_depth;     /* Only touched by the gate holder */

static void init_mutexes(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_mutex_storage);
        s_gate = xSemaphoreCreateRecursiveMutexStatic(&s_gate_storage);
        s_guard_reg = xSemaphoreCreateMutexStatic(&s_guard_reg_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
}

static void lock(void)
{
    init_mutexes();
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
}

/* Copy the state to the lock-free view; called with s_mutex held. */
static void publish(void)
{
    portENTER_CRITICAL(&s_io_mux);
    s_pub_mounted = s_st.mounted;
    s_pub_io_open = s_st.mounted && !s_st.card_lost && !s_st.parked;
    s_pub_owner = s_st.owner;
    s_pub_mount_point = s_st.attached ? s_st.mount_point : NULL;
    portEXIT_CRITICAL(&s_io_mux);
}

static void unlock(void)
{
    publish();
    xSemaphoreGiveRecursive(s_mutex);
}

/* Refuse new io_begin() and wait for the running ones (called with s_mutex held; io_end needs no lock). */
static esp_err_t drain_io_locked(void)
{
    portENTER_CRITICAL(&s_io_mux);
    s_io_draining = true;
    portEXIT_CRITICAL(&s_io_mux);
    for (int waited = 0;; waited += IO_DRAIN_STEP_MS) {
        portENTER_CRITICAL(&s_io_mux);
        const uint32_t count = s_io_count;
        portEXIT_CRITICAL(&s_io_mux);
        if (count == 0) {
            return ESP_OK;
        }
        if (waited >= IO_DRAIN_MS) {
            ESP_LOGW(TAG, "%u I/O user(s) still active after %d ms: not unmounting", (unsigned)count, IO_DRAIN_MS);
            portENTER_CRITICAL(&s_io_mux);
            s_io_draining = false;
            portEXIT_CRITICAL(&s_io_mux);
            return ESP_ERR_INVALID_STATE;
        }
        vTaskDelay(pdMS_TO_TICKS(IO_DRAIN_STEP_MS));
    }
}

static void end_drain(void)
{
    portENTER_CRITICAL(&s_io_mux);
    s_io_draining = false;
    portEXIT_CRITICAL(&s_io_mux);
}

static void notify(esp_metalio_storage_event_t event)
{
    for (int i = 0; i < ESP_METALIO_STORAGE_EVENT_CB_MAX; i++) {
        if (s_st.subs[i].cb != NULL) {
            s_st.subs[i].cb(event, s_st.subs[i].ctx);
        }
    }
}

/* ------------------------------------------------------------------------------------------- host hooks */

/* The host may DMA straight only from internal DMA-capable RAM; PSRAM buffers go through the bounce buffer
 * (stock S31). */
static bool check_buffer_internal(int slot, const void *buf, size_t size)
{
    return esp_ptr_dma_capable(buf) && sdmmc_host_check_buffer_alignment(slot, buf, size);
}

static esp_err_t do_transaction(int slot, sdmmc_command_t *cmd)
{
    if (cmd->opcode == MMC_GO_IDLE_STATE) {
        /* Every identification runs at this attempt's clock; the data clock is negotiated afterwards. */
        const esp_err_t ret = sdmmc_host_set_card_clk(slot, s_init_freq_khz);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    const esp_err_t ret = sdmmc_host_do_transaction(slot, cmd);
    if (((ret != ESP_OK) || (cmd->error != ESP_OK)) && (cmd->datalen > 0) &&
            ((cmd->opcode == MMC_READ_BLOCK_SINGLE) || (cmd->opcode == MMC_READ_BLOCK_MULTIPLE) ||
             (cmd->opcode == MMC_WRITE_BLOCK_SINGLE) || (cmd->opcode == MMC_WRITE_BLOCK_MULTIPLE))) {
        s_io_error = true;
    }
    return ret;
}

static esp_err_t prepare_host(sdmmc_host_t *host, sdmmc_slot_config_t *slot)
{
    if (s_st.bounce == NULL) {
        s_st.bounce = heap_caps_malloc(ESP_METALIO_STORAGE_BOUNCE_BYTES,
                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_CACHE_ALIGNED);
        if (s_st.bounce == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    *host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    host->slot = s_st.cfg.slot;
    host->max_freq_khz = (int)s_st.cfg.max_freq_khz;
    host->do_transaction = do_transaction;
    host->dma_aligned_buffer = s_st.bounce;
    host->unaligned_multi_block_rw_max_chunk_size = ESP_METALIO_STORAGE_BOUNCE_BYTES / 512;
    host->check_buffer_alignment = check_buffer_internal;

    /* A sleep path may hold the SD pads; release them before every host start (stock PreparePinsForMount).
     * Also drop the GPIO reservation: the IDF SD host drives D3 high with gpio_config() (reserves it) and its
     * deinit does not revoke it, so every remount logged "gpio: conflict found for GPIO[23]". */
    const int pins[] = {s_st.cfg.clk, s_st.cfg.cmd, s_st.cfg.d0, s_st.cfg.d1, s_st.cfg.d2, s_st.cfg.d3};
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) {
            (void)gpio_hold_dis((gpio_num_t)pins[i]);
            (void)esp_gpio_revoke(1ULL << pins[i]);
        }
    }
    *slot = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();
    slot->clk = (gpio_num_t)s_st.cfg.clk;
    slot->cmd = (gpio_num_t)s_st.cfg.cmd;
    slot->d0 = (gpio_num_t)s_st.cfg.d0;
    slot->d1 = (gpio_num_t)s_st.cfg.d1;
    slot->d2 = (gpio_num_t)s_st.cfg.d2;
    slot->d3 = (gpio_num_t)s_st.cfg.d3;
    slot->cd = (gpio_num_t)s_st.cfg.cd;
    slot->wp = (gpio_num_t)s_st.cfg.wp;
    slot->width = (uint8_t)s_st.cfg.bus_width;
    slot->flags = s_st.cfg.slot_flags;
    return ESP_OK;
}

static void free_bounce(void)
{
    heap_caps_free(s_st.bounce);
    s_st.bounce = NULL;
}

/* ------------------------------------------------------------------------------------------- mount */

/* Errors where a slower identification clock may help (CRC / bad response). Not: card answered but no FAT
 * (ESP_FAIL), no memory, or a timeout (normal result without a card: a retry would only add delay). */
static bool retry_slower(esp_err_t ret)
{
    return (ret != ESP_OK) && (ret != ESP_FAIL) && (ret != ESP_ERR_NO_MEM) && (ret != ESP_ERR_TIMEOUT);
}

static esp_err_t mount_locked(void)
{
    if (s_st.mounted) {
        return ESP_OK;
    }
    if (!s_st.attached || s_st.raw_open || s_st.parked || (s_st.owner == ESP_METALIO_STORAGE_OWNER_USB_MSC)) {
        return ESP_ERR_INVALID_STATE;
    }
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    esp_err_t ret = prepare_host(&host, &slot);
    if (ret != ESP_OK) {
        s_st.last_error = ret;
        return ret;
    }
    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false, /* Never format the user's card (init rejects true) */
        .max_files = (int)s_st.cfg.max_files,
        .allocation_unit_size = s_st.cfg.allocation_unit_size,
    };
    sdmmc_card_t *card = NULL;
    s_init_freq_khz = SDMMC_FREQ_PROBING;
    ret = esp_vfs_fat_sdmmc_mount(s_st.mount_point, &host, &slot, &mount_cfg, &card);
    if (retry_slower(ret)) {
        ESP_LOGW(TAG, "Card init at %d kHz failed (%s), retry at %d kHz", SDMMC_FREQ_PROBING, esp_err_to_name(ret),
                 INIT_FREQ_RETRY_KHZ);
        s_init_freq_khz = INIT_FREQ_RETRY_KHZ;
        ret = esp_vfs_fat_sdmmc_mount(s_st.mount_point, &host, &slot, &mount_cfg, &card);
    }
    s_st.last_error = ret;
    if (ret != ESP_OK) {
        free_bounce();
        if (ret == ESP_FAIL) {
            ESP_LOGW(TAG, "Card answered but has no FAT volume (exFAT or unformatted?); not formatting");
        } else {
            ESP_LOGW(TAG, "No card at %s: %s", s_st.mount_point, esp_err_to_name(ret));
        }
        return ret;
    }
    s_st.card = card;
    s_st.mounted = true;
    s_st.card_lost = false;
    s_st.generation++;
    s_io_error = false;
    publish();
    int freq = 0;
    (void)sdmmc_host_get_real_freq(card->host.slot, &freq);
    ESP_LOGI(TAG, "Mounted %s: %s, %llu MB, %d-bit, %d kHz (init %u kHz)", s_st.mount_point, card->cid.name,
             (unsigned long long)card->csd.capacity * card->csd.sector_size / (1024 * 1024),
             1 << card->log_bus_width, freq,
             (unsigned)s_init_freq_khz);
    notify(ESP_METALIO_STORAGE_EVENT_MOUNTED);
    return ESP_OK;
}

static esp_err_t unmount_locked(void)
{
    if (!s_st.mounted) {
        return ESP_OK;
    }
    esp_err_t ret = drain_io_locked();
    if (ret != ESP_OK) {
        return ret;
    }
    notify(ESP_METALIO_STORAGE_EVENT_UNMOUNTING);
    ret = esp_vfs_fat_sdcard_unmount(s_st.mount_point, s_st.card);
    if (ret == ESP_ERR_INVALID_ARG) {
        /* Card not registered: nothing was torn down */
        ESP_LOGE(TAG, "Unmount %s failed: %s", s_st.mount_point, esp_err_to_name(ret));
        end_drain();
        return ret;
    }
    if (ret != ESP_OK) {
        /* Later failures (VFS unregister) come after FatFs, the card and the host were already released */
        ESP_LOGW(TAG, "Unmount %s: %s (card released anyway)", s_st.mount_point, esp_err_to_name(ret));
    }
    s_st.card = NULL;
    s_st.mounted = false;
    s_st.card_lost = false;
    publish();
    end_drain();
    free_bounce();
    ESP_LOGI(TAG, "Unmounted %s", s_st.mount_point);
    notify(ESP_METALIO_STORAGE_EVENT_UNMOUNTED);
    return ESP_OK;
}

static void raw_close_locked(void)
{
    if (!s_st.raw_open) {
        return;
    }
    sdmmc_card_t *card = s_st.card;
    if (card->host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        (void)card->host.deinit_p(card->host.slot);
    } else {
        (void)card->host.deinit();
    }
    free(card);
    s_st.card = NULL;
    s_st.raw_open = false;
    free_bounce();
    ESP_LOGI(TAG, "Raw card closed");
}

/* ------------------------------------------------------------------------------------------- sleep */

static esp_err_t register_guard_once(void);

#if STORAGE_HAS_POWER_HOOK
/* Stock MetalioSd_HoldPinsLow + LatchForSleep: SDIO pads back to GPIO, CLK/CMD/D0..D3 push-pull low, held. */
static void park_pins(void)
{
#if CONFIG_IDF_TARGET_ESP32S31
    CNNT_PAD_CTRL.sdio_clk.sdio_clk_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_clk.sdio_clk_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_cmd.sdio_cmd_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_cmd.sdio_cmd_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data0.sdio_data0_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data0.sdio_data0_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data1.sdio_data1_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data1.sdio_data1_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data2.sdio_data2_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data2.sdio_data2_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data3.sdio_data3_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data3.sdio_data3_fun_wpd = 1;
    CNNT_PAD_CTRL.ctrl.sdio_pad_pin_ctrl_ded_sel = 0;
#endif
    const int pins[] = {s_st.cfg.clk, s_st.cfg.cmd, s_st.cfg.d0, s_st.cfg.d1, s_st.cfg.d2, s_st.cfg.d3};
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] < 0) {
            continue;
        }
        const gpio_num_t pin = (gpio_num_t)pins[i];
        (void)gpio_hold_dis(pin);
        (void)esp_gpio_revoke(1ULL << pins[i]);
        esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
        const gpio_config_t conf = {
            .pin_bit_mask = 1ULL << pins[i],
            .mode = GPIO_MODE_INPUT_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        (void)gpio_config(&conf);
        (void)gpio_set_level(pin, 0);
        (void)gpio_hold_en(pin);
    }
}

/* Before light/deep sleep (stock power_hw_sd_park): wait for I/O users, unmount, park the pins. Refused while
 * USB MSC owns the card. Claims are kept; owners see UNMOUNTING, then MOUNTED with a new generation. */
static esp_err_t sleep_prepare(bool deep, void *ctx)
{
    (void)ctx;
    lock();
    esp_err_t ret = ESP_OK;
    if (!s_st.attached || s_st.parked) {
        goto out;
    }
    if (s_st.owner == ESP_METALIO_STORAGE_OWNER_USB_MSC) {
        ESP_LOGW(TAG, "Sleep refused: USB MSC owns the card");
        ret = ESP_ERR_INVALID_STATE;
        goto out;
    }
    ret = unmount_locked();
    if (ret != ESP_OK) {
        goto out;
    }
    park_pins();
    s_st.parked = true;
    ESP_LOGI(TAG, "SD parked for %s sleep", deep ? "deep" : "light");
out:
    unlock();
    return ret;
}

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#define USJ_REVIVE_WAIT_MS (100) /* stock waits 800 ms; shorter here: the power mutex is held during resume */
#define USJ_REVIVE_STEP_MS (20)

/* Port of the stock ReviveUsjAfterSdRestore() (power_hw.cc v2.0.83, MIT): after the SD/CNNT pads are restored,
 * switch the USB-Serial/JTAG bus clock, PHY defaults and pad on again (same IDF 6.2 LL calls), then wait for the
 * host to see it (at most 100 ms; not connected yet is normal, the host re-enumerates later). The USJ
 * configuration itself is kept. */
static void revive_usj(void)
{
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
    }
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);
    int waited = 0;
    while ((waited < USJ_REVIVE_WAIT_MS) && !usb_serial_jtag_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(USJ_REVIVE_STEP_MS));
        waited += USJ_REVIVE_STEP_MS;
    }
    ESP_LOGI(TAG, "USJ revive after SD restore: connected=%d, waited %d ms", usb_serial_jtag_is_connected(), waited);
}
#endif

/* After light sleep (stock power_hw_sd_restore): release the holds and mount again, then revive the USJ console
 * (outside the module lock: it may wait up to 100 ms). */
static void sleep_resume(void *ctx)
{
    (void)ctx;
    lock();
    const bool was_parked = s_st.parked;
    if (s_st.parked) {
        s_st.parked = false; /* prepare_host() releases the pad holds */
        if (s_st.owner != ESP_METALIO_STORAGE_OWNER_USB_MSC) {
            (void)mount_locked();
        }
    }
    unlock();
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    if (was_parked) {
        revive_usj();
    }
#else
    (void)was_parked;
#endif
}
#endif

static void register_sleep_hook(void)
{
#if STORAGE_HAS_POWER_HOOK
    static bool s_added;
    if (!s_added) {
        const esp_err_t ret = esp_metalio_power_add_sleep_hook(sleep_prepare, sleep_resume, NULL);
        s_added = (ret == ESP_OK) || (ret == ESP_ERR_INVALID_STATE);
        if (!s_added) {
            ESP_LOGW(TAG, "Sleep hook not added: %s", esp_err_to_name(ret));
        }
    }
#endif
}

/* ------------------------------------------------------------------------------------------- device */

esp_err_t esp_metalio_storage_init(const esp_metalio_storage_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || (config->mount_point == NULL) ||
            (config->mount_point[0] != '/') || (strlen(config->mount_point) >= sizeof(s_st.mount_point)) ||
            ((config->bus_width != 1) && (config->bus_width != 4)) || (config->max_files == 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (config->format_if_mount_failed) {
        ESP_LOGE(TAG, "format_if_mount_failed is not supported (user cards are never formatted)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    lock();
    if (s_st.attached) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_st.cfg = *config;
    strlcpy(s_st.mount_point, config->mount_point, sizeof(s_st.mount_point));
    s_st.cfg.mount_point = s_st.mount_point;
    s_st.attached = true;
    if (s_st.owner != ESP_METALIO_STORAGE_OWNER_USB_MSC) {
        (void)mount_locked(); /* No card is not an error for the device */
    }
    *device_handle = &s_st;
    unlock();
    /* Outside s_mutex: lock orders are panel guard -> gate and power -> storage. */
    const esp_err_t guard_ret = register_guard_once();
    if (guard_ret != ESP_OK) {
        ESP_LOGW(TAG, "Refresh guard not added: %s", esp_err_to_name(guard_ret));
    }
    register_sleep_hook();
    return ESP_OK;
}

esp_err_t esp_metalio_storage_deinit(void *device_handle)
{
    if (device_handle != &s_st) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t ret = ESP_OK;
    if (s_st.raw_open) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ret = unmount_locked();
        if (ret == ESP_OK) {
            s_st.attached = false;
        }
    }
    unlock();
    return ret;
}

/* ------------------------------------------------------------------------------------------- ownership */

static bool valid_owner(esp_metalio_storage_owner_t owner)
{
    return (owner > ESP_METALIO_STORAGE_OWNER_NONE) && (owner < ESP_METALIO_STORAGE_OWNER_MAX);
}

esp_err_t esp_metalio_storage_claim(esp_metalio_storage_owner_t owner)
{
    if (!valid_owner(owner)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t ret = ESP_OK;
    if (!s_st.attached) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (s_st.owner == owner) {
        s_st.depth++;
    } else if (s_st.parked) {
        ret = ESP_ERR_INVALID_STATE; /* Sleep in progress */
    } else if (s_st.owner != ESP_METALIO_STORAGE_OWNER_NONE) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (owner == ESP_METALIO_STORAGE_OWNER_USB_MSC) {
        ret = unmount_locked();
        if (ret == ESP_OK) {
            s_st.owner = owner;
            s_st.depth = 1;
        }
    } else {
        s_st.owner = owner;
        s_st.owner_task = xTaskGetCurrentTaskHandle();
        s_st.depth = 1;
        if (s_st.card_lost) {
            (void)unmount_locked(); /* A loss seen while free: drop the dead FatFs object first */
        }
        (void)mount_locked();
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Claimed by %s (depth %u, %s)", esp_metalio_storage_owner_name(owner), (unsigned)s_st.depth,
                 s_st.mounted ? "mounted" : "not mounted");
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_storage_release(esp_metalio_storage_owner_t owner)
{
    if (!valid_owner(owner)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if ((s_st.owner != owner) || (s_st.depth == 0) ||
            ((owner == ESP_METALIO_STORAGE_OWNER_USB_MSC) && (s_st.depth == 1) && s_st.raw_open)) {
        /* USB MSC: delete the TinyUSB storage and close the raw card first (TinyUSB still uses it) */
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (--s_st.depth == 0) {
        s_st.owner = ESP_METALIO_STORAGE_OWNER_NONE;
        s_st.owner_task = NULL;
        if (owner == ESP_METALIO_STORAGE_OWNER_USB_MSC) {
            if (s_st.attached) {
                (void)mount_locked(); /* Fresh FatFs object: the host may have written anything */
            }
        } else if (s_st.card_lost && (unmount_locked() == ESP_OK)) {
            /* Loss deferred while the owner had files open: the owner is done with them now */
            (void)mount_locked();
        }
        ESP_LOGI(TAG, "Released by %s (%s)", esp_metalio_storage_owner_name(owner),
                 s_st.mounted ? "mounted" : "not mounted");
    }
    unlock();
    return ESP_OK;
}

esp_metalio_storage_owner_t esp_metalio_storage_get_owner(void)
{
    portENTER_CRITICAL(&s_io_mux);
    const esp_metalio_storage_owner_t owner = s_pub_owner;
    portEXIT_CRITICAL(&s_io_mux);
    return owner;
}

const char *esp_metalio_storage_owner_name(esp_metalio_storage_owner_t owner)
{
    static const char *const names[ESP_METALIO_STORAGE_OWNER_MAX] = {"none", "reader", "usb_msc", "wifi"};
    return ((int)owner >= 0 && owner < ESP_METALIO_STORAGE_OWNER_MAX) ? names[owner] : "?";
}

bool esp_metalio_storage_parse_owner(const char *name, esp_metalio_storage_owner_t *owner)
{
    if ((name == NULL) || (owner == NULL)) {
        return false;
    }
    for (int i = 0; i < ESP_METALIO_STORAGE_OWNER_MAX; i++) {
        if (strcmp(name, esp_metalio_storage_owner_name((esp_metalio_storage_owner_t)i)) == 0) {
            *owner = (esp_metalio_storage_owner_t)i;
            return true;
        }
    }
    if ((strcmp(name, "usb") == 0) || (strcmp(name, "msc") == 0)) {
        *owner = ESP_METALIO_STORAGE_OWNER_USB_MSC;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------------------------------- state */

bool esp_metalio_storage_is_mounted(void)
{
    portENTER_CRITICAL(&s_io_mux);
    const bool mounted = s_pub_mounted;
    portEXIT_CRITICAL(&s_io_mux);
    return mounted;
}

const char *esp_metalio_storage_get_mount_point(void)
{
    portENTER_CRITICAL(&s_io_mux);
    const char *mount_point = s_pub_mount_point;
    portEXIT_CRITICAL(&s_io_mux);
    return mount_point;
}

esp_err_t esp_metalio_storage_io_begin(void)
{
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&s_io_mux);
    if (s_pub_io_open && !s_io_draining) {
        s_io_count++;
        ret = ESP_OK;
    }
    portEXIT_CRITICAL(&s_io_mux);
    return ret;
}

void esp_metalio_storage_io_end(void)
{
    portENTER_CRITICAL(&s_io_mux);
    if (s_io_count > 0) {
        s_io_count--;
    }
    portEXIT_CRITICAL(&s_io_mux);
}

esp_err_t esp_metalio_storage_get_info(esp_metalio_storage_info_t *info)
{
    if (info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(info, 0, sizeof(*info));
    lock();
    info->attached = s_st.attached;
    info->mounted = s_st.mounted;
    info->raw_card_open = s_st.raw_open;
    info->io_error = s_io_error;
    info->card_lost = s_st.card_lost;
    info->parked = s_st.parked;
    info->owner = s_st.owner;
    info->claim_depth = s_st.depth;
    portENTER_CRITICAL(&s_io_mux);
    info->io_users = s_io_count;
    portEXIT_CRITICAL(&s_io_mux);
    info->mount_generation = s_st.generation;
    info->last_error = s_st.last_error;
    strlcpy(info->mount_point, s_st.mount_point, sizeof(info->mount_point));
    esp_err_t ret = ESP_OK;
    if (s_st.mounted && !s_st.card_lost) {
        const sdmmc_card_t *card = s_st.card;
        memcpy(info->card_name, card->cid.name, sizeof(info->card_name) - 1);
        info->card_bytes = (uint64_t)card->csd.capacity * card->csd.sector_size;
        int freq = 0;
        (void)sdmmc_host_get_real_freq(card->host.slot, &freq);
        info->freq_khz = (uint32_t)freq;
        info->bus_width = 1 << card->log_bus_width;
        const char drive[3] = {(char)('0' + ff_diskio_get_pdrv_card(card)), ':', '\0'};
        DWORD free_clusters = 0;
        FATFS *fs = NULL;
        if (f_getfree(drive, &free_clusters, &fs) == FR_OK) {
            info->fat_type = fs->fs_type;
#if FF_MAX_SS != FF_MIN_SS
            const uint64_t cluster_bytes = (uint64_t)fs->csize * fs->ssize;
#else
            const uint64_t cluster_bytes = (uint64_t)fs->csize * FF_MIN_SS;
#endif
            info->total_bytes = (uint64_t)(fs->n_fatent - 2) * cluster_bytes;
            info->free_bytes = (uint64_t)free_clusters * cluster_bytes;
        } else {
            ret = ESP_FAIL;
        }
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_storage_check(void)
{
    lock();
    esp_err_t ret = ESP_OK;
    if (!s_st.attached || s_st.parked || (s_st.owner == ESP_METALIO_STORAGE_OWNER_USB_MSC)) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (s_st.mounted) {
        if (!s_st.card_lost) {
            ret = sdmmc_get_status(s_st.card);
            if (ret != ESP_OK) {
                ret = sdmmc_get_status(s_st.card); /* One retry: a single CMD13 may hit a busy card */
            }
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Card lost: %s", esp_err_to_name(ret));
                s_st.card_lost = true; /* New io_begin() refused from here */
                s_st.last_error = ret;
                publish();
                notify(ESP_METALIO_STORAGE_EVENT_CARD_LOST);
            }
        }
        if (s_st.card_lost) {
            const bool held_elsewhere = ((s_st.owner == ESP_METALIO_STORAGE_OWNER_READER) ||
                                         (s_st.owner == ESP_METALIO_STORAGE_OWNER_WIFI)) &&
                                        (s_st.owner_task != xTaskGetCurrentTaskHandle());
            if (held_elsewhere) {
                /* The owner task may be inside FatFs: it unmounts by its own check() or at its last release */
                ret = ESP_ERR_NOT_FOUND;
            } else if (unmount_locked() != ESP_OK) {
                ret = ESP_ERR_INVALID_STATE; /* I/O users did not finish: still mounted, flagged lost */
            } else {
                ret = ESP_ERR_NOT_FOUND;
            }
        }
        s_io_error = false;
    } else {
        ret = (mount_locked() == ESP_OK) ? ESP_OK : ESP_ERR_NOT_FOUND;
        s_io_error = false;
    }
    unlock();
    return ret;
}

/* ------------------------------------------------------------------------------------------- raw card */

esp_err_t esp_metalio_storage_raw_card_open(sdmmc_card_t **card)
{
    if (card == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t ret = ESP_OK;
    if (!s_st.attached || s_st.parked || (s_st.owner != ESP_METALIO_STORAGE_OWNER_USB_MSC) || s_st.mounted) {
        ret = ESP_ERR_INVALID_STATE;
        goto out;
    }
    if (s_st.raw_open) {
        *card = s_st.card;
        goto out;
    }
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    ret = prepare_host(&host, &slot);
    if (ret != ESP_OK) {
        goto out;
    }
    sdmmc_card_t *raw = calloc(1, sizeof(*raw));
    if (raw == NULL) {
        free_bounce();
        ret = ESP_ERR_NO_MEM;
        goto out;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        s_init_freq_khz = (attempt == 0) ? SDMMC_FREQ_PROBING : INIT_FREQ_RETRY_KHZ;
        ret = host.init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SDMMC host init: %s", esp_err_to_name(ret));
            break;
        }
        ret = sdmmc_host_init_slot(host.slot, &slot);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SDMMC slot init: %s", esp_err_to_name(ret));
            break; /* No slot added: the empty controller stays allocated and is reused by the next mount/open (as IDF mount) */
        }
        ret = sdmmc_card_init(&host, raw);
        if (ret == ESP_OK) {
            ret = sdmmc_get_status(raw);
        }
        if (ret == ESP_OK) {
            break;
        }
        (void)host.deinit_p(host.slot);
        if (!retry_slower(ret)) {
            break;
        }
        ESP_LOGW(TAG, "Raw card init attempt %d: %s", attempt + 1, esp_err_to_name(ret));
    }
    s_st.last_error = ret;
    if (ret != ESP_OK) {
        free(raw);
        free_bounce();
        goto out;
    }
    s_st.card = raw;
    s_st.raw_open = true;
    *card = raw;
    ESP_LOGI(TAG, "Raw card ready for USB MSC (init %u kHz)", (unsigned)s_init_freq_khz);
out:
    unlock();
    return ret;
}

esp_err_t esp_metalio_storage_raw_card_close(void)
{
    lock();
    esp_err_t ret = ESP_OK;
    if (s_st.owner != ESP_METALIO_STORAGE_OWNER_USB_MSC) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        raw_close_locked();
    }
    unlock();
    return ret;
}

/* ------------------------------------------------------------------------------------------- events */

esp_err_t esp_metalio_storage_add_event_cb(esp_metalio_storage_event_cb_t cb, void *user_ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t ret = ESP_ERR_NO_MEM;
    int free_slot = -1;
    for (int i = 0; i < ESP_METALIO_STORAGE_EVENT_CB_MAX; i++) {
        if ((s_st.subs[i].cb == cb) && (s_st.subs[i].ctx == user_ctx)) {
            free_slot = -2;
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        if ((s_st.subs[i].cb == NULL) && (free_slot == -1)) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        s_st.subs[free_slot] = (subscriber_t) {
            .cb = cb, .ctx = user_ctx
        };
        ret = ESP_OK;
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_storage_remove_event_cb(esp_metalio_storage_event_cb_t cb, void *user_ctx)
{
    lock();
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < ESP_METALIO_STORAGE_EVENT_CB_MAX; i++) {
        if ((cb != NULL) && (s_st.subs[i].cb == cb) && (s_st.subs[i].ctx == user_ctx)) {
            memset(&s_st.subs[i], 0, sizeof(s_st.subs[i]));
            ret = ESP_OK;
            break;
        }
    }
    unlock();
    return ret;
}

/* ------------------------------------------------------------------------------------------- flash gate */

/* Refresh guard: a waveform holds the gate from before power-up to after power-off. */
static void guard_begin(void *ctx)
{
    (void)ctx;
    xSemaphoreTakeRecursive(s_gate, portMAX_DELAY);
}

static void guard_end(void *ctx)
{
    (void)ctx;
    xSemaphoreGiveRecursive(s_gate);
}

/* Milliseconds to ticks, rounded up so a short timeout still waits. */
static TickType_t to_ticks(int32_t timeout_ms)
{
    if (timeout_ms < 0) {
        return portMAX_DELAY;
    }
    const uint64_t ticks = ((uint64_t)timeout_ms * configTICK_RATE_HZ + 999) / 1000;
    return (ticks >= portMAX_DELAY) ? (portMAX_DELAY - 1) : (TickType_t)ticks;
}

/* Add the refresh guard once. Not under the gate or s_mutex: adding waits for a running waveform. */
static esp_err_t register_guard_once(void)
{
    init_mutexes();
    if (__atomic_load_n(&s_guard_added, __ATOMIC_ACQUIRE)) {
        return ESP_OK;
    }
    xSemaphoreTake(s_guard_reg, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (!s_guard_added) {
        ret = esp_metalio_panel_add_refresh_guard(guard_begin, guard_end, NULL);
        if ((ret == ESP_OK) || (ret == ESP_ERR_INVALID_STATE)) {
            __atomic_store_n(&s_guard_added, true, __ATOMIC_RELEASE);
            ret = ESP_OK;
        }
    }
    xSemaphoreGive(s_guard_reg);
    return ret;
}

esp_err_t esp_metalio_storage_flash_lock(int32_t timeout_ms)
{
    /* Normally done at the SD device init; here only when flash_lock is used without it (untimed wait). */
    const esp_err_t reg = register_guard_once();
    if (reg != ESP_OK) {
        return reg;
    }
    const TickType_t start = xTaskGetTickCount();
    if (xSemaphoreTakeRecursive(s_gate, to_ticks(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_gate_depth == 0) {
        /* One budget for both waits */
        int32_t bus_ms = timeout_ms;
        if (timeout_ms >= 0) {
            const uint64_t spent_ms = (uint64_t)(xTaskGetTickCount() - start) * 1000 / configTICK_RATE_HZ;
            bus_ms = (spent_ms >= (uint64_t)timeout_ms) ? 0 : (int32_t)(timeout_ms - spent_ms);
        }
        if (!esp_metalio_i2c_bus_lock_for_flash(bus_ms)) {
            xSemaphoreGiveRecursive(s_gate);
            return ESP_ERR_TIMEOUT;
        }
    }
    s_gate_depth++;
    return ESP_OK;
}

void esp_metalio_storage_flash_unlock(void)
{
    init_mutexes();
    if ((xSemaphoreGetMutexHolder(s_gate) != xTaskGetCurrentTaskHandle()) || (s_gate_depth == 0)) {
        return;
    }
    if (--s_gate_depth == 0) {
        esp_metalio_i2c_bus_unlock();
    }
    xSemaphoreGiveRecursive(s_gate);
}

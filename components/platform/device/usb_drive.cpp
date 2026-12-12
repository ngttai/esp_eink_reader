// USB drive (Transfer > USB): the SD card as a USB mass storage disk, done the way the stock does it
// (usb_virtual_disk.cc, v2.0.83) on the S31. TinyUSB runs on the USB OTG HS port, and the analog switch ANA_SW
// (GPIO36) moves the USB-C data lines from USB-Serial/JTAG (1) to OTG (0).
// esp_tinyusb only serves sectors: its own FAT mounting is off (auto_mount_off). The FAT stays with the board
// storage module, which unmounts it for the USB_MSC owner and mounts a fresh one when the drive ends.
// Unlike the stock, a host eject (SCSI START STOP UNIT with LoEj) ends the drive.
// One task owns a whole session: start, wait for a stop request, stop. Nothing else touches TinyUSB.
#include "platform/platform.hpp"

#include <atomic>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_private/periph_ctrl.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "device/usbd_pvt.h" // usbd_defer_func()

#include "brookesia/hal_metalio/board/storage.h"

namespace plat {
void card_log_hold(bool on); // platform_device.cpp: keeps the card log writer out of the card
void usb_drive_init();
} // namespace plat

namespace {

const char *TAG = "usb_drive";
constexpr gpio_num_t ANA_SW = GPIO_NUM_36;  // 1: USB-Serial/JTAG, 0: USB OTG (board HW 1.4)
constexpr uint32_t DISCONNECT_MS = 250;      // stock kUsbDisconnectMs: the host sees a clean detach
constexpr uint32_t SETTLE_MS = 100;          // stock kUsbRouteSettleMs
constexpr uint32_t PARK_MS = 2000;           // the TinyUSB task must finish its queued work within this
constexpr uint32_t STOP_WAIT_MS = 6000;

std::atomic<plat::UsbDrive> s_state{plat::UsbDrive::Off};
std::atomic<plat::UsbNote> s_note{plat::UsbNote::None};
std::atomic<bool> s_stop_wanted{false};
std::atomic<bool> s_ejected{false};
TaskHandle_t s_task;
SemaphoreHandle_t s_parked;
esp_pm_lock_handle_t s_pm;
tinyusb_msc_storage_handle_t s_storage;

// Descriptors as the stock (Espressif VID, PID 0x4002), MSC only.
constexpr int DESC_LEN = TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN;
const tusb_desc_device_t DEVICE = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0x00,
    .bDeviceSubClass = 0x00,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,
    .idProduct = 0x4002,
    .bcdDevice = 0x0100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};
const uint8_t FS_CONFIG[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(0, 0, 0x01, 0x81, 64),
};
const uint8_t HS_CONFIG[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(0, 0, 0x01, 0x81, 512),
};
const char LANG_EN_US[] = {0x09, 0x04};
const char *STRINGS[] = {LANG_EN_US, "Metalio", "ESP32-S31 SD Reader", "123456", "MSC"};

void route_to_otg()
{
    gpio_set_level(ANA_SW, 0);
}

// Stock RoutePhyToUsj() for the S31: the host first sees USJ leave, then the lines switch back and USJ attaches
// again, so it does not reuse the enumeration from before the switch.
void route_to_usj()
{
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
    }
    usb_serial_jtag_ll_phy_enable_pad(false);
    gpio_set_level(ANA_SW, 1);
    vTaskDelay(pdMS_TO_TICKS(DISCONNECT_MS));
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
}

// esp_restart(), panics and watchdog resets on the S31 reset only the CPUs: GPIO36 would stay on OTG. The
// bootloader hook (bootloader_components/ana_sw_hook) covers resets this handler does not see.
void shutdown_handler()
{
    gpio_set_level(ANA_SW, 1);
    usb_serial_jtag_ll_phy_enable_pad(true);
}

void request_stop()
{
    s_stop_wanted.store(true);
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

void usb_event(tinyusb_event_t *event, void *)
{
    // ATTACHED comes when the host has configured the device, DETACHED when it is gone or unconfigured.
    plat::UsbDrive expected = event->id == TINYUSB_EVENT_ATTACHED ? plat::UsbDrive::Waiting : plat::UsbDrive::InUse;
    const plat::UsbDrive next = event->id == TINYUSB_EVENT_ATTACHED ? plat::UsbDrive::InUse : plat::UsbDrive::Waiting;
    if ((event->id == TINYUSB_EVENT_ATTACHED || event->id == TINYUSB_EVENT_DETACHED) &&
            s_state.compare_exchange_strong(expected, next)) {
        ESP_LOGI(TAG, "host %s", event->id == TINYUSB_EVENT_ATTACHED ? "attached" : "detached");
    }
}

void msc_event(tinyusb_msc_storage_handle_t, tinyusb_msc_event_t *event, void *)
{
    ESP_LOGI(TAG, "msc event %d", static_cast<int>(event->id)); // auto mount is off: not expected
}

// Runs in the TinyUSB task: requeue behind any pending work (a deferred SD write), then stop here holding no
// lock, so tinyusb_driver_uninstall() can delete the task safely (stock ParkUsbTask).
void park(void *)
{
    if (tud_task_event_ready()) {
        usbd_defer_func(park, nullptr, false);
        return;
    }
    xSemaphoreGive(s_parked);
    vTaskSuspend(nullptr);
}

bool start_drive()
{
    if (!esp_metalio_storage_is_mounted()) {
        s_note.store(plat::UsbNote::NoCard);
        return false;
    }
    plat::card_log_hold(true);
    esp_err_t err = esp_metalio_storage_claim(ESP_METALIO_STORAGE_OWNER_USB_MSC); // unmounts the FAT
    plat::card_log_hold(false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "card claim: %s", esp_err_to_name(err));
        s_note.store(plat::UsbNote::StartFailed);
        return false;
    }
    sdmmc_card_t *card = nullptr;
    err = esp_metalio_storage_raw_card_open(&card);
    if (err == ESP_OK) {
        tinyusb_msc_driver_config_t driver = {};
        driver.user_flags.auto_mount_off = 1;
        driver.callback = msc_event;
        err = tinyusb_msc_install_driver(&driver);
    }
    if (err == ESP_OK) {
        tinyusb_msc_storage_config_t storage = {};
        storage.medium.card = card;
        storage.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB; // never mounted for the app by the library
        storage.fat_fs.do_not_format = true;
        err = tinyusb_msc_new_storage_sdmmc(&storage, &s_storage);
        if (err != ESP_OK) {
            (void)tinyusb_msc_uninstall_driver();
        }
    }
    if (err == ESP_OK) {
        tinyusb_config_t config = TINYUSB_CONFIG_HIGH_SPEED(usb_event, nullptr);
        config.task = TINYUSB_TASK_CUSTOM(TINYUSB_DEFAULT_TASK_SIZE, TINYUSB_DEFAULT_TASK_PRIO, 0);
        config.descriptor.device = &DEVICE;
        config.descriptor.full_speed_config = FS_CONFIG;
        config.descriptor.high_speed_config = HS_CONFIG;
        config.descriptor.string = STRINGS;
        config.descriptor.string_count = sizeof(STRINGS) / sizeof(STRINGS[0]);
        err = tinyusb_driver_install(&config);
        if (err != ESP_OK) {
            (void)tinyusb_msc_delete_storage(s_storage);
            (void)tinyusb_msc_uninstall_driver();
            s_storage = nullptr;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start: %s", esp_err_to_name(err));
        (void)esp_metalio_storage_raw_card_close();
        (void)esp_metalio_storage_release(ESP_METALIO_STORAGE_OWNER_USB_MSC);
        s_note.store(card == nullptr ? plat::UsbNote::NoCard : plat::UsbNote::StartFailed);
        return false;
    }
    if (s_pm != nullptr) {
        (void)esp_pm_lock_acquire(s_pm);
    }
    // Installing starts the controller: disconnect again, move the lines, then attach once the card is ready.
    tud_disconnect();
    ESP_LOGI(TAG, "USB drive on: the port moves to USB OTG, the serial console is gone until it ends");
    vTaskDelay(pdMS_TO_TICKS(DISCONNECT_MS));
    route_to_otg();
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    s_state.store(plat::UsbDrive::Waiting);
    tud_connect();
    return true;
}

// False when TinyUSB did not go idle: the drive stays on, the host still owns the card.
bool stop_drive()
{
    const plat::UsbDrive before = s_state.exchange(plat::UsbDrive::Stopping);
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(50));
    xSemaphoreTake(s_parked, 0);
    usbd_defer_func(park, nullptr, false);
    if (xSemaphoreTake(s_parked, pdMS_TO_TICKS(PARK_MS)) != pdTRUE) {
        tud_connect();
        s_state.store(before);
        s_note.store(plat::UsbNote::StopFailed);
        ESP_LOGE(TAG, "TinyUSB did not go idle; the drive stays on");
        return false;
    }
    esp_err_t err = tinyusb_driver_uninstall();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver uninstall: %s", esp_err_to_name(err)); // the task is parked: carry on
    }
    err = tinyusb_msc_delete_storage(s_storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "delete storage: %s", esp_err_to_name(err));
    }
    s_storage = nullptr;
    (void)tinyusb_msc_uninstall_driver();
    (void)esp_metalio_storage_raw_card_close();
    // A fresh FAT mount: the host may have written anything.
    err = esp_metalio_storage_release(ESP_METALIO_STORAGE_OWNER_USB_MSC);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "card release: %s", esp_err_to_name(err));
    }
    // The card writes are done before the port returns: a terminal opening the port may reset the chip.
    route_to_usj();
    if (s_pm != nullptr) {
        (void)esp_pm_lock_release(s_pm);
    }
    ESP_LOGI(TAG, "USB drive off (%s), card %s", s_ejected.load() ? "host eject" : "asked",
             esp_metalio_storage_is_mounted() ? "mounted" : "not mounted");
    return true;
}

void session(void *)
{
    if (start_drive()) {
        for (;;) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            if (s_stop_wanted.load() && stop_drive()) {
                break;
            }
            s_stop_wanted.store(false); // a failed stop waits for the next request
        }
        if (s_ejected.load()) {
            s_note.store(plat::UsbNote::Ejected);
        }
    }
    s_task = nullptr;
    s_state.store(plat::UsbDrive::Off);
    vTaskDelete(nullptr);
}

} // namespace

// Called by TinyUSB after a SCSI command other than READ/WRITE(10) got its status: START STOP UNIT with LoEj
// set and Start clear is an eject (Linux eject / udisksctl power-off, Windows and macOS eject).
extern "C" void tud_msc_scsi_complete_cb(uint8_t, uint8_t const scsi_cmd[16])
{
    constexpr uint8_t START_STOP_UNIT = 0x1B;
    if (scsi_cmd[0] == START_STOP_UNIT && (scsi_cmd[4] & 0x02) && !(scsi_cmd[4] & 0x01)) {
        const plat::UsbDrive state = s_state.load();
        if (state == plat::UsbDrive::Waiting || state == plat::UsbDrive::InUse) {
            s_ejected.store(true);
            request_stop();
        }
    }
}

namespace plat {

void usb_drive_init()
{
    // As the stock board init: GPIO36 high (USB-Serial/JTAG) from the start; set before the output turns on.
    gpio_set_level(ANA_SW, 1);
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << ANA_SW;
    io.mode = GPIO_MODE_OUTPUT;
    (void)gpio_config(&io);
    gpio_set_level(ANA_SW, 1);
    (void)esp_register_shutdown_handler(shutdown_handler);
    s_parked = xSemaphoreCreateBinary();
#if CONFIG_PM_ENABLE
    (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "usb_drive", &s_pm); // full speed for the transfer
#endif
}

bool usb_drive_start()
{
    if (s_parked == nullptr || s_state.load() != UsbDrive::Off || s_task != nullptr) {
        return false;
    }
    s_note.store(UsbNote::None);
    s_stop_wanted.store(false);
    s_ejected.store(false);
    s_state.store(UsbDrive::Starting);
    if (xTaskCreate(session, "usb_drive", 6144, nullptr, 6, &s_task) != pdPASS) {
        s_task = nullptr;
        s_state.store(UsbDrive::Off);
        s_note.store(UsbNote::StartFailed);
        return false;
    }
    return true;
}

void usb_drive_stop(bool wait)
{
    if (s_state.load() == UsbDrive::Off) {
        return;
    }
    // A stop asked during the start is seen by the session once the drive is on.
    request_stop();
    for (uint32_t waited = 0; wait && waited < STOP_WAIT_MS && s_state.load() != UsbDrive::Off; waited += 20) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (s_note.load() == UsbNote::StopFailed) {
            break;
        }
    }
}

UsbDrive usb_drive_state() { return s_state.load(); }

UsbNote usb_drive_take_note() { return s_note.exchange(UsbNote::None); }

} // namespace plat

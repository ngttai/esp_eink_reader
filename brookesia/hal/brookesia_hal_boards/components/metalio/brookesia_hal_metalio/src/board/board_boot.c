/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Boot cleanup rewritten from the stock firmware EPD board init (Metalio-E-INK4-Plus v2.0.83,
 * epd_board_metalio_eink4_plus.c, boot_release_holds; MIT).
 */
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_private/periph_ctrl.h"
#include "hal/gpio_ll.h"
#include "hal/uhci_ll.h"
#include "brookesia/hal_metalio/board/board_boot.h"

static const char *TAG = "metalio_board_boot";

static esp_metalio_board_boot_config_t s_config;
static bool s_done;

static uint64_t mask64(uint32_t low, uint32_t high)
{
    return ((uint64_t)high << 32) | low;
}

static void clear_retained_interrupts(uint64_t pins)
{
    uint64_t retained = 0;
    for (int pin = 0; pin < GPIO_PIN_COUNT; ++pin) {
        if (!(pins & (1ULL << pin)) || !GPIO_IS_VALID_GPIO(pin)) {
            continue;
        }
        if (GPIO.pin[pin].int_ena != 0) {
            retained |= 1ULL << pin;
        }
        (void)gpio_intr_disable(pin);
        (void)gpio_wakeup_disable(pin);
        (void)gpio_set_intr_type(pin, GPIO_INTR_DISABLE);
        if (pin < 32) {
            gpio_ll_clear_intr_status(&GPIO, 1U << pin);
        } else {
            gpio_ll_clear_intr_status_high(&GPIO, 1U << (pin - 32));
        }
    }
    if (retained != 0) {
        ESP_LOGW(TAG, "Cleared retained GPIO interrupt mask 0x%llx", (unsigned long long)retained);
    }
}

/*
 * P05 (screen/camera power) driven low while the chip runs drops the USB link (HW 2026-11-27). The TCA9555 keeps
 * its registers across deep sleep and resets, so after a wake from deep sleep (panel parked, P05 = 0) USB stayed
 * down until something initialized io_expander (HW 2026-11-28). Before app_main: if P05 is an output at 0, latch
 * it to 1 (stock level). A TCA9555 just powered has P05 as input and is left alone. Private bus, deleted after.
 */
#define BOOT_I2C_SDA     (0)
#define BOOT_I2C_SCL     (1)
#define BOOT_TCA_ADDR    (0x20)
#define BOOT_TCA_OUT0    (0x02)
#define BOOT_TCA_DIR0    (0x06)
#define BOOT_P05         (1U << 5)

static void restore_screen_power(void)
{
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_dev_handle_t dev = NULL;
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = BOOT_I2C_SDA,
        .scl_io_num = BOOT_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        return;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOOT_TCA_ADDR,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) == ESP_OK) {
        uint8_t reg = BOOT_TCA_DIR0;
        uint8_t dir = 0xFF;
        uint8_t out = 0xFF;
        esp_err_t ret = i2c_master_transmit_receive(dev, &reg, 1, &dir, 1, 50);
        if (ret == ESP_OK) {
            reg = BOOT_TCA_OUT0;
            ret = i2c_master_transmit_receive(dev, &reg, 1, &out, 1, 50);
        }
        if ((ret == ESP_OK) && ((dir & BOOT_P05) == 0) && ((out & BOOT_P05) == 0)) {
            const uint8_t wr[2] = {BOOT_TCA_OUT0, (uint8_t)(out | BOOT_P05)};
            ret = i2c_master_transmit(dev, wr, sizeof(wr), 50);
            ESP_LOGW(TAG, "P05 was an output at 0 (parked panel kept by the TCA9555): set to 1 (%s)",
                     esp_err_to_name(ret));
        }
        (void)i2c_master_bus_rm_device(dev);
    }
    (void)i2c_del_master_bus(bus);
}

esp_err_t esp_metalio_board_boot_init(const esp_metalio_board_boot_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device_handle = &s_config;
    if (s_done) {
        return ESP_OK;
    }
    s_config = *config;
    const uint64_t holds = mask64(config->hold_release_gpio_mask_low, config->hold_release_gpio_mask_high);
    for (int pin = 0; pin < GPIO_PIN_COUNT; ++pin) {
        if ((holds & (1ULL << pin)) && GPIO_IS_VALID_GPIO(pin)) {
            (void)gpio_hold_dis(pin);
        }
    }
    clear_retained_interrupts(mask64(config->irq_clear_gpio_mask_low, config->irq_clear_gpio_mask_high));
    restore_screen_power();
    /* The previous run's handshake DMA may still be active after a software reset. */
    PERIPH_RCC_ATOMIC() {
        for (int i = 0; i < UHCI_LL_NUM; ++i) {
            uhci_ll_enable_bus_clock(i, true);
            uhci_ll_reset_register(i);
            uhci_ll_enable_bus_clock(i, false);
        }
    }
    s_done = true;
    ESP_LOGI(TAG, "Boot cleanup done: holds 0x%llx released", (unsigned long long)holds);
    return ESP_OK;
}

esp_err_t esp_metalio_board_gpio_isr_service_ensure(void)
{
    static bool s_isr_service;
    if (s_isr_service) {
        return ESP_OK;
    }
    esp_err_t ret = gpio_install_isr_service(0);
    if (ret == ESP_ERR_INVALID_STATE) {
        ret = ESP_OK; /* installed outside the Metalio drivers */
    }
    s_isr_service = (ret == ESP_OK);
    return ret;
}

esp_err_t esp_metalio_board_boot_deinit(void *device_handle)
{
    (void)device_handle;
    return ESP_OK;
}

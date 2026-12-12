/**
 * @file epd_board_metalio_eink4_plus.c
 * @brief Metalio ESP32-S31 4.7" parallel e-ink panel board support (E0470A14-AF 1216x684)
 * @note Pins come from board config.h / schematic V1.5; TPS control pins go through TCA9555
 */

#include "epd_board_metalio_eink4_plus.h"
#include "epdiy.h"

#include "lcd_driver.h"
#include "pca9555.h"
#include "metalio_i2c1.h"
#include "tps65185.h"
#include "metalio_eink4_plus_config.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_rom_sys.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#define TAG "epd_eink4p"

/* I2C: TPS/TCA on the same bus; TCA open-drain INT -> ESP */
#define CFG_SCL I2C_SCL_PIN
#define CFG_SDA I2C_SDA_PIN
#define CFG_INTR IO_EXPANDER_INT_GPIO
#define EPDIY_I2C_PORT I2C_NUM_1

/* TCA bits/ports: always derived from EPD_TPS_IO_* / EPD_IO_* in config.h */
#define CFG_IO_BIT(io)  (1u << ((unsigned)(io) & 7u))
#define CFG_IO_PORT(io) ((int)((unsigned)(io) >> 3))

#define CFG_PIN_VCOM_CTRL CFG_IO_BIT(EPD_TPS_IO_VCOM_CTRL)
#define CFG_PIN_PWRUP     CFG_IO_BIT(EPD_TPS_IO_PWRUP)
#define CFG_PIN_WAKEUP    CFG_IO_BIT(EPD_TPS_IO_WAKEUP)
#define CFG_PIN_PWRGOOD   CFG_IO_BIT(EPD_TPS_IO_PWR_GOOD)
#define CFG_PIN_INT       CFG_IO_BIT(EPD_TPS_IO_INT)
#define CFG_PIN_MOTOR     CFG_IO_BIT(EPD_IO_MOTOR)
#define CFG_PIN_PA_EN     CFG_IO_BIT(EPD_IO_PA_EN)
#define CFG_PIN_CAM_SCR   CFG_IO_BIT(EPD_IO_CAM_SCR_EN)
#define CFG_PIN_TP_RST    CFG_IO_BIT(EPD_IO_TP_RST)
#define CFG_PIN_BT_PA_PWR CFG_IO_BIT(EPD_IO_BT_PA_PWR)
#define CFG_PIN_PWR_PULSE CFG_IO_BIT(EPD_IO_PWR_PULSE)

#define CFG_PORT_CTRL CFG_IO_PORT(EPD_TPS_IO_VCOM_CTRL) // Port0: VCOM/PWRUP/WAKEUP/PWR_GOOD
#define CFG_PORT_INT  CFG_IO_PORT(EPD_TPS_IO_INT)       // Port1: TPS_INT / TP_RST / power-off pulse

/* brookesia_hal_epdiy: pins owned by this driver. Other TCA pins (motor, PA, shared reset, power-off pulse,
 * P14 rail, keys) belong to board features and are never written here. */
#define CFG_P0_TPS_OUT_MASK (CFG_PIN_VCOM_CTRL | CFG_PIN_PWRUP | CFG_PIN_WAKEUP)
#define CFG_P0_OWNED_OUT    (CFG_P0_TPS_OUT_MASK | CFG_PIN_CAM_SCR)
#define CFG_P0_OWNED_IN     (CFG_PIN_PWRGOOD)

/* Parallel data / control: board config.h */
#define D0 EPD_PIN_D0
#define D1 EPD_PIN_D1
#define D2 EPD_PIN_D2
#define D3 EPD_PIN_D3
#define D4 EPD_PIN_D4
#define D5 EPD_PIN_D5
#define D6 EPD_PIN_D6
#define D7 EPD_PIN_D7

#define CKH EPD_PIN_XCL
#define LEH EPD_PIN_XLE
#define EPD_OE EPD_PIN_XOE
#define STH EPD_PIN_XSTL
#define STV EPD_PIN_SPV
#define EPD_MODE EPD_PIN_MODE
#define EPD_BORDER EPD_PIN_BORDER
#define CKV EPD_PIN_CKV


static int vcom = EPD_VCOM_MV;
static i2c_port_t s_ioexp_port = EPDIY_I2C_PORT;
static lcd_bus_config_t lcd_config = {
    .clock = CKH,
    .ckv = CKV,
    .leh = LEH,
    .start_pulse = STH,
    .stv = STV,
    .data[0] = D0,
    .data[1] = D1,
    .data[2] = D2,
    .data[3] = D3,
    .data[4] = D4,
    .data[5] = D5,
    .data[6] = D6,
    .data[7] = D7,
    .data[8] = D7,
    .data[9] = D7,
    .data[10] = D7,
    .data[11] = D7,
    .data[12] = D7,
    .data[13] = D7,
    .data[14] = D7,
    .data[15] = D7,
};

static bool s_ioexp_ok = false;
static bool s_tps_ok = false;
static bool s_lcd_bus_held = false;       // On sleep, LCD torn down and bus pins driven low

// brookesia_hal_epdiy: the board TCA9555 driver keeps the latch shadow and serializes access; only the bits
// in `mask` (owned by this driver) are written.
static esp_err_t output_update(int port, uint8_t mask, uint8_t value) {
    if (!s_ioexp_ok) return ESP_ERR_INVALID_STATE;
    return pca9555_set_value_masked(s_ioexp_port, mask, value, port);
}

bool epd_board_metalio_eink4_plus_tps_ok(void) {
    return s_tps_ok;
}

bool epd_board_metalio_eink4_plus_ioexp_ok(void) {
    return s_ioexp_ok;
}

esp_err_t epd_board_metalio_eink4_plus_sleep_cut_rails(void) {
    esp_err_t err = output_update(CFG_PORT_CTRL, CFG_PIN_CAM_SCR, 0);
    if (err == ESP_OK) ESP_LOGI(TAG, "sleep cut P5");
    return err;
}

esp_err_t epd_board_metalio_eink4_plus_sleep_restore_rails(void) {
    esp_err_t err = output_update(CFG_PORT_CTRL, CFG_PIN_CAM_SCR, CFG_PIN_CAM_SCR);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(POWER_RAIL_SETTLE_MS));
        ESP_LOGI(TAG, "sleep restore P5");
    }
    return err;
}

esp_err_t epd_board_metalio_eink4_plus_pwrgood_mask(bool mask) {
    // Works before the board init too (only needs the io_expander handle): used to park a never-initialized panel.
    esp_err_t err;
    if (mask) {
        // Stock ioexp_mask_for_sleep(): PWR_GOOD driven low so its level change cannot raise INT during sleep.
        err = pca9555_set_value_masked(s_ioexp_port, CFG_PIN_PWRGOOD, 0, CFG_PORT_CTRL);
        if (err == ESP_OK) err = pca9555_set_config_masked(s_ioexp_port, CFG_PIN_PWRGOOD, 0, CFG_PORT_CTRL);
    } else {
        err = pca9555_set_config_masked(s_ioexp_port, CFG_PIN_PWRGOOD, CFG_PIN_PWRGOOD, CFG_PORT_CTRL);
        uint8_t p0 = 0;
        // Reading port 0 releases the INT raised by the direction change.
        if (err == ESP_OK) err = pca9555_read_input_ex(s_ioexp_port, CFG_PORT_CTRL, &p0);
    }
    return err;
}

bool epd_board_metalio_eink4_plus_ioexp_get_level(int io) {
    static uint8_t s_last[2] = {0xFF, 0xFF}; // Keep on read failure; default treated as high
    if (!s_ioexp_ok || io < 0 || io > 15) {
        return true;
    }
    const int port = CFG_IO_PORT(io);
    uint8_t v = s_last[port];
    if (pca9555_read_input_ex(s_ioexp_port, port, &v) == ESP_OK) {
        s_last[port] = v;
    }
    return (s_last[port] & CFG_IO_BIT(io)) != 0;
}

bool epd_board_metalio_eink4_plus_ioexp_read_port(int port, uint8_t* out) {
    if (!s_ioexp_ok || out == NULL || port < 0 || port > 1) {
        return false;
    }
    return pca9555_read_input_ex(s_ioexp_port, port, out) == ESP_OK;
}

esp_err_t epd_board_metalio_eink4_plus_tps_enter_sleep(void) {
    if (!s_ioexp_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    // tip's poweroff often already pulled the three pins low; during the SLEEP transition do not touch I2C, only add the wait
    uint8_t latch = 0xFF;
    const bool already = pca9555_get_output_latch(s_ioexp_port, CFG_PORT_CTRL, &latch) == ESP_OK &&
                         (latch & CFG_P0_TPS_OUT_MASK) == 0;
    if (!already) {
        // Datasheet 8.4: PWRUP/VCOM low -> WAKEUP low -> wait >=100ms
        esp_err_t err = output_update(CFG_PORT_CTRL, CFG_PIN_VCOM_CTRL | CFG_PIN_PWRUP, 0);
        if (err != ESP_OK) return err;
        vTaskDelay(pdMS_TO_TICKS(50));
        err = output_update(CFG_PORT_CTRL, CFG_PIN_WAKEUP, 0);
        if (err != ESP_OK) return err;
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_LOGI(TAG, "TPS SLEEP ready (already=%d)", already ? 1 : 0);
    return ESP_OK;
}

static const gpio_num_t k_epd_bus_pins[] = {
    D0, D1, D2, D3, D4, D5, D6, D7, CKH, LEH, EPD_OE, STH, STV, CKV, EPD_MODE, EPD_BORDER,
};

static void epd_ctrl_gpios_out_low(void) {
    gpio_reset_pin(EPD_OE);
    gpio_set_direction(EPD_OE, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_OE, 0);
    gpio_reset_pin(EPD_MODE);
    gpio_set_direction(EPD_MODE, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_MODE, 0);
    gpio_reset_pin(EPD_BORDER);
    gpio_set_direction(EPD_BORDER, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_BORDER, 0);
}

static void epd_lcd_reinit(void) {
    const EpdDisplay_t* display = epd_get_display();
    LcdEpdConfig_t config = {
        .pixel_clock = display->bus_speed * 1000 * 1000,
        .ckv_high_time = 60,
        .line_front_porch = 4,
        .le_high_time = 9,
        .bus_width = display->bus_width,
        .bus = lcd_config,
        .dummy_clocks_after_data = 10, // E0470A14-AF section 6.3.1.
        .white_border_pixels = DISPLAY_WHITE_BORDER_PIXELS,
    };
    epd_lcd_init(&config, display->width, display->height);
}

void epd_board_metalio_eink4_plus_bus_hold_low(void) {
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        gpio_hold_dis(k_epd_bus_pins[i]);
    }
    if (!s_lcd_bus_held) {
        epd_lcd_deinit();
        s_lcd_bus_held = true;
    }
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        const gpio_num_t pin = k_epd_bus_pins[i];
        gpio_reset_pin(pin);
        gpio_set_direction(pin, GPIO_MODE_OUTPUT);
        gpio_set_pull_mode(pin, GPIO_FLOATING);
        gpio_set_level(pin, 0);
    }
    ESP_LOGI(TAG, "EPD bus pins held low D0..D7/XCL/XLE/XOE/XSTL/SPV/CKV/MODE/BORDER");
}

void epd_board_metalio_eink4_plus_bus_latch_for_sleep(void) {
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        esp_err_t err = gpio_hold_en(k_epd_bus_pins[i]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "gpio_hold_en(%d): %s", (int)k_epd_bus_pins[i], esp_err_to_name(err));
        }
    }
    ESP_LOGI(TAG, "EPD bus pins latched for sleep");
}

void epd_board_metalio_eink4_plus_bus_restore(void) {
    if (!s_lcd_bus_held) {
        return;
    }
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        gpio_hold_dis(k_epd_bus_pins[i]);
    }
    epd_ctrl_gpios_out_low();
    epd_lcd_reinit();
    s_lcd_bus_held = false;
    ESP_LOGI(TAG, "EPD bus restored after sleep");
}

void epd_board_metalio_eink4_plus_boot_release_holds(void) {
    // Deep-sleep gpio_hold survives CPU reset; if not released, parallel pins stay locked low and TPS boost easily fails.
    // brookesia_hal_epdiy: retained GPIO interrupts, UHCI, SD/I2C/frontlight holds are cleaned by the board layer
    // (Board Manager device `board_boot`); this driver only releases its own bus pins.
    for (size_t i = 0; i < sizeof(k_epd_bus_pins) / sizeof(k_epd_bus_pins[0]); ++i) {
        gpio_hold_dis(k_epd_bus_pins[i]);
    }
    s_lcd_bus_held = false;
    ESP_LOGI(TAG, "boot: released EPD bus gpio holds");
}

static esp_err_t i2c_probe_addr(i2c_port_t port, uint8_t addr_7bit) {
    if (!metalio_i2c1_lock(50)) return ESP_ERR_TIMEOUT;
    const esp_err_t ret = metalio_i2c1_probe_locked(port, addr_7bit, 50);
    metalio_i2c1_unlock();
    return ret;
}

static void i2c_scan_log(i2c_port_t port) {
    // Probe only: blindly reading 0x08/0x0F at every ACK address hangs BQ27220 and triggers a clear bus error
    ESP_LOGI(TAG, "I2C scan SDA=%d SCL=%d (probe only):", (int)CFG_SDA, (int)CFG_SCL);
    for (uint8_t addr = 0x08; addr < 0x78; ++addr) {
        if (i2c_probe_addr(port, addr) != ESP_OK) {
            continue;
        }
        ESP_LOGI(TAG, "  found 0x%02X", addr);
    }
}

/** @return true if the expander answers and the EPD-owned pins are configured */
static bool probe_and_init_ioexp(i2c_port_t port) {
    // brookesia_hal_epdiy: the board layer probes and owns the TCA9555 (Board Manager `io_expander`).
    const uint8_t addr = pca9555_get_addr();
    if (addr == 0 || i2c_probe_addr(port, addr) != ESP_OK) {
        return false;
    }
    ESP_LOGI(TAG, "TCA/PCA9555 ACK at 0x%02X", addr);
    // Latch before direction: TPS controls low, P05 (screen power) high; then switch them to output.
    if (pca9555_set_value_masked(port, CFG_P0_OWNED_OUT, CFG_PIN_CAM_SCR, CFG_PORT_CTRL) != ESP_OK ||
        pca9555_set_config_masked(port, CFG_P0_OWNED_OUT | CFG_P0_OWNED_IN, CFG_P0_OWNED_IN, CFG_PORT_CTRL) !=
            ESP_OK) {
        ESP_LOGW(TAG, "TCA config failed at 0x%02X", addr);
        return false;
    }
    ESP_LOGI(TAG, "TPS<->TCA: VCOM=P%d PWRUP=P%d WAKE=P%d PG=P%d, P5 out high",
             EPD_TPS_IO_VCOM_CTRL, EPD_TPS_IO_PWRUP, EPD_TPS_IO_WAKEUP, EPD_TPS_IO_PWR_GOOD);
    return true;
}

static void epd_board_init(uint32_t epd_row_width) {
    (void)epd_row_width;
    epd_board_metalio_eink4_plus_boot_release_holds();

    // brookesia_hal_epdiy: the bus and the expander come from the board layer (Board Manager).
    esp_err_t err = metalio_i2c1_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C1/TCA not attached (Board Manager device io_expander): %s", esp_err_to_name(err));
        return;
    }

    s_ioexp_ok = probe_and_init_ioexp(s_ioexp_port);
    // P05 may have been off (deep sleep or board default): wait for the rail to settle before starting TPS
    if (s_ioexp_ok) {
        vTaskDelay(pdMS_TO_TICKS(POWER_RAIL_SETTLE_MS));
    }
    i2c_scan_log(s_ioexp_port); // Scan at startup; TPS is likely still in SLEEP, possibly only TCA present
    if (!s_ioexp_ok) {
        ESP_LOGE(TAG, "TCA9555 not found; continue (panel power unavailable)");
    }
    // brookesia_hal_epdiy: the TCA INT line (GPIO2) belongs to the board layer; this driver does not use it.

    epd_ctrl_gpios_out_low();
    epd_lcd_reinit();
    s_lcd_bus_held = false;
    ESP_LOGI(TAG, "init ok %dx%d bus=%d pclk=%dMHz I2C SDA=%d SCL=%d ioexp=%s addr=0x%02X",
             epd_get_display()->width, epd_get_display()->height, epd_get_display()->bus_width,
             epd_get_display()->bus_speed, CFG_SDA, CFG_SCL, s_ioexp_ok ? "ok" : "FAIL",
             pca9555_get_addr());
}

static void epd_board_deinit(void) {
    gpio_set_level(EPD_OE, 0);
    gpio_set_level(EPD_MODE, 0);
    gpio_set_direction(EPD_OE, GPIO_MODE_INPUT);
    gpio_set_direction(EPD_MODE, GPIO_MODE_INPUT);

    epd_lcd_deinit();

    if (s_ioexp_ok) {
        // Keep the TPS65185 controls as outputs driven low (an input would float); the stock firmware released
        // both whole ports to inputs.
        output_update(CFG_PORT_CTRL, CFG_P0_TPS_OUT_MASK, 0);
        s_ioexp_ok = false;

        int tries = 0;
        uint8_t p0 = 0;
        while (pca9555_read_input_ex(s_ioexp_port, CFG_PORT_CTRL, &p0) == ESP_OK && (p0 & CFG_PIN_PWRGOOD) != 0) {
            if (tries >= 50) {
                ESP_LOGE(TAG, "TPS65185 shutdown timeout");
                break;
            }
            tries++;
            vTaskDelay(1);
        }
    }
    // brookesia_hal_epdiy: the shared bus is owned by the board layer and stays up.
}

static esp_err_t set_ctrl_with_tps(epd_ctrl_state_t* state, const epd_ctrl_state_t* mask,
                                    uint8_t tps_mask, uint8_t tps_value) {
    if (mask->ep_output_enable) {
        gpio_set_level(EPD_OE, state->ep_output_enable ? 1 : 0);
    }
    if (mask->ep_mode) {
        gpio_set_level(EPD_MODE, state->ep_mode ? 1 : 0);
    }

    if (!s_ioexp_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    if (tps_mask || mask->ep_output_enable || mask->ep_mode || mask->ep_stv) {
        return output_update(CFG_PORT_CTRL, tps_mask, tps_value);
    }
    return ESP_OK;
}

static void epd_board_set_ctrl(epd_ctrl_state_t* state, const epd_ctrl_state_t* const mask) {
    set_ctrl_with_tps(state, mask, 0, 0);
}

/**
 * @brief Power-up: keep PWRUP low, WAKEUP high to enter STANDBY; read REVID -> write UPSEQ0 -> write UPSEQ1;
 *        after successful config, raise PWRUP (rising edge starts boost). Write ENABLE/VCOM after GPIO PG.
 */
static void epd_board_poweron_once(epd_ctrl_state_t* state) {
    s_tps_ok = false;
    if (!s_ioexp_ok) {
        ESP_LOGE(TAG, "poweron skipped: no IO expander");
        return;
    }
    epd_board_metalio_eink4_plus_bus_restore();
    // Restore the schematic's original VBORDER bias. GPIO37 HIGH in 2.0.67
    // did not resolve the reported flashing of addressable edge pixels.
    gpio_set_level(EPD_BORDER,0);
    epd_ctrl_state_t mask = {
        .ep_output_enable = true,
        .ep_mode = true,
        .ep_stv = true,
    };

    state->ep_output_enable = false;
    state->ep_stv = true;
    state->ep_mode = false;

    // 1) PWRUP low + WAKEUP high -> STANDBY, I2C available
    if (set_ctrl_with_tps(state, &mask, CFG_P0_TPS_OUT_MASK, CFG_PIN_WAKEUP) != ESP_OK) return;
    // TPS wakes from SLEEP after deep sleep: wait a bit longer before touching registers
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_err_t probe = ESP_FAIL;
    probe = tps_probe(s_ioexp_port);
    if (probe != ESP_OK) {
        ESP_LOGE(TAG, "TPS probe failed: %s", esp_err_to_name(probe));
        return;
    }

    // 2) Read the version first
    uint8_t revid = 0;
    esp_err_t revid_err = tps_read_register_ex(s_ioexp_port, TPS_REG_REVID, &revid);
    ESP_LOGI(TAG, "STANDBY REVID(%s)=0x%02X probe=%s", esp_err_to_name(revid_err), revid,
             esp_err_to_name(probe));

    // 3) Configure boost sequencing; on write failure, defer to a full power-up retry.
    esp_err_t up0 = tps_write_register(s_ioexp_port, TPS_REG_UPSEQ0, 0xE4);
    esp_err_t up1 = tps_write_register(s_ioexp_port, TPS_REG_UPSEQ1, 0x55);
    ESP_LOGI(TAG, "UPSEQ0 write %s read=0x%02X; UPSEQ1 write %s read=0x%02X", esp_err_to_name(up0),
             tps_read_register(s_ioexp_port, TPS_REG_UPSEQ0), esp_err_to_name(up1),
             tps_read_register(s_ioexp_port, TPS_REG_UPSEQ1));

    if (revid_err != ESP_OK || up0 != ESP_OK || up1 != ESP_OK) {
        ESP_LOGE(TAG, "TPS standby configuration failed");
        return;
    }

    // Before raising PWRUP: read INT2(0x08) / PG(0x0F)
    uint8_t int2_pre = 0;
    uint8_t pg_pre = 0;
    esp_err_t e_int2_pre = tps_read_register_ex(s_ioexp_port, TPS_REG_INT2, &int2_pre);
    esp_err_t e_pg_pre = tps_read_register_ex(s_ioexp_port, TPS_REG_PG, &pg_pre);
    ESP_LOGI(TAG, "before PWRUP: INT2(%s)=0x%02X PG(%s)=0x%02X", esp_err_to_name(e_int2_pre),
             int2_pre, esp_err_to_name(e_pg_pre), pg_pre);

    // 4) Raise PWRUP after successful config (rising edge)
    if (set_ctrl_with_tps(state, &mask, CFG_PIN_PWRUP | CFG_PIN_VCOM_CTRL,
                          CFG_PIN_PWRUP | CFG_PIN_VCOM_CTRL) != ESP_OK) return;
    ESP_LOGI(TAG, "PWRUP high (after UPSEQ)");
    vTaskDelay(pdMS_TO_TICKS(50)); // Wait briefly for boost to start, then sample again

    // After raising PWRUP: read INT2 / PG again
    uint8_t int2_post = 0;
    uint8_t pg_post = 0;
    esp_err_t e_int2_post = tps_read_register_ex(s_ioexp_port, TPS_REG_INT2, &int2_post);
    esp_err_t e_pg_post = tps_read_register_ex(s_ioexp_port, TPS_REG_PG, &pg_post);
    ESP_LOGI(TAG, "after PWRUP+50ms: INT2(%s)=0x%02X PG(%s)=0x%02X", esp_err_to_name(e_int2_post),
             int2_post, esp_err_to_name(e_pg_post), pg_post);

    bool success = false;
    if (set_ctrl_with_tps(state, &mask, CFG_PIN_PWRUP | CFG_PIN_VCOM_CTRL,
                          CFG_PIN_PWRUP | CFG_PIN_VCOM_CTRL) != ESP_OK) return;

    // demo: only wait for expander GPIO PWR_GOOD, do not write ENABLE before success
    for (int wait_ms = 0; wait_ms < 200; ++wait_ms) {
        uint8_t p0 = pca9555_read_input(s_ioexp_port, CFG_PORT_CTRL);
        if (p0 & CFG_PIN_PWRGOOD) {
            ESP_LOGI(TAG, "PWR_GOOD ok p0=0x%02X @%dms", p0, wait_ms);
            success = true;
            break;
        }
        if (wait_ms == 0 || (wait_ms % 50) == 49) {
            uint8_t en = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_ENABLE) : 0;
            uint8_t pg = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_PG) : 0;
            uint8_t int1 = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_INT1) : 0;
            uint8_t int2 = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_INT2) : 0;
            ESP_LOGI(TAG, "wait GPIO PG... p0=0x%02X ENABLE=0x%02X PG=0x%02X INT1=0x%02X INT2=0x%02X",
                     p0, en, pg, int1, int2);
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (!success) {
        uint8_t p0 = pca9555_read_input(s_ioexp_port, CFG_PORT_CTRL);
        uint8_t en = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_ENABLE) : 0;
        uint8_t pg = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_PG) : 0;
        uint8_t int1 = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_INT1) : 0;
        uint8_t int2 = (probe == ESP_OK) ? tps_read_register(s_ioexp_port, TPS_REG_INT2) : 0;
        ESP_LOGE(TAG,
                 "TPS PowerOn failed; p0=0x%02X REVID=0x%02X ENABLE=0x%02X INT1=0x%02X INT2=0x%02X "
                 "PG=0x%02X (check VDD4.2V / L6 L7)",
                 p0, revid, en, int1, int2, pg);
        s_tps_ok = false;
        return;
    }

    // demo: write registers after GPIO PG succeeds
    if (probe == ESP_OK) {
        esp_err_t err = tps_write_register(s_ioexp_port, TPS_REG_ENABLE, 0x3F);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "tps ENABLE write: %s", esp_err_to_name(err));
            s_tps_ok = false;
            return;
        }
        const unsigned value = vcom / 10;
        err = tps_write_register(s_ioexp_port, 4, (value & 0x100) >> 8);
        if (err == ESP_OK) err = tps_write_register(s_ioexp_port, 3, value & 0xff);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "TPS VCOM write: %s", esp_err_to_name(err));
            return;
        }
    }

    state->ep_sth = true;
    epd_ctrl_state_t sth_mask = {.ep_sth = true};
    epd_board_set_ctrl(state, &sth_mask);

    int tries = 0;
    while (probe == ESP_OK && !((tps_read_register(s_ioexp_port, TPS_REG_PG) & 0xFA) == 0xFA)) {
        if (tries >= 200) {
            ESP_LOGE(TAG, "TPS PG register timeout");
            s_tps_ok = false;
            return;
        }
        tries++;
        vTaskDelay(1);
    }

    state->ep_output_enable = true;
    epd_ctrl_state_t out_mask = {.ep_output_enable = true};
    if (set_ctrl_with_tps(state, &out_mask, 0, 0) != ESP_OK) return;
    s_tps_ok = true;
    ESP_LOGI(TAG, "TPS PowerOn ok vcom=%d mV", vcom);
}

static void epd_board_poweroff(epd_ctrl_state_t* state);

static void epd_board_poweron(epd_ctrl_state_t* state) {
    if (!s_ioexp_ok) {
        s_tps_ok = false;
        ESP_LOGE(TAG, "poweron skipped: no IO expander");
        return;
    }
    // Initial attempt plus at most three complete power-cycle retries.
    for (int attempt = 0; attempt <= 3; ++attempt) {
        epd_board_poweron_once(state);
        if (s_tps_ok) return;
        epd_board_poweroff(state);
        if (attempt < 3) {
            ESP_LOGW(TAG, "TPS power-on retry %d/3", attempt + 1);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    ESP_LOGE(TAG, "TPS power-on failed after 3 retries; restarting");
    esp_restart();
}

static void epd_board_measure_vcom(epd_ctrl_state_t* state) {
    (void)state;
    ESP_LOGW(TAG, "measure_vcom not implemented");
}

static void epd_board_poweroff(epd_ctrl_state_t* state) {
    s_tps_ok = false;
    epd_ctrl_state_t mask = {
        .ep_stv = true,
        .ep_output_enable = true,
        .ep_mode = true,
    };
    state->ep_stv = false;
    state->ep_output_enable = false;
    state->ep_mode = false;
    epd_board_set_ctrl(state, &mask);
    // E0470A14-AF 6.1: XOE LOW must precede VPOS/VNEG OFF by >=12us.
    esp_rom_delay_us(12);
    const esp_err_t off_err = set_ctrl_with_tps(state, &mask, CFG_PIN_VCOM_CTRL | CFG_PIN_PWRUP, 0);
    vTaskDelay(1);
    // brookesia_hal_epdiy: even if the first write failed, still try to leave all TPS controls low.
    const uint8_t pins = (off_err == ESP_OK) ? CFG_PIN_WAKEUP : CFG_P0_TPS_OUT_MASK;
    if (!s_ioexp_ok) {
        // No expander: nothing to retry (avoid blocking the commit); logged once.
        static bool s_logged = false;
        if (!s_logged) {
            ESP_LOGE(TAG, "TPS power-off skipped: no IO expander");
            s_logged = true;
        }
    } else if (set_ctrl_with_tps(state, &mask, pins, 0) != ESP_OK) {
        // Retry while holding the bus lock with a longer wait (the lock is recursive, so the write inside takes
        // it immediately); a busy bus is the usual cause.
        esp_err_t retry = ESP_ERR_TIMEOUT;
        for (int attempt = 0; attempt < 3 && retry != ESP_OK; ++attempt) {
            if (metalio_i2c1_lock(1000)) {
                retry = output_update(CFG_PORT_CTRL, CFG_P0_TPS_OUT_MASK, 0);
                metalio_i2c1_unlock();
            }
            if (retry != ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (retry != ESP_OK) {
            ESP_LOGE(TAG, "TPS power-off write failed after retries: %s; controls may stay high",
                     esp_err_to_name(retry));
        }
    }
}

static float epd_board_ambient_temperature(void) {
    return 25.0f;
}

static void set_vcom(int value) {
    vcom = value;
}

const EpdBoardDefinition epd_board_metalio_eink4_plus = {
    .init = epd_board_init,
    .deinit = epd_board_deinit,
    .set_ctrl = epd_board_set_ctrl,
    .poweron = epd_board_poweron,
    .poweroff = epd_board_poweroff,
    .measure_vcom = epd_board_measure_vcom,
    .get_temperature = epd_board_ambient_temperature,
    .set_vcom = set_vcom,
    .gpio_set_direction = NULL,
    .gpio_read = NULL,
    .gpio_write = NULL,
};

/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * ESP32-S31 light-sleep workaround: re-apply the I2C_BIAS DREG_1P1 / DREG_1P1_PVT = 12/12 bias before the MPLL is
 * calibrated again on light-sleep wake-up.
 *
 * Source: stock firmware Metalio-E-INK4-Plus v2.0.83 (MIT),
 * main/boards/common/power_policy/s31_sleep/s31_sleep.cc lines 36-80 (__wrap_pmu_sleep_start,
 * __wrap_rtc_clk_mpll_configure). The stock comment notes the PMU wake overwrites the boot bias (observed 7/7).
 * IDF 6.2 sets 12/12 only in the bootloader (bootloader_esp32s31.c:68-69), and pmu_sleep_finish()
 * (esp_sleep/port/esp32s31/pmu_sleep.c) calls rtc_clk_mpll_configure() on light-sleep exit. IDF 6.2 already has the
 * MPLL analog init of upstream commit 9726078b (clk_ll_mpll_set_config), so only the bias part is ported; the stock
 * diagnostics trace is not.
 *
 * Needs the linker options `-Wl,--wrap=pmu_sleep_start -Wl,--wrap=rtc_clk_mpll_configure` and the definition
 * ESP_METALIO_POWER_S31_SLEEP_WRAP=1, both set by the core CMakeLists.txt from CONFIG_ESP_METALIO_POWER_S31_SLEEP_FIX
 * (task/bm-core 74d54968); without them only the no-op metalio_power_s31_sleep_done() is built.
 */
#include "sdkconfig.h"
#include "power_private.h"

#if defined(ESP_METALIO_POWER_S31_SLEEP_WRAP) && ESP_METALIO_POWER_S31_SLEEP_WRAP && CONFIG_IDF_TARGET_ESP32S31

#if !CONFIG_ESP_REGI2C_CTRL_FUNC_IN_IRAM
#error "S31 sleep workaround needs CONFIG_ESP_REGI2C_CTRL_FUNC_IN_IRAM=y (regi2c runs with the cache off)"
#endif

#include <stdbool.h>
#include <stdint.h>
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "hal/regi2c_ctrl_ll.h"
#include "hal/regi2c_impl.h"
#include "soc/regi2c_bias.h"

#define BIAS_DREG_1P1_VALUE (12)

static DRAM_ATTR bool s_light_sleep_active;

uint32_t __real_pmu_sleep_start(uint32_t wakeup_opt, uint32_t reject_opt, uint32_t lslp_mem_inf_fpu, bool dslp);
uint32_t __wrap_pmu_sleep_start(uint32_t wakeup_opt, uint32_t reject_opt, uint32_t lslp_mem_inf_fpu, bool dslp);
void __real_rtc_clk_mpll_configure(uint32_t xtal_freq, uint32_t mpll_freq, bool thread_safe);
void __wrap_rtc_clk_mpll_configure(uint32_t xtal_freq, uint32_t mpll_freq, bool thread_safe);

IRAM_ATTR uint32_t __wrap_pmu_sleep_start(uint32_t wakeup_opt, uint32_t reject_opt, uint32_t lslp_mem_inf_fpu,
                                          bool dslp)
{
    s_light_sleep_active = !dslp;
    const uint32_t result = __real_pmu_sleep_start(wakeup_opt, reject_opt, lslp_mem_inf_fpu, dslp);
    s_light_sleep_active = false;
    return result;
}

IRAM_ATTR void __wrap_rtc_clk_mpll_configure(uint32_t xtal_freq, uint32_t mpll_freq, bool thread_safe)
{
    if (!s_light_sleep_active) {
        __real_rtc_clk_mpll_configure(xtal_freq, mpll_freq, thread_safe);
        return;
    }
    /* Interrupts are masked and the other CPU is stalled: low-level register path, no lock. */
    const bool gate_was_enabled = regi2c_ctrl_ll_master_is_clock_enabled();
    _regi2c_ctrl_ll_master_enable_clock(true);
    _regi2c_impl_write_mask(I2C_BIAS, 0, I2C_BIAS_DREG_1P1, I2C_BIAS_DREG_1P1_MSB, I2C_BIAS_DREG_1P1_LSB,
                            BIAS_DREG_1P1_VALUE);
    _regi2c_impl_write_mask(I2C_BIAS, 0, I2C_BIAS_DREG_1P1_PVT, I2C_BIAS_DREG_1P1_PVT_MSB,
                            I2C_BIAS_DREG_1P1_PVT_LSB, BIAS_DREG_1P1_VALUE);
    esp_rom_delay_us(10);
    /* thread_safe = true: keep the regi2c clock on here and restore its gate below (as the stock firmware). */
    __real_rtc_clk_mpll_configure(xtal_freq, mpll_freq, true);
    _regi2c_ctrl_ll_master_enable_clock(gate_was_enabled);
}

void metalio_power_s31_sleep_done(void)
{
    s_light_sleep_active = false;
}

#else

void metalio_power_s31_sleep_done(void)
{
}

#endif

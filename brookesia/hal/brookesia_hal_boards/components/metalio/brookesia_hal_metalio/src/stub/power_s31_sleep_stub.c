/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pass-through wrappers for CONFIG_ESP_METALIO_POWER_S31_SLEEP_FIX, built only while the power feature's
 * src/board/power_s31_sleep.c does not exist (see CMakeLists.txt). Weak as a second safety net.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_attr.h"

uint32_t __real_pmu_sleep_start(uint32_t wakeup_opt, uint32_t reject_opt, uint32_t lslp_mem_inf_fpu, bool dslp);
void __real_rtc_clk_mpll_configure(uint32_t xtal_freq, uint32_t mpll_freq, bool thread_safe);

/* Called with the flash cache off during sleep: keep them in IRAM. */
__attribute__((weak)) uint32_t IRAM_ATTR __wrap_pmu_sleep_start(uint32_t wakeup_opt, uint32_t reject_opt,
                                                                 uint32_t lslp_mem_inf_fpu, bool dslp)
{
    return __real_pmu_sleep_start(wakeup_opt, reject_opt, lslp_mem_inf_fpu, dslp);
}

__attribute__((weak)) void IRAM_ATTR __wrap_rtc_clk_mpll_configure(uint32_t xtal_freq, uint32_t mpll_freq,
                                                                   bool thread_safe)
{
    __real_rtc_clk_mpll_configure(xtal_freq, mpll_freq, thread_safe);
}

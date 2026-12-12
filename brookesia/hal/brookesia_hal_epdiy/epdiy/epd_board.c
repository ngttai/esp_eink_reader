#include "epd_board.h"

#include <esp_log.h>
#include <stddef.h>

#include "epdiy.h"
#include "esp_cpu.h"

/**
 * The board's display control pin state. 
 * Global control register state.
 * Holds the current logical state of the EPD control pins,
 * such as ep_output_enable, ep_mode, ep_sth, ep_stv, ep_latch_enable.
 * Eventually written to the hardware pins via epd_board->set_ctrl().
 */
static epd_ctrl_state_t ctrl_state;

/**
 * The EPDIY board in use.
 */
const EpdBoardDefinition* epd_board = NULL;

/**
 * Busy wait (delay).
 * Uses the CPU cycle counter for the delay, independent of the RTOS.
 * IRAM_ATTR places it in instruction RAM for faster execution.
 */
void IRAM_ATTR epd_busy_delay(uint32_t cycles) {
    const uint32_t start = esp_cpu_get_cycle_count();
    while ((uint32_t)(esp_cpu_get_cycle_count() - start) < cycles) {
    }
}

/**
 * Set the EPD board in use (can be set only once).
 * Usually called by the user during power-on init:
 *
 *    epd_set_board(&epd_board_v7);
 */
void epd_set_board(const EpdBoardDefinition* board_definition) {
    if (epd_board == NULL) {
        epd_board = board_definition;
    } else {
        ESP_LOGW("epdiy", "EPD board can only be set once!");
    }
}

/**
 * Get the current EPD board definition.
 */
const EpdBoardDefinition* epd_current_board() {
    return epd_board;
}

/**
 * Set the EPD "mode" bit and "output enable" bit.
 * state = true sets both signals to 1.
 *
 * Finally calls epd_board->set_ctrl() to sync the change to hardware.
 */
void epd_set_mode(bool state) {
    ctrl_state.ep_output_enable = state;
    ctrl_state.ep_mode = state;

    // Mask: which fields of this write take effect
    epd_ctrl_state_t mask = {
        .ep_output_enable = true,
        .ep_mode = true,
    };
    
    // Write the change to the actual hardware
    epd_board->set_ctrl(&ctrl_state, &mask);
}

/**
 * Return a pointer to the current control register state,
 * for other modules to read or modify.
 */
epd_ctrl_state_t* epd_ctrl_state() {
    return &ctrl_state;
}

/**
 * Initialize the EPD control register; called during EPD init.
 * Sets all control signals to their defaults.
 */
void epd_control_reg_init() {
    ctrl_state.ep_latch_enable = false;
    ctrl_state.ep_output_enable = false;
    ctrl_state.ep_sth = true;
    ctrl_state.ep_mode = false;
    ctrl_state.ep_stv = true;

    // mask selects which bits are written
    epd_ctrl_state_t mask = {
        .ep_latch_enable = true,
        .ep_output_enable = true,
        .ep_sth = true,
        .ep_mode = true,
        .ep_stv = true,
    };

    // Apply to hardware
    epd_board->set_ctrl(&ctrl_state, &mask);
}

/**
 * Called on deinit (power-off).
 * Disables outputs and enables low power.
 */
void epd_control_reg_deinit() {
    ctrl_state.ep_output_enable = false;
    ctrl_state.ep_mode = false;
    ctrl_state.ep_stv = false;
    epd_ctrl_state_t mask = {
        .ep_output_enable = true,
        .ep_mode = true,
        .ep_stv = true,
    };
    epd_board->set_ctrl(&ctrl_state, &mask);
}

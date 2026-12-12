#pragma once
#include "epd_internals.h"
#ifdef __cplusplus
extern "C" {
#endif

extern const EpdWaveform MY_WAVEFORM; // Full refresh waveform for the sharp mode

/** @brief Prepare refresh waveforms before high-level driver init */
void my_waveform_init(void);

/** @brief Get the grayscale waveform for balanced and fast modes, NULL if unavailable */
const EpdWaveform* my_waveform_fast(void);

/** @brief Get the 8-level gray GL waveform used for reading anti-aliasing */
const EpdWaveform* my_waveform_gray8(void);

/** @brief Get the short DU partial refresh waveform */
const EpdWaveform* my_waveform_short_du(void);

/** @brief Get the 14-phase DU waveform used for normal partial refresh in fast mode */
const EpdWaveform* my_waveform_fast_du(void);

/** @brief Get the band wipe-to-white and redraw waveform for black/white page turns */
const EpdWaveform* my_waveform_wipe_reveal(void);

/** @brief Get the short band wipe-to-white and redraw waveform for black/white page turns */
const EpdWaveform* my_waveform_wipe_reveal_short(void);

/**
 * @brief Get the DU wipe-to-white and GL grayscale redraw waveform for the given refresh mode
 * @note Spatial band delay is added by the renderer and does not use a grayscale index
 */
const EpdWaveform* my_waveform_wipe_gl(int profile);

#ifdef __cplusplus
}
#endif

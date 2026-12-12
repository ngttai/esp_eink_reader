/**
 * @brief Derive a shorter table from the full grayscale table
 *
 * Skeleton: [hold][erase][saturate][gray tail][hold]
 * Keep the tail, trim the erase upper limit and the saturation start, then right-align.
 */

#pragma once

#include <stdint.h>

#include "epd_internals.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int erase_max; // Max phases kept in the erase segment (source table max 19)
    int sat_cut; // Phases cut from the start of the black saturation segment (to≠15)
    int white_sat_cut; // Phases cut from the start of the white saturation segment (to=15)
    int hold; // Trailing hold phase count (at least 1)
} my_waveform_trim_t;

/**
 * @brief Write a table derived from src per the parameters into dst_data (capacity ≥ src->phases)
 * @return New phase count; 0 if parameters are invalid
 * @note Source table and destination buffer must not overlap
 */
int my_waveform_trim(const EpdWaveformPhases* src, const my_waveform_trim_t* trim,
                     uint8_t (*dst_data)[16][4]);

#ifdef __cplusplus
}
#endif

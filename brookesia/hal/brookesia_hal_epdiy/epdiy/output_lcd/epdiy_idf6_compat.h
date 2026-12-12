/**
 * @brief Minimal RMT legacy compatibility for EPDiy on ESP-IDF 6.x
 * @note Restores removed types such as rmt_item32_t / rmt_mem_t so the existing LL path can be reused.
 */
#pragma once

#include <stdint.h>
#include <soc/soc_caps.h>

#if !__has_include(<driver/rmt_types_legacy.h>)
/** RMT symbol item (legacy layout, matches the hardware memory word) */
typedef union {
    struct {
        uint32_t duration0 : 15; // First segment duration
        uint32_t level0 : 1;     // First segment level
        uint32_t duration1 : 15; // Second segment duration
        uint32_t level1 : 1;     // Second segment level
    };
    uint32_t val; // Whole-word access
} rmt_item32_t;

#ifndef RMT_CHANNEL_1
#define RMT_CHANNEL_1 1
#endif

#ifndef RMT_IDLE_LEVEL_LOW
#define RMT_IDLE_LEVEL_LOW 0
#endif

#ifndef SOC_RMT_CHANNELS_PER_GROUP
#define SOC_RMT_CHANNELS_PER_GROUP 8
#endif

/** RMT channel memory image (maps to the peripheral RMTMEM linker symbol) */
typedef struct {
    struct {
        volatile rmt_item32_t data32[SOC_RMT_MEM_WORDS_PER_CHANNEL];
    } chan[SOC_RMT_CHANNELS_PER_GROUP];
} rmt_mem_t;
#endif

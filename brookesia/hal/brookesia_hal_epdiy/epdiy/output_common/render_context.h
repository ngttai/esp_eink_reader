#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdatomic.h>
#include <stdint.h>

#include "../epdiy.h"
#include "line_queue.h"
#include "lut.h"
#include "sdkconfig.h"

#define NUM_RENDER_THREADS 2

typedef struct {
    EpdRect area;
    EpdRect crop_to;
    const bool* drawn_lines;
    const uint8_t* data_ptr;

    /// The display width for quick access.
    int display_width;
    /// The display height for quick access.
    int display_height;

    /// index of the next line of data to process
    atomic_int lines_prepared;
    volatile int lines_consumed;
    int lines_total;

    int current_frame; // Waveform phase currently being fed.
    int scan_frame; // Phase currently being scanned; feeding may move ahead to the next phase.
    /// number of frames in the current update cycle
    int cycle_frames;
    // First streaming fault; written without logging/allocation in the ISR.
    int fault_reason,fault_phase,fault_line,fault_thread,fault_ready;
    int fault_write[NUM_RENDER_THREADS],fault_read[NUM_RENDER_THREADS];

    TaskHandle_t feed_tasks[NUM_RENDER_THREADS];
    SemaphoreHandle_t feed_done_smphr[NUM_RENDER_THREADS];
    SemaphoreHandle_t feed_space[NUM_RENDER_THREADS]; // Block feeding when the queue is full, to avoid hogging the core running the update task.
    atomic_bool feed_waiting[NUM_RENDER_THREADS]; // Full-queue wait has been published, for selective wakeup from the ISR.
    SemaphoreHandle_t prefill_done; // Two prefill-done signals per phase.
    SemaphoreHandle_t frame_done;
    // Set by the update owner; feeders must acknowledge through feed_done
    // before any per-update buffer can be released or reused.
    atomic_bool feed_cancelled;

    /// index of the waveform mode when using vendor waveforms.
    /// This is not necessarily the mode number if the waveform header
    // only contains a selection of modes!
    int waveform_index;
    /// waveform range when using vendor waveforms
    int waveform_range;
    /// Draw time for the current frame in 1/10ths of us.
    int frame_time;

    const int* phase_times;

    const EpdWaveform* waveform;
    enum EpdDrawMode mode;
    enum EpdDrawError error;

    // Lookup table size.
    size_t conversion_lut_size;
    // Lookup table space.
    uint8_t* conversion_lut;
    uint8_t* spatial_luts;
    uint8_t* spatial_bands;
    bool spatial_by_y;

    /// LUT lookup function. Must not be NULL.
    lut_func_t lut_lookup_func;
    /// LUT building function. Must not be NULL
    lut_build_func_t lut_build_func;

    /// One short ring line queue per thread (streaming prefill)
    LineQueue_t line_queues[NUM_RENDER_THREADS];
    uint8_t* line_threads;
    uint8_t* line_ready; // Phase sequence number of submitted lines plus one; subsequent phases likewise prove the previous phase was submitted.

    // Output line mask
    uint8_t* line_mask;
    bool line_mask_active; // Apply the output mask only when a column update limit exists.

    /// track line skipping when working in old i2s mode
    int skipping;

    /// line buffer when using epd_push_pixels
    uint8_t* static_line_buffer;
} RenderContext_t;

/**
 * @brief Compute line stride, data start, vertical range and pixel packing parameters from the render context
 */
void get_buffer_params(
    RenderContext_t* ctx,
    int* bytes_per_line,
    const uint8_t** start_ptr,
    int* min_y,
    int* max_y,
    int* pixels_per_byte
);

/**
 * @brief Prepare the lookup table and feed state for the next phase
 * @note The LCD scan count is maintained separately by the scan task, allowing scanning to overlap with feeding the next phase.
 */
void prepare_context_for_next_frame(RenderContext_t* ctx);

/**
 * @brief Expand column update flags into a 2-bits-per-pixel output mask
 * @note When column update flags are empty, an all-FF mask is generated and output is not limited.
 */
void __attribute__((noinline)) epd_populate_line_mask(
    uint8_t* line_mask, const uint8_t* dirty_columns, int mask_len
);

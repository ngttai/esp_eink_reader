# brookesia_hal_epdiy: e-paper PanelIface on epdiy.
# epdiy/ and board/ are LGPL-3.0-or-later (see LICENSE, SOURCE.md); src/ and include/ are Apache-2.0.
set(EPDIY_DIR ${CMAKE_CURRENT_LIST_DIR}/epdiy)
set(BOARD_DIR ${CMAKE_CURRENT_LIST_DIR}/board/metalio_eink4_plus)

set(EPDIY_SRCS
    "${EPDIY_DIR}/board_specific.c"
    "${EPDIY_DIR}/builtin_waveforms.c"
    "${EPDIY_DIR}/displays.c"
    "${EPDIY_DIR}/epd_board.c"
    "${EPDIY_DIR}/epd_board_common.c"
    "${EPDIY_DIR}/epdiy.c"
    "${EPDIY_DIR}/epdiy_riscv_ve_stub.c"
    "${EPDIY_DIR}/highlevel.c"
    "${EPDIY_DIR}/render.c"
    "${EPDIY_DIR}/output_common/line_queue.c"
    "${EPDIY_DIR}/output_common/lut.c"
    "${EPDIY_DIR}/output_common/render_context.c"
    "${EPDIY_DIR}/output_common/render_method.c"
    "${EPDIY_DIR}/output_lcd/lcd_driver.c"
    "${EPDIY_DIR}/output_lcd/render_lcd.c"
    "${EPDIY_DIR}/waveforms/my_waveform.c"
    "${EPDIY_DIR}/waveforms/my_waveform_trim.c"
)
set(BOARD_SRCS
    "${BOARD_DIR}/epd_board_metalio_eink4_plus.c"
    "${BOARD_DIR}/metalio_i2c1.c"
    "${BOARD_DIR}/pca9555.c"
    "${BOARD_DIR}/tps65185.c"
)

idf_component_register(
    SRCS
        ${EPDIY_SRCS}
        ${BOARD_SRCS}
        "src/device.cpp"
        "src/panel_impl.cpp"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src"
        "${EPDIY_DIR}"
        "${EPDIY_DIR}/output_common"
        "${EPDIY_DIR}/output_lcd"
        "${EPDIY_DIR}/waveforms"
        "${BOARD_DIR}"
    REQUIRES
        brookesia_hal_interface
    PRIV_REQUIRES
        brookesia_hal_adaptor
        brookesia_hal_metalio
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_rmt
        esp_driver_dma
        esp_lcd
        esp_hw_support
        esp_mm
        esp_timer
        esp_psram
        esp_adc
)

# Vendor epdiy code: keep its own warning profile, do not fail the build on it.
set_source_files_properties(${EPDIY_SRCS} ${BOARD_SRCS} PROPERTIES COMPILE_OPTIONS
    "-Wno-error=format-truncation;-Wno-format;-Wno-error=unused-function;-Wno-error=maybe-uninitialized;-Wno-unused-variable;-Wno-unused-but-set-variable"
)

if(CONFIG_BROOKESIA_HAL_EPDIY_ENABLE_DISPLAY_DEVICE)
    set(BROOKESIA_HAL_EPDIY_DISPLAY_DEVICE_PLUGIN_SYMBOL brookesia_hal_epdiy_display_device_plugin_symbol)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        BROOKESIA_HAL_EPDIY_DISPLAY_DEVICE_PLUGIN_SYMBOL=${BROOKESIA_HAL_EPDIY_DISPLAY_DEVICE_PLUGIN_SYMBOL}
    )
    target_link_libraries(${COMPONENT_LIB} PRIVATE "-u ${BROOKESIA_HAL_EPDIY_DISPLAY_DEVICE_PLUGIN_SYMBOL}")
endif()

# Each board feature adds its own files under src/board/ and include/brookesia/hal_metalio/board/;
# SRC_DIRS picks up every .c/.cpp in src/board/ without editing this file.
idf_component_register(
    SRC_DIRS
        "src/board"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "src/board"
    REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_ledc
        esp_board_manager
        esp_hw_support
        esp_sleep
        sdmmc
        fatfs
        esp_driver_sdmmc
    PRIV_REQUIRES
        esp_hal_gpio
        esp_hal_i2c
        esp_hal_regi2c
        esp_hal_uart
        esp_hal_usb
        esp_driver_usb_serial_jtag
        esp_timer
)

# ESP32-S31 light-sleep fix (power feature): link-time wraps. The power feature provides the wrappers in
# src/board/power_s31_sleep.c; until that file exists a pass-through stub is built (never both).
if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_ESP_METALIO_POWER_S31_SLEEP_FIX)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_METALIO_POWER_S31_SLEEP_WRAP=1)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=pmu_sleep_start" "-Wl,--wrap=rtc_clk_mpll_configure")
    if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/src/board/power_s31_sleep.c")
        target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src/stub/power_s31_sleep_stub.c")
    endif()
endif()

# The plat:: interface (include/) and its implementation for the board: device/ (HAL, board manager, radio users)
# and net/ (Wi-Fi, file server, captive DNS). The PC simulator implements the same interface in sim/.
idf_component_register(
    SRC_DIRS "device" "net"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "device" "net"
    EMBED_FILES "fonts/BeVietnamPro-Regular.ttf" "fonts/BeVietnamPro-SemiBold.ttf"
                "fonts/NotoSerif-Regular.ttf" "fonts/NotoSerif-Italic.ttf"
    EMBED_TXTFILES "net/index.html"
    PRIV_REQUIRES reader_core esp_xiaozhi
                  brookesia_hal_interface brookesia_hal_adaptor brookesia_hal_epdiy brookesia_hal_metalio
                  esp_wifi esp_netif esp_event nvs_flash esp_http_server esp_http_client esp-tls mbedtls
                  app_update bootloader_support esp_app_format spi_flash esp_timer esp_pm esp_psram
                  esp_hw_support esp_system hal soc esp_driver_gpio esp_driver_usb_serial_jtag
                  fatfs vfs lwip)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
# Build time and git commit for the About page, refreshed at every build.
set(STAMP ${CMAKE_CURRENT_BINARY_DIR}/build_stamp.c)
add_custom_target(build_stamp ALL
    COMMAND ${CMAKE_COMMAND} -DOUT=${STAMP} -DDIR=${CMAKE_CURRENT_LIST_DIR} -P ${CMAKE_CURRENT_LIST_DIR}/build_stamp.cmake
    BYPRODUCTS ${STAMP})
target_sources(${COMPONENT_LIB} PRIVATE ${STAMP})
add_dependencies(${COMPONENT_LIB} build_stamp)

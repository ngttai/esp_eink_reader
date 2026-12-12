# UI core on LVGL: screen stack, refresh, keys, gestures, standby, settings, fonts, strings, shared widgets, pictures.
idf_component_register(
    SRCS "app.cpp" "strings.cpp" "widgets.cpp" "image.cpp" "icons.c" "tab_icons.c"
         "assets/font_awesome_30_1.c" "assets/font_clock_160_2.c"
    INCLUDE_DIRS "include" "assets"
    REQUIRES platform)
target_compile_definitions(${COMPONENT_LIB} PUBLIC LV_LVGL_H_INCLUDE_SIMPLE=1)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

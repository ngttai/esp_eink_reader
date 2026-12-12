# Data and logic without drawing: books and reading data, weather, text input. No LVGL, no board code.
idf_component_register(
    SRC_DIRS "books" "weather" "input"
    INCLUDE_DIRS "books" "weather" "input/include"
    REQUIRES reader_core)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

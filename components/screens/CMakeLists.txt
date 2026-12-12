# One folder per screen. Screens use ui, services and platform; they never call drivers.
idf_component_register(
    SRC_DIRS "apps" "common" "home" "library" "reader" "settings" "system" "transfer"
    INCLUDE_DIRS "include"
    REQUIRES ui
    PRIV_REQUIRES services reader_core)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

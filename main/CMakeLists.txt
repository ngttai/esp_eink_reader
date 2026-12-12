# The main component sees every component; it holds app_main, the UI loop and the serial console.
idf_component_register(SRCS "main.cpp")
# The console's Wi-Fi test command uses a platform-private header.
idf_component_get_property(platform_dir platform COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE ${platform_dir}/net)
# C structs are filled by name; IDF config structs leave new members zero.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

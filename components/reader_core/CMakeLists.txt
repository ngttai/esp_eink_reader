# Book parsing and pagination in plain C++ (EPUB, TXT, zip, XML). No LVGL, no board code.
idf_component_register(
    SRCS "src/util.cpp" "src/inflate.cpp" "src/zip.cpp" "src/xml.cpp" "src/encoding.cpp"
         "src/book.cpp" "src/txt_book.cpp" "src/epub_book.cpp" "src/paginate.cpp"
         "src/json.cpp" "src/notes.cpp" "src/stardict.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_rom)
# On the chip: the inflate in ROM (esp_rom/include/miniz.h).
target_compile_definitions(${COMPONENT_LIB} PRIVATE READER_INFLATE_TINFL=1)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

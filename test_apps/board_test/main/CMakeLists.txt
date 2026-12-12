# Feature test files live in tests/; a new tests/<feature>.c is picked up without editing this file.
# No REQUIRES: the main component sees every component, including the board's generated dependencies.
idf_component_register(
    SRC_DIRS "." "tests"
    INCLUDE_DIRS "."
)

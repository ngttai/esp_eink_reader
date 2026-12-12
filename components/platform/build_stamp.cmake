# Writes the build time and the git commit into a C file at every build (esp_app_desc keeps the time of its last
# full rebuild). The commit is "75ed1e9", or "75ed1e9-dirty" with uncommitted changes; empty outside a git checkout.
string(TIMESTAMP T "%b %d %Y %H:%M:%S")
set(GIT "")
execute_process(COMMAND git rev-parse --short=7 HEAD WORKING_DIRECTORY ${DIR}
                OUTPUT_VARIABLE GIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE FAILED)
if(FAILED)
    set(GIT "")
else()
    execute_process(COMMAND git status --porcelain --untracked-files=no WORKING_DIRECTORY ${DIR}
                    OUTPUT_VARIABLE CHANGES OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT "${CHANGES}" STREQUAL "")
        string(APPEND GIT "-dirty")
    endif()
endif()
file(WRITE ${OUT} "const char *esp_reader_build_time = \"${T}\";\nconst char *esp_reader_git = \"${GIT}\";\n")

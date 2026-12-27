find_package(Git REQUIRED)
set(patch "${CMAKE_CURRENT_LIST_DIR}/slint-kawarp.patch")
execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --absolute-git-dir
                OUTPUT_VARIABLE git_dir OUTPUT_STRIP_TRAILING_WHITESPACE
                COMMAND_ERROR_IS_FATAL ANY)
set(applied_patch "${git_dir}/slidal-applied.patch")

if(EXISTS "${applied_patch}")
    set(previous_patch "${applied_patch}")
else()
    set(previous_patch "${patch}")
endif()

execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --check --ignore-space-change "${previous_patch}"
                RESULT_VARIABLE previous_missing ERROR_QUIET)
if(NOT previous_missing)
    file(SHA256 "${previous_patch}" previous_hash)
    file(SHA256 "${patch}" patch_hash)
    if(previous_hash STREQUAL patch_hash)
        file(COPY_FILE "${patch}" "${applied_patch}")
        return()
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --ignore-space-change "${previous_patch}"
                    COMMAND_ERROR_IS_FATAL ANY)
    file(REMOVE "${applied_patch}")
endif()

execute_process(COMMAND "${GIT_EXECUTABLE}" apply --ignore-space-change "${patch}"
                RESULT_VARIABLE apply_failed ERROR_VARIABLE apply_errors)
if(apply_failed)
    message(FATAL_ERROR "Could not apply ${patch} in ${CMAKE_CURRENT_BINARY_DIR}.\n"
                        "Fix the patch, or undo manual edits to the files it touches there.\n${apply_errors}")
endif()
file(COPY_FILE "${patch}" "${applied_patch}")

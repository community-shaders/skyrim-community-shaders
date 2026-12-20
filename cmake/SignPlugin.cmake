# Authenticode-signs FILE when CS_SIGN_PFX / CS_SIGN_PASSWORD are set in the environment, a no-op otherwise.
# Read at build time only: CI caches the build tree and PR builds restore it, so nothing secret may be configured.
if("$ENV{CS_SIGN_PFX}" STREQUAL "")
    return()
endif()

file(
    GLOB _sdk_bin_dirs
    LIST_DIRECTORIES true
    "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64"
)
list(SORT _sdk_bin_dirs COMPARE NATURAL ORDER DESCENDING)
find_program(SIGNTOOL signtool HINTS ${_sdk_bin_dirs} REQUIRED)

execute_process(
    COMMAND
        "${SIGNTOOL}" sign /q /fd SHA256 /f "$ENV{CS_SIGN_PFX}" /p
        "$ENV{CS_SIGN_PASSWORD}" "${FILE}"
    COMMAND_ERROR_IS_FATAL ANY
)
message(STATUS "Signed ${FILE}")

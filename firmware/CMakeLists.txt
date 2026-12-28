# Project file only (SPEC-001-01): no source lists, no globs here.
# The build bootstrap makes the build directory self-contained (SPEC-001-10),
# the test automation lives in cmake/fw_tests.cmake (SPEC-012).
cmake_minimum_required(VERSION 3.16)

include(cmake/fw_bootstrap.cmake)

# Enable the project-wide wolfSSL/wolfSSH user settings (SPEC-001-04): every
# component that includes wolfssl/wolfssh headers must compile with the same
# -DWOLFSSL_USER_SETTINGS the libraries themselves use, so that the single
# components/wolfssl/include/user_settings.h configures all of them.
add_compile_definitions(WOLFSSL_USER_SETTINGS)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/src")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32serialconsole)

include(cmake/fw_tests.cmake)

# --- OTA upload over SSH (REQ-006-01) ---------------------------------------
# 'make ota' builds the application binary and copies it to the device's fixed
# OTA destination with the legacy SCP protocol (-O: OpenSSH 9.0+ defaults to
# SFTP, which the firmware does not implement). The host name pvecon and the
# default SSH identity are assumed.
if("${CONFIG_APP_SSH_PORT}" STREQUAL "")
    set(_fw_ota_port "22")
else()
    set(_fw_ota_port "${CONFIG_APP_SSH_PORT}")
endif()
if("${CONFIG_APP_SSH_USER}" STREQUAL "")
    set(_fw_ota_user "console")
else()
    set(_fw_ota_user "${CONFIG_APP_SSH_USER}")
endif()
add_custom_target(ota
    COMMAND scp -O -P ${_fw_ota_port}
            "${CMAKE_BINARY_DIR}/esp32serialconsole.bin"
            "${_fw_ota_user}@pvecon:/firmware.bin"
    DEPENDS app
    COMMENT "Uploading firmware image to ${_fw_ota_user}@pvecon:/firmware.bin"
    USES_TERMINAL VERBATIM)

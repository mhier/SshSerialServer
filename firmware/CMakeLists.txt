# Project file only (SPEC-001-01): no source lists, no globs here.
# All sources are enumerated by the single component under src/.
cmake_minimum_required(VERSION 3.16)

# Enable the project-wide wolfSSL/wolfSSH user settings (SPEC-001-04): every
# component that includes wolfssl/wolfssh headers must compile with the same
# -DWOLFSSL_USER_SETTINGS the libraries themselves use, so that the single
# components/wolfssl/include/user_settings.h configures all of them.
add_compile_definitions(WOLFSSL_USER_SETTINGS)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/src")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32serialconsole)
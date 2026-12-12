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
# --- Build and test automation (SPEC-001-10, SPEC-012) ----------------------
# Everything runs through the single CMake build directory:
#   cmake --build <dir>                         firmware (native IDF targets)
#   cmake --build <dir> --target flash|monitor|size
#   ctest --test-dir <dir> --output-on-failure  host unit + QEMU smoke tests
#   cmake --build <dir> --target check          same as ctest
# The host tests are a standalone CMake project (system g++, no ESP-IDF),
# configured and built on demand by ctest --build-and-test. The QEMU suite is
# the pytest-embedded harness in test/qemu/; it builds its own images.
include(CTest)

set(FW_HOST_TESTS_BUILD_DIR "${CMAKE_BINARY_DIR}/host-tests" CACHE PATH
    "Build directory of the standalone host unit-test project")

set(_fw_make_program_opt "")
if(CMAKE_MAKE_PROGRAM)
    set(_fw_make_program_opt "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}")
endif()

add_test(NAME host-tests
    COMMAND ${CMAKE_CTEST_COMMAND}
        --build-and-test "${CMAKE_CURRENT_LIST_DIR}/test/host"
                         "${FW_HOST_TESTS_BUILD_DIR}"
        --build-generator "${CMAKE_GENERATOR}"
        --build-options ${_fw_make_program_opt}
                        -DCMAKE_BUILD_TYPE=Debug
        --test-command ${CMAKE_CTEST_COMMAND} --output-on-failure)
set_tests_properties(host-tests PROPERTIES TIMEOUT 300)

set(FW_PYTEST_EXECUTABLE "" CACHE FILEPATH
    "pytest executable for the QEMU smoke tests (empty: search PATH, then the IDF python)")
if(FW_PYTEST_EXECUTABLE)
    set(_fw_pytest "${FW_PYTEST_EXECUTABLE}")
else()
    find_program(_fw_pytest_found NAMES pytest)
    if(_fw_pytest_found)
        set(_fw_pytest "${_fw_pytest_found}")
    else()
        set(_fw_pytest "${PYTHON}" -m pytest)
    endif()
endif()

set(_fw_test_env "IDF_PATH=$ENV{IDF_PATH}")
if(DEFINED ENV{IDF_TOOLS_PATH} AND NOT "$ENV{IDF_TOOLS_PATH}" STREQUAL "")
    list(APPEND _fw_test_env "IDF_TOOLS_PATH=$ENV{IDF_TOOLS_PATH}")
endif()

add_test(NAME qemu-tests
    COMMAND ${_fw_pytest} "${CMAKE_CURRENT_LIST_DIR}/test/qemu" -v)
set_tests_properties(qemu-tests PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
    TIMEOUT 3600
    ENVIRONMENT "${_fw_test_env}")

if(BUILD_TESTING)
    add_custom_target(host-tests
        COMMAND ${CMAKE_CTEST_COMMAND} -R "^host-tests$" --output-on-failure
        USES_TERMINAL VERBATIM)
    add_custom_target(qemu-tests
        COMMAND ${CMAKE_CTEST_COMMAND} -R "^qemu-tests$" --output-on-failure
        USES_TERMINAL VERBATIM)
    add_custom_target(check
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        USES_TERMINAL VERBATIM)
endif()

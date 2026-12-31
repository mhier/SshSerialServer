# Standalone host unit-test build (SPEC-012). NOT part of the firmware build
# (the "exactly two CMakeLists.txt" rule covers the IDF build only).
#
# No ESP-IDF anywhere: the include path is limited to the pure cores and
# header/util.hpp, so the build fails if an ESP-IDF header leaks into them
# (NFR-000-08 portability).

cmake_minimum_required(VERSION 3.16)
project(esp32serialconsole_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

add_executable(host_tests
    test_main.cpp
    test_util.cpp
    test_fan_core.cpp
    test_keyring_core.cpp
    test_commands_core.cpp
    test_history_core.cpp
    test_rpi_seq.cpp
    test_ssh_help.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src/util.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src/keyring_core.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src/ssh_commands_core.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src/ssh_help.cpp
)

target_include_directories(host_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}                        # catch.hpp
    ${CMAKE_CURRENT_LIST_DIR}/../../src              # pure cores
    ${CMAKE_CURRENT_LIST_DIR}/../../header           # util.hpp
)

enable_testing()
add_test(NAME host_tests COMMAND host_tests)
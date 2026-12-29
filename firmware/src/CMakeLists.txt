# The only component of the firmware (SPEC-001-01): enumerates all sources,
# raises the C++ language level if needed, and derives the version.
# The component name is its directory name ("src"), so C and C++ sources are
# compiled and linked with the C++ standard library available.

# IDF includes this file once in CMake script mode (cmake -P, early component
# requirement expansion), where file(GLOB CONFIGURE_DEPENDS) is invalid; the
# keyword is only used in the real component build pass, which is what makes
# adding/removing a source file re-run CMake (SPEC-001-01).
if(DEFINED CMAKE_SCRIPT_MODE_FILE)
    file(GLOB_RECURSE app_srcs "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
else()
    file(GLOB_RECURSE app_srcs CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/*.cpp")
endif()

idf_component_register(
    SRCS ${app_srcs}
    INCLUDE_DIRS "../header"
    PRIV_REQUIRES
        app_update
        nvs_flash
        esp_netif
        esp_wifi
        esp_eth
        esp_driver_gpio
        esp_driver_uart
        esp_driver_ledc
        esp_driver_pcnt
        esp_timer
        esp_hw_support
        esp_partition
        hal
        lwip
        wolfssh
        wolfssl
        joltwallet__littlefs
)

# --- C++ language level and flags (SPEC-000, SPEC-001-08) -------------------
# ESP-IDF 5.5 compiles with -std=gnu++2b, which already satisfies the required
# C++20 minimum (NFR-000-13); exceptions and RTTI are disabled explicitly
# because the xtensa toolchain defaults to exceptions enabled.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -fno-exceptions
    -fno-rtti
    -fno-threadsafe-statics
)

# --- Version derivation (SPEC-001-08, REQ-002-07) ---------------------------
# Version = `git describe --dirty` of the repository at configure time; the
# test-only cache variable FW_VERSION_OVERRIDE takes precedence when set (QEMU
# helpers build a second, distinct image). The build fails if neither yields a
# version. There is no Kconfig fallback string.
if(NOT DEFINED CMAKE_SCRIPT_MODE_FILE)

set(FW_VERSION_OVERRIDE "" CACHE STRING
    "Test-only firmware version override (QEMU images); empty for shipped builds")

if(FW_VERSION_OVERRIDE STREQUAL "")
    execute_process(
        COMMAND git describe --dirty --always
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
        OUTPUT_VARIABLE FW_VERSION_GIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE FW_VERSION_GIT_RESULT
    )
    if(NOT FW_VERSION_GIT_RESULT EQUAL 0)
        message(FATAL_ERROR
            "Cannot derive firmware version: 'git describe --dirty' failed and "
            "FW_VERSION_OVERRIDE is not set (REQ-002-07).")
    endif()
    set(FW_VERSION "${FW_VERSION_GIT}")
else()
    set(FW_VERSION "${FW_VERSION_OVERRIDE}")
endif()
message(STATUS "Firmware version: ${FW_VERSION}")

string(TIMESTAMP FW_BUILD_DATE "%Y-%m-%d")

configure_file(
    "${CMAKE_CURRENT_LIST_DIR}/version_gen.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/version_gen.h"
)
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated")

# --- Build-time configuration checks (SPEC-001-09) --------------------------
# An empty bootstrap key seed is a build error: the Kconfig seed set is the
# documented recovery path after an NVS erase (REQ-004-01/02).
if("${CONFIG_APP_SSH_ROOT_KEY}" STREQUAL "")
    message(FATAL_ERROR
        "CONFIG_APP_SSH_ROOT_KEY is empty: the bootstrap authorized_keys seed "
        "must be configured (REQ-004-01). Set it in sdkconfig or via "
        "menuconfig; the runtime empty-key path is defensive only.")
endif()

# A task watchdog that only prints cannot recover the device and captures no
# post-mortem record: the panic/reboot path is mandatory (REQ-002-06).
if(NOT CONFIG_ESP_TASK_WDT_PANIC)
    message(FATAL_ERROR
        "CONFIG_ESP_TASK_WDT_PANIC must be enabled: the task watchdog has to "
        "panic and reboot (REQ-002-06). Delete sdkconfig and re-configure "
        "from sdkconfig.defaults.")
endif()

# Wi-Fi backend without an SSID is a configuration contradiction.
if(CONFIG_APP_NET_BACKEND_WIFI AND "${CONFIG_APP_WIFI_SSID}" STREQUAL "")
    message(FATAL_ERROR
        "Wi-Fi network backend selected but CONFIG_APP_WIFI_SSID is empty.")
endif()

# --- SPEC-000 acceptance check: no heap in project code ---------------------
# Fails the build loudly if a project source allocates (new/delete/malloc/...
# or an allocating standard container). Comments and string literals are
# ignored; a line that genuinely must use one is exempted by containing the
# marker "heap-allow" (documented RAII exceptions, SPEC-000).
execute_process(
    COMMAND ${PYTHON} "${CMAKE_CURRENT_LIST_DIR}/../scripts/check_no_heap.py"
            "${CMAKE_CURRENT_LIST_DIR}/.."
    RESULT_VARIABLE _heap_check_result
    OUTPUT_VARIABLE _heap_check_output
    ERROR_VARIABLE _heap_check_output
)
if(NOT _heap_check_result EQUAL 0)
    message(FATAL_ERROR "SPEC-000 heap check failed:\n${_heap_check_output}")
endif()

endif()  # NOT CMAKE_SCRIPT_MODE_FILE
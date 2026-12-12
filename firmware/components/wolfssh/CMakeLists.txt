# ESP-IDF adapter for the wolfSSH git submodule (SPEC-001-03).
#
# wolfSSH is pinned as a submodule at firmware/external/wolfssh and is not
# copied into the source tree. The submodule root carries no CMakeLists.txt,
# so ESP-IDF would skip it; this component registers the submodule sources
# under the component name "wolfssh". The wolfSSL they build against is the
# vendored components/wolfssl, which also supplies the shared user_settings.h.

set(WOLFSSH_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../external/wolfssh")
get_filename_component(WOLFSSH_ROOT "${WOLFSSH_ROOT}" ABSOLUTE)

if(NOT EXISTS "${WOLFSSH_ROOT}/wolfssh/ssh.h")
    message(FATAL_ERROR
        "wolfSSH submodule missing at ${WOLFSSH_ROOT}. "
        "Run: git submodule update --init firmware/external/wolfssh")
endif()

idf_component_register(
    SRC_DIRS "${WOLFSSH_ROOT}/src"
    INCLUDE_DIRS
        "${WOLFSSH_ROOT}"
        "${WOLFSSH_ROOT}/wolfssh"
    # misc.c provides out-of-line fallbacks for the inline helpers; it must not
    # be compiled when the inline variants are used (upstream rule).
    EXCLUDE_SRCS "${WOLFSSH_ROOT}/src/misc.c"
    REQUIRES lwip wolfssl
    PRIV_REQUIRES esp_timer driver
)

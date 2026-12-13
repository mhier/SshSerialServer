# Build bootstrap (SPEC-001-01, SPEC-001-10): makes a build directory
# self-contained. Resolves the host prerequisites, the ESP-IDF checkout, the
# tools directory, the build-time environment and the wolfSSH submodule, and
# writes the make program and the PATH shim of the build directory. Carries no
# project settings.

get_filename_component(FW_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

set(FW_DEPS_DIR "${CMAKE_BINARY_DIR}/deps" CACHE PATH
    "Root of everything the build installs (SPEC-001-10)")

# --- Host and generator (step 1) -------------------------------------------
if(NOT CMAKE_HOST_SYSTEM_NAME MATCHES "^(Linux|Darwin)$")
    message(FATAL_ERROR
        "FW: this build supports Linux and macOS only (host: ${CMAKE_HOST_SYSTEM_NAME})")
endif()

if(NOT CMAKE_GENERATOR STREQUAL "Unix Makefiles")
    message(FATAL_ERROR
        "FW: this build requires the generator 'Unix Makefiles' (detected: "
        "'${CMAKE_GENERATOR}'). The build-time environment is provided by the "
        "generated make program and GNUmakefile of the build directory, which "
        "only GNU make reads (SPEC-001-10). Re-run in an empty build directory:\n"
        "  cmake -G \"Unix Makefiles\" -B <build> ${FW_SOURCE_DIR}")
endif()

# --- Host Python (step 2) --------------------------------------------------
find_program(FW_PYTHON3 NAMES python3 python)
if(NOT FW_PYTHON3)
    message(FATAL_ERROR "FW: no python3 found in PATH; install Python 3 and re-run cmake")
endif()

# --- ESP-IDF lookup order (step 3) -----------------------------------------
set(FW_IDF_PATH "" CACHE PATH "ESP-IDF checkout (empty: probe, then download)")
set(FW_IDF_VERSION "v5.5.6" CACHE STRING
    "ESP-IDF release tag downloaded when no installation is found")

set(_fw_idf_candidates "")
if(NOT FW_IDF_PATH STREQUAL "")
    list(APPEND _fw_idf_candidates "${FW_IDF_PATH}")
endif()
if(DEFINED ENV{IDF_PATH} AND NOT "$ENV{IDF_PATH}" STREQUAL "")
    list(APPEND _fw_idf_candidates "$ENV{IDF_PATH}")
endif()
list(APPEND _fw_idf_candidates
    "${FW_DEPS_DIR}/esp-idf"
    "$ENV{HOME}/software/sources/esp-idf"
    "$ENV{HOME}/esp/esp-idf"
    "$ENV{HOME}/esp-idf"
    "/opt/esp-idf")

set(_fw_idf "")
foreach(_fw_candidate IN LISTS _fw_idf_candidates)
    if(NOT _fw_candidate STREQUAL ""
       AND EXISTS "${_fw_candidate}/tools/idf.py"
       AND EXISTS "${_fw_candidate}/tools/cmake/project.cmake"
       AND EXISTS "${_fw_candidate}/components/esp_system/CMakeLists.txt")
        get_filename_component(_fw_idf "${_fw_candidate}" ABSOLUTE)
        break()
    endif()
endforeach()

if(_fw_idf STREQUAL "")
    set(_fw_idf "${FW_DEPS_DIR}/esp-idf")
    if(EXISTS "${_fw_idf}")
        message(STATUS "FW: removing the incomplete ESP-IDF checkout at ${_fw_idf}")
        file(REMOVE_RECURSE "${_fw_idf}")
    endif()
    set(_fw_clone_command
        "git clone --branch ${FW_IDF_VERSION} --depth 1 --recurse-submodules --shallow-submodules https://github.com/espressif/esp-idf.git ${_fw_idf}")
    message(STATUS
        "FW: no ESP-IDF installation found; cloning ${FW_IDF_VERSION} into "
        "${_fw_idf} (the first configure needs network access)")
    execute_process(COMMAND ${_fw_clone_command} RESULT_VARIABLE _fw_clone_result)
    if(NOT _fw_clone_result EQUAL 0)
        message(FATAL_ERROR
            "FW: cloning ESP-IDF failed. The first configure of a build "
            "directory needs network access. Failed command:\n"
            "  ${_fw_clone_command}\n"
            "Provide access, or point -DFW_IDF_PATH at an existing checkout.")
    endif()
endif()

set(FW_IDF_PATH "${_fw_idf}" CACHE PATH "ESP-IDF checkout" FORCE)
execute_process(COMMAND git -C "${FW_IDF_PATH}" describe --tags
    OUTPUT_VARIABLE _fw_idf_version
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE _fw_describe_result)
if(NOT _fw_describe_result EQUAL 0)
    if(EXISTS "${FW_IDF_PATH}/version.txt")
        file(STRINGS "${FW_IDF_PATH}/version.txt" _fw_idf_version LIMIT_COUNT 1)
    else()
        set(_fw_idf_version "unknown version")
    endif()
endif()
message(STATUS "FW: using ESP-IDF ${_fw_idf_version} at ${FW_IDF_PATH}")

# --- Tools directory lookup order (step 4) ---------------------------------
set(FW_IDF_TOOLS_PATH "" CACHE PATH
    "ESP-IDF tools directory (empty: probe, then install)")

set(_fw_tools_candidates "")
if(NOT FW_IDF_TOOLS_PATH STREQUAL "")
    list(APPEND _fw_tools_candidates "${FW_IDF_TOOLS_PATH}")
endif()
if(DEFINED ENV{IDF_TOOLS_PATH} AND NOT "$ENV{IDF_TOOLS_PATH}" STREQUAL "")
    list(APPEND _fw_tools_candidates "$ENV{IDF_TOOLS_PATH}")
endif()
list(APPEND _fw_tools_candidates
    "${FW_DEPS_DIR}/tools"
    "$ENV{HOME}/.espressif"
    "$ENV{HOME}/software/tools/espressif")

# Returns the environment of a candidate when it is usable and empty when it is
# not. Usable means that the export succeeds and describes an existing IDF
# Python environment, so a directory holding only the component cache fails
# here. IDF_PYTHON_ENV_PATH and the deactivation file are unset for the export
# because idf_tools.py omits the former when the caller already has it set.
function(_fw_probe_tools _candidate _out_export)
    execute_process(
        COMMAND /bin/sh -c
            "unset IDF_PYTHON_ENV_PATH IDF_DEACTIVATE_FILE_PATH
export IDF_TOOLS_PATH=\"$1\"
exec \"$2\" \"$3\" export --format key-value" fw-probe
            "${_candidate}" "${FW_PYTHON3}" "${FW_IDF_PATH}/tools/idf_tools.py"
        OUTPUT_VARIABLE _export
        ERROR_QUIET
        RESULT_VARIABLE _result)
    if(_result EQUAL 0 AND _export MATCHES "IDF_PYTHON_ENV_PATH=([^\n]*)")
        if(EXISTS "${CMAKE_MATCH_1}/bin/python")
            set(${_out_export} "${_export}" PARENT_SCOPE)
            return()
        endif()
    endif()
    set(${_out_export} "" PARENT_SCOPE)
endfunction()

macro(_fw_idf_tools)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env "IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH}"
                "${FW_PYTHON3}" "${FW_IDF_PATH}/tools/idf_tools.py"
                --non-interactive ${ARGN}
        RESULT_VARIABLE _fw_tools_result)
    if(NOT _fw_tools_result EQUAL 0)
        message(FATAL_ERROR
            "FW: installing the ESP-IDF tools failed. Failed command:\n"
            "  IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH} ${FW_PYTHON3} "
            "${FW_IDF_PATH}/tools/idf_tools.py --non-interactive ${ARGN}\n"
            "Delete ${FW_DEPS_DIR} and re-run cmake to start over.")
    endif()
endmacro()

set(_fw_tools "")
set(_fw_export "")
foreach(_fw_candidate IN LISTS _fw_tools_candidates)
    if(NOT _fw_candidate STREQUAL "")
        _fw_probe_tools("${_fw_candidate}" _fw_candidate_export)
        if(NOT _fw_candidate_export STREQUAL "")
            get_filename_component(_fw_tools "${_fw_candidate}" ABSOLUTE)
            set(_fw_export "${_fw_candidate_export}")
            break()
        endif()
    endif()
endforeach()

if(_fw_tools STREQUAL "")
    set(FW_IDF_TOOLS_PATH "${FW_DEPS_DIR}/tools" CACHE PATH
        "ESP-IDF tools directory" FORCE)
    message(STATUS
        "FW: no usable ESP-IDF tools installation found; installing the esp32 "
        "toolchain, QEMU and the IDF Python environment into "
        "${FW_IDF_TOOLS_PATH} (needs network access)")
    file(MAKE_DIRECTORY "${FW_IDF_TOOLS_PATH}")
    _fw_idf_tools(install --targets=esp32)
    _fw_idf_tools(install qemu-xtensa)
    _fw_idf_tools(install-python-env --features=+core)
    _fw_probe_tools("${FW_IDF_TOOLS_PATH}" _fw_export)
    if(_fw_export STREQUAL "")
        message(FATAL_ERROR
            "FW: the new tools installation at ${FW_IDF_TOOLS_PATH} does not "
            "export an IDF Python environment. Re-create it with:\n"
            "  IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH} ${FW_PYTHON3} "
            "${FW_IDF_PATH}/tools/idf_tools.py --non-interactive "
            "install-python-env --features=+core")
    endif()
else()
    set(FW_IDF_TOOLS_PATH "${_fw_tools}" CACHE PATH
        "ESP-IDF tools directory" FORCE)
    message(STATUS "FW: using ESP-IDF tools at ${FW_IDF_TOOLS_PATH}")
endif()

# --- Exported environment (step 5) -----------------------------------------
function(_fw_apply_export _export)
    set(_dirs "")
    string(REPLACE "\n" ";" _lines "${_export}")
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "^([A-Za-z_][A-Za-z0-9_]*)=(.*)$")
            set(_key "${CMAKE_MATCH_1}")
            set(_value "${CMAKE_MATCH_2}")
            if(_key STREQUAL "PATH")
                # The export ends its PATH with the literal element $PATH.
                string(REPLACE ":\$PATH" "" _value "${_value}")
                string(REPLACE "\$PATH:" "" _value "${_value}")
                set(_dirs "${_value}")
                set(ENV{PATH} "${_value}:$ENV{PATH}")
            elseif(_key STREQUAL "IDF_DEACTIVATE_FILE_PATH")
                # Temporary file of export.sh, not part of the build environment.
            else()
                set(ENV{${_key}} "${_value}")
                if(_key STREQUAL "IDF_PYTHON_ENV_PATH")
                    set(_python_env "${_value}")
                endif()
            endif()
        endif()
    endforeach()
    set(FW_ENV_PATH_DIRS "${_dirs}" PARENT_SCOPE)
    set(FW_ENV_IDF_PYTHON_ENV_PATH "${_python_env}" PARENT_SCOPE)
endfunction()

_fw_apply_export("${_fw_export}")
set(ENV{IDF_PATH} "${FW_IDF_PATH}")
set(ENV{IDF_TOOLS_PATH} "${FW_IDF_TOOLS_PATH}")

# QEMU is an on_request tool, so a reused tools directory may lack it; it goes
# into that directory because the QEMU tests need it (SPEC-012).
set(_fw_qemu_found FALSE)
string(REPLACE ":" ";" _fw_path_dirs "${FW_ENV_PATH_DIRS}")
foreach(_fw_dir IN LISTS _fw_path_dirs)
    if(EXISTS "${_fw_dir}/qemu-system-xtensa")
        set(_fw_qemu_found TRUE)
        break()
    endif()
endforeach()
if(NOT _fw_qemu_found)
    message(STATUS
        "FW: qemu-system-xtensa is missing from ${FW_IDF_TOOLS_PATH}; "
        "installing it for the QEMU tests")
    _fw_idf_tools(install qemu-xtensa)
    _fw_probe_tools("${FW_IDF_TOOLS_PATH}" _fw_export)
    _fw_apply_export("${_fw_export}")
endif()

if(NOT EXISTS "${FW_ENV_IDF_PYTHON_ENV_PATH}/bin/python")
    message(FATAL_ERROR
        "FW: the tools directory ${FW_IDF_TOOLS_PATH} exports no IDF Python "
        "environment. Create it with:\n"
        "  IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH} ${FW_PYTHON3} "
        "${FW_IDF_PATH}/tools/idf_tools.py --non-interactive "
        "install-python-env --features=+core")
endif()

# IDF runs Kconfig, the component manager, esptool and the monitor with this
# interpreter; the default would be a bare "python" from PATH.
set(PYTHON "${FW_ENV_IDF_PYTHON_ENV_PATH}/bin/python" CACHE FILEPATH
    "Python interpreter of the ESP-IDF environment" FORCE)

find_program(FW_XTENSA_GCC NAMES xtensa-esp32-elf-gcc)
if(NOT FW_XTENSA_GCC)
    message(FATAL_ERROR
        "FW: the tools directory ${FW_IDF_TOOLS_PATH} provides no "
        "xtensa-esp32-elf-gcc. Install the esp32 toolchain with:\n"
        "  IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH} ${FW_PYTHON3} "
        "${FW_IDF_PATH}/tools/idf_tools.py --non-interactive "
        "install --targets=esp32")
endif()
message(STATUS "FW: compiler ${FW_XTENSA_GCC}")

# --- Build-time environment (step 6) ---------------------------------------
# The bootloader is configured at build time by a nested CMake run that IDF
# starts with only -DSDKCONFIG, -DIDF_PATH, -DIDF_TARGET, -DPYTHON and a few
# related options, so that child resolves the compiler through PATH. The
# exported directories therefore have to reach the environment of every recipe:
#
#   <build>/fw-make.sh  the make program recorded in the cache, which puts the
#                       directories into PATH and runs the real make; this is
#                       what "cmake --build" invokes (with -f Makefile);
#   <build>/GNUmakefile preferred by GNU make over Makefile, so a "make" typed
#                       in the build directory gets the same environment; it
#                       includes the generated Makefile unchanged, keeping all
#                       IDF targets and the default goal.
find_program(FW_MAKE NAMES gmake make)
if(NOT FW_MAKE)
    message(FATAL_ERROR "FW: no make found in PATH; install GNU make and re-run cmake")
endif()

set(_fw_wrapper "${CMAKE_BINARY_DIR}/fw-make.sh")
set(_fw_wrapper_content "#!/bin/sh
# generated by fw_bootstrap (SPEC-001-10), do not edit
PATH=${FW_ENV_PATH_DIRS}:\${PATH}
export PATH
exec ${FW_MAKE} \"\$@\"
")
set(_fw_wrapper_current "")
if(EXISTS "${_fw_wrapper}")
    file(READ "${_fw_wrapper}" _fw_wrapper_current)
endif()
if(NOT _fw_wrapper_current STREQUAL _fw_wrapper_content)
    file(WRITE "${_fw_wrapper}" "${_fw_wrapper_content}")
endif()
execute_process(COMMAND chmod 755 "${_fw_wrapper}")
set(CMAKE_MAKE_PROGRAM "${_fw_wrapper}" CACHE FILEPATH
    "Make program of the build; the wrapper provides the build-time environment" FORCE)

set(_fw_shim "# generated by fw_bootstrap (SPEC-001-10), do not edit
export PATH := ${FW_ENV_PATH_DIRS}:\$(PATH)
include Makefile
")
set(_fw_shim_current "")
if(EXISTS "${CMAKE_BINARY_DIR}/GNUmakefile")
    file(READ "${CMAKE_BINARY_DIR}/GNUmakefile" _fw_shim_current)
endif()
if(NOT _fw_shim_current STREQUAL _fw_shim)
    file(WRITE "${CMAKE_BINARY_DIR}/GNUmakefile" "${_fw_shim}")
endif()

# --- wolfSSH submodule (step 7) --------------------------------------------
if(NOT EXISTS "${FW_SOURCE_DIR}/external/wolfssh/wolfssh/ssh.h")
    message(STATUS "FW: fetching the wolfSSH submodule")
    execute_process(
        COMMAND git -C "${FW_SOURCE_DIR}" submodule update --init --recursive
        RESULT_VARIABLE _fw_submodule_result)
    if(NOT _fw_submodule_result EQUAL 0
       OR NOT EXISTS "${FW_SOURCE_DIR}/external/wolfssh/wolfssh/ssh.h")
        message(FATAL_ERROR
            "FW: the wolfSSH submodule is missing. Run:\n"
            "  git -C ${FW_SOURCE_DIR} submodule update --init --recursive")
    endif()
endif()

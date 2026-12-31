# Test automation (SPEC-001-10 step 9, SPEC-012): the Python environment, the
# test layers with the environment CTest hands the QEMU suite, and the
# convenience targets. Carries no project settings.

include(CTest)

set(FW_HOST_TESTS_BUILD_DIR "${CMAKE_BINARY_DIR}/host-tests" CACHE PATH
    "Build directory of the standalone host unit-test project")

# --- Python environment for the QEMU suite (step 8) ------------------------
set(FW_PYTEST_EXECUTABLE "" CACHE FILEPATH
    "pytest executable for the QEMU smoke tests (empty: managed environment)")

if(FW_PYTEST_EXECUTABLE)
    set(_fw_pytest "${FW_PYTEST_EXECUTABLE}")
    execute_process(COMMAND "${_fw_pytest}" --version
        OUTPUT_VARIABLE _fw_pytest_version
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _fw_pytest_result)
    if(NOT _fw_pytest_result EQUAL 0)
        message(FATAL_ERROR
            "FW: FW_PYTEST_EXECUTABLE=${_fw_pytest} does not run. Point it at "
            "a pytest executable or leave it empty to let the build create "
            "its own environment.")
    endif()
else()
    set(FW_PYTEST_VENV "${FW_DEPS_DIR}/pyvenv" CACHE PATH
        "Python virtual environment with the pinned test dependencies (SPEC-001-10)")
    set(_fw_pytest "${FW_PYTEST_VENV}/bin/pytest")
    set(_fw_venv_python "${FW_PYTEST_VENV}/bin/python")
    set(_fw_pytest_ready FALSE)
    if(EXISTS "${_fw_pytest}")
        execute_process(COMMAND "${_fw_pytest}" --version
            OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _fw_pytest_result)
        if(_fw_pytest_result EQUAL 0)
            execute_process(COMMAND "${_fw_venv_python}" -c "import paramiko"
                OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _fw_paramiko_result)
            if(_fw_paramiko_result EQUAL 0)
                set(_fw_pytest_ready TRUE)
            endif()
        endif()
    endif()
    if(NOT _fw_pytest_ready)
        if(NOT EXISTS "${_fw_venv_python}")
            message(STATUS
                "FW: creating the pytest environment in ${FW_PYTEST_VENV} "
                "(needs network access)")
            execute_process(COMMAND "${FW_PYTHON3}" -m venv "${FW_PYTEST_VENV}"
                RESULT_VARIABLE _fw_venv_result)
            if(NOT _fw_venv_result EQUAL 0)
                message(FATAL_ERROR
                    "FW: creating the Python virtual environment failed. "
                    "Failed command:\n"
                    "  ${FW_PYTHON3} -m venv ${FW_PYTEST_VENV}\n"
                    "Install the venv module of Python 3, provide network "
                    "access, or pass "
                    "-DFW_PYTEST_EXECUTABLE=<existing pytest>.")
            endif()
        endif()
        message(STATUS "FW: installing test dependencies into ${FW_PYTEST_VENV}")
        execute_process(
            COMMAND "${FW_PYTEST_VENV}/bin/pip" install
                    --disable-pip-version-check pytest==9.2.0 paramiko==4.0.0
            RESULT_VARIABLE _fw_pip_result)
        if(NOT _fw_pip_result EQUAL 0)
            message(FATAL_ERROR
                "FW: installing test dependencies failed. Failed command:\n"
                "  ${FW_PYTEST_VENV}/bin/pip install "
                "--disable-pip-version-check pytest==9.2.0 paramiko==4.0.0\n"
                "Install the venv module of Python 3, provide network access, "
                "or pass -DFW_PYTEST_EXECUTABLE=<existing pytest>.")
        endif()
        execute_process(COMMAND "${_fw_pytest}" --version
            OUTPUT_VARIABLE _fw_pytest_version
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE _fw_pytest_result)
        if(NOT _fw_pytest_result EQUAL 0)
            message(FATAL_ERROR
                "FW: ${_fw_pytest} does not run after the installation. "
                "Delete ${FW_PYTEST_VENV}, provide network access, or pass "
                "-DFW_PYTEST_EXECUTABLE=<existing pytest>.")
        endif()
    else()
        execute_process(COMMAND "${_fw_pytest}" --version
            OUTPUT_VARIABLE _fw_pytest_version
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    endif()
endif()
message(STATUS "FW: using ${_fw_pytest_version} (${_fw_pytest})")

# --- script-tests: regression tests of the helper scripts -------------------
set(_fw_script_tests_dir "${CMAKE_CURRENT_LIST_DIR}/../test/scripts")

add_test(NAME script-tests
    COMMAND "${_fw_pytest}" "${_fw_script_tests_dir}" -v)
set_tests_properties(script-tests PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.."
    TIMEOUT 120)

# --- host-tests: the standalone Catch2 project -----------------------------
set(_fw_make_program_opt "-DCMAKE_MAKE_PROGRAM=${FW_MAKE}")

add_test(NAME host-tests
    COMMAND ${CMAKE_CTEST_COMMAND}
        --build-and-test "${CMAKE_CURRENT_LIST_DIR}/../test/host"
                         "${FW_HOST_TESTS_BUILD_DIR}"
        --build-generator "${CMAKE_GENERATOR}"
        --build-options ${_fw_make_program_opt}
                        -DCMAKE_BUILD_TYPE=Debug
        --test-command ${CMAKE_CTEST_COMMAND} --output-on-failure)
set_tests_properties(host-tests PROPERTIES TIMEOUT 300)

# --- qemu-tests: the pytest harness with the resolved environment ----------
# The suite reads IDF_PATH and IDF_TOOLS_PATH and sources the export script
# itself, so CTest hands it the values this configure resolved instead of
# whatever the calling shell exports (SPEC-001-10 step 9, SPEC-012).
set(_fw_test_path "$ENV{PATH}")
string(FIND "${_fw_test_path}" "${FW_ENV_PATH_DIRS}:" _fw_prefix_position)
if(_fw_prefix_position EQUAL 0)
    string(LENGTH "${FW_ENV_PATH_DIRS}:" _fw_prefix_length)
    string(SUBSTRING "${_fw_test_path}" ${_fw_prefix_length} -1 _fw_test_path)
endif()
set(_fw_test_env
    "IDF_PATH=${FW_IDF_PATH}"
    "IDF_TOOLS_PATH=${FW_IDF_TOOLS_PATH}"
    "IDF_PYTHON_ENV_PATH=${FW_ENV_IDF_PYTHON_ENV_PATH}"
    "PATH=${FW_ENV_PATH_DIRS}:${_fw_test_path}"
    "FW_DEPS_DIR=${FW_DEPS_DIR}")
set(_fw_qemu_libs "${FW_IDF_TOOLS_PATH}/qemu-libs/usr/lib/x86_64-linux-gnu")
if(EXISTS "${_fw_qemu_libs}")
    list(APPEND _fw_test_env "LD_LIBRARY_PATH=${_fw_qemu_libs}:$ENV{LD_LIBRARY_PATH}")
endif()

# --- qemu-tests: setup fixture + one CTest test per pytest case -------------
# The shared artefacts (client key, test images, base flash image) are built
# once by the qemu-images fixture setup test; the individual test cases run
# with QEMU_USE_PREBUILT=1, so they can be selected, rerun and parallelised
# independently with `ctest -j`.
set(_fw_qemu_dir "${CMAKE_CURRENT_LIST_DIR}/../test/qemu")
set(_fw_qemu_env ${_fw_test_env} "QEMU_USE_PREBUILT=1")

add_test(NAME qemu-images
    COMMAND "${_fw_pytest}" "${_fw_qemu_dir}/test_prepare.py" -v)
set_tests_properties(qemu-images PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.."
    TIMEOUT 3600
    ENVIRONMENT "${_fw_test_env}"
    FIXTURES_SETUP qemu_images
    LABELS qemu)

function(_fw_add_qemu_test name node)
    add_test(NAME ${name}
        COMMAND "${_fw_pytest}" "${_fw_qemu_dir}/${node}" -v)
    set_tests_properties(${name} PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.."
        TIMEOUT 600
        ENVIRONMENT "${_fw_qemu_env}"
        FIXTURES_REQUIRED qemu_images
        LABELS qemu)
endfunction()

_fw_add_qemu_test(qemu-01-boot-smoke "test_boot.py::test_boot_smoke")
_fw_add_qemu_test(qemu-02-persistence "test_boot.py::test_persistence")
_fw_add_qemu_test(qemu-03-ssh-auth "test_ssh.py::test_ssh_auth")
_fw_add_qemu_test(qemu-03-auth-audit "test_ssh_audit.py::test_public_key_audit_requires_valid_signature")
_fw_add_qemu_test(qemu-03-auth-input-safety "test_ssh_audit.py::test_rejected_username_is_not_logged")
_fw_add_qemu_test(qemu-03-command-length "test_ssh.py::test_exec_command_length_boundaries")
_fw_add_qemu_test(qemu-04-key-commands "test_ssh.py::test_key_commands")
_fw_add_qemu_test(qemu-04-key-list-sparse-slots "test_ssh.py::test_key_list_sparse_slots")
_fw_add_qemu_test(qemu-04-key-remove-parallel-console "test_concurrent.py::test_key_remove_with_parallel_console")
_fw_add_qemu_test(qemu-04-key-clear-parallel-console "test_concurrent.py::test_key_clear_with_parallel_console")
_fw_add_qemu_test(qemu-05-scp-ota "test_ota.py::test_scp_ota")
_fw_add_qemu_test(qemu-06-corrupt-image "test_ota.py::test_corrupt_image_and_wrong_path")
_fw_add_qemu_test(qemu-07-rollback "test_ota.py::test_rollback")
_fw_add_qemu_test(qemu-09-bridge-round-trip "test_bridge.py::test_bridge_round_trip")
_fw_add_qemu_test(qemu-09-shell-console "test_bridge.py::test_shell_console")
_fw_add_qemu_test(qemu-09-bridge-input-before-escape "test_bridge.py::test_bridge_input_before_escape")
_fw_add_qemu_test(qemu-10-fan-setting "test_fan.py::test_fan_setting_and_persistence")
_fw_add_qemu_test(qemu-11-history-replay "test_bridge.py::test_history_replay")
_fw_add_qemu_test(qemu-11-history-disabled "test_bridge.py::test_history_disabled_blank_start")
_fw_add_qemu_test(qemu-12-concurrent-sessions "test_concurrent.py::test_concurrent_sessions")
_fw_add_qemu_test(qemu-12-bridge-survives-sequence "test_concurrent.py::test_bridge_survives_sequence")
_fw_add_qemu_test(qemu-12-command-waits "test_concurrent.py::test_command_waits_behind_sequence")
_fw_add_qemu_test(qemu-12-waiting-disconnect "test_concurrent.py::test_waiting_disconnect_releases_entry")
_fw_add_qemu_test(qemu-12-scp-wait-reboot "test_concurrent.py::test_scp_wait_reboot")
_fw_add_qemu_test(qemu-12-reboot-ends-bridge "test_concurrent.py::test_reboot_ends_bridge")
_fw_add_qemu_test(qemu-12-scp-wait-failed "test_concurrent.py::test_scp_wait_after_failed_upload")
_fw_add_qemu_test(qemu-12-scp-wait-aborted "test_concurrent.py::test_scp_wait_after_aborted_upload")
_fw_add_qemu_test(qemu-12-connection-limit "test_concurrent.py::test_connection_table_limit")
_fw_add_qemu_test(qemu-12-stalled-handshake "test_concurrent.py::test_stalled_handshake_isolation")
_fw_add_qemu_test(qemu-12-handshake-deadline "test_concurrent.py::test_handshake_deadline_with_peer_traffic")
_fw_add_qemu_test(qemu-12-source-handshake-limit "test_concurrent.py::test_preauth_source_handshake_limit")
_fw_add_qemu_test(qemu-12-reconnect-rate-limit "test_concurrent.py::test_preauth_reconnect_rate_limit")
_fw_add_qemu_test(qemu-12-source-admission-per-source "test_concurrent.py::test_source_admission_per_source")

# These tests measure wall-clock admission rates, so running them in parallel
# with other CPU-heavy QEMU tests can skew their timing.
set_tests_properties(qemu-12-reconnect-rate-limit qemu-12-source-admission-per-source PROPERTIES
    RUN_SERIAL TRUE)
_fw_add_qemu_test(qemu-12-stalled-command "test_concurrent.py::test_stalled_command_session_isolation")
_fw_add_qemu_test(qemu-12-hostkey-regen-bridge "test_concurrent.py::test_hostkey_regen_with_active_bridge")
_fw_add_qemu_test(qemu-12-hostkey-regen-handshake "test_concurrent.py::test_hostkey_regen_during_handshake")
_fw_add_qemu_test(qemu-12-command-fifo "test_concurrent.py::test_fifo_admission_order")
_fw_add_qemu_test(qemu-12-slot-freed-at-exit "test_concurrent.py::test_slot_freed_before_closing_drain")
_fw_add_qemu_test(qemu-12-queued-restart-reboot "test_concurrent.py::test_queued_restart_not_admitted_during_reboot")
_fw_add_qemu_test(qemu-13-console-slot "test_concurrent.py::test_console_slot_contention")
_fw_add_qemu_test(qemu-13-forward-isolation "test_concurrent.py::test_forward_output_session_isolation")
_fw_add_qemu_test(qemu-13-console-kill "test_concurrent.py::test_console_kill_frees_slot")
_fw_add_qemu_test(qemu-13-console-kill-none "test_concurrent.py::test_console_kill_without_active_bridge")
_fw_add_qemu_test(qemu-heap-stability "test_heap.py::test_heap_stability")
_fw_add_qemu_test(qemu-heap-concurrent "test_heap.py::test_heap_concurrent")

# --- QEMU test registry parity check ----------------------------------------
# Every pytest test function in test/qemu/test_*.py must have a registry entry
# above, so a new test cannot be silently omitted from ctest (SPEC-001-10
# step 9). The qemu-images setup test covers test_prepare.py.
execute_process(
    COMMAND "${FW_PYTHON3}"
            "${CMAKE_CURRENT_LIST_DIR}/../scripts/check_qemu_test_registry.py"
            "${_fw_qemu_dir}" "${CMAKE_CURRENT_LIST_FILE}"
    RESULT_VARIABLE _fw_registry_result
    OUTPUT_VARIABLE _fw_registry_output
    ERROR_VARIABLE _fw_registry_output)
if(NOT _fw_registry_result EQUAL 0)
    message(FATAL_ERROR "FW: QEMU test registry check failed:\n${_fw_registry_output}")
endif()

# --- convenient entry points -----------------------------------------------
if(BUILD_TESTING)
    add_custom_target(host-tests
        COMMAND ${CMAKE_CTEST_COMMAND} -R "^host-tests$" --output-on-failure
        USES_TERMINAL VERBATIM)
    add_custom_target(qemu-tests
        COMMAND ${CMAKE_CTEST_COMMAND} -L qemu --output-on-failure
        USES_TERMINAL VERBATIM)
    add_custom_target(check
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        USES_TERMINAL VERBATIM)
endif()

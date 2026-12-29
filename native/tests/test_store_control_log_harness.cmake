# live_submit_preflight_harness --scope-run and --cancel-only over a store made by hy_r6_prepare_drill: the control-plane log decides
# whether the process goes on. No network: the credentials file does not exist, and no scope key is registered, so a run that accepts the
# log stops at the next local check. (What those modes write to the log is in test_store_control_log.cpp.)
cmake_minimum_required(VERSION 3.22)

foreach(required_var IN ITEMS HARNESS DRILL PROBE SPEC SCRATCH_ROOT)
    if(NOT EXISTS "${${required_var}}")
        message(FATAL_ERROR "${required_var} does not exist: ${${required_var}}")
    endif()
endforeach()

string(RANDOM LENGTH 24 ALPHABET 0123456789abcdef run_name)
file(REAL_PATH "${SCRATCH_ROOT}" scratch_root)
set(scratch "${scratch_root}/store-control-log-${run_name}")
if(EXISTS "${scratch}")
    message(FATAL_ERROR "The scratch directory already exists: ${scratch}")
endif()
file(MAKE_DIRECTORY "${scratch}/requests")
set(store "${scratch}/store")
file(WRITE "${scratch}/policy.txt" "1 600000 1000000000 1000000000 1000000000 100\n")

execute_process(COMMAND "${DRILL}" --output-dir "${store}" --uid 71 --empty
    RESULT_VARIABLE drill_result OUTPUT_VARIABLE drill_output ERROR_VARIABLE drill_output)
if(NOT drill_result STREQUAL "0")
    message(FATAL_ERROR "Store generation returned ${drill_result}. Scratch directory retained at ${scratch}.\n${drill_output}")
endif()

# Runs one mode, which must exit with 1 and say `expected`; `accepted` is whether it must also report the log as opened.
function(expect_stop mode expected accepted)
    set(arguments ${mode} TESTNET "${store}/audit.log" 1 "${store}/operator.kek" "${store}/audit.keys"
        "${scratch}/no-such-credentials" "${scratch}/requests")
    if(mode STREQUAL "--scope-run")
        list(APPEND arguments "${SPEC}" "${scratch}/policy.txt")
    endif()
    execute_process(COMMAND "${HARNESS}" ${arguments} 1
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr TIMEOUT 60)
    string(FIND "${stderr}" "${expected}" message_at)
    string(FIND "${stdout}" "Control-plane log: " opened_at)
    if(NOT result STREQUAL "1" OR message_at EQUAL -1 OR (accepted AND opened_at EQUAL -1) OR (NOT accepted AND NOT opened_at EQUAL -1))
        message(FATAL_ERROR "${mode} returned ${result}; expected 1 with '${expected}' (log accepted: ${accepted}). Scratch directory retained at ${scratch}.\n${stdout}\n${stderr}")
    endif()
endfunction()

file(SHA256 "${store}/control.log" control_before)
expect_stop(--scope-run "scope key registration" TRUE)
expect_stop(--cancel-only "failed to load .env (FileNotFound)" TRUE)
file(SHA256 "${store}/control.log" control_after)
if(NOT control_after STREQUAL control_before)
    message(FATAL_ERROR "Opening the control-plane log changed it. Scratch directory retained at ${scratch}")
endif()

file(RENAME "${store}/control.log" "${scratch}/control.log")
file(RENAME "${store}/control.log.cp.tip" "${scratch}/control.log.cp.tip")
foreach(mode IN ITEMS --scope-run --cancel-only)
    expect_stop(${mode} "control.log: it is missing" FALSE)
endforeach()
if(EXISTS "${store}/control.log" OR EXISTS "${store}/control.log.cp.tip")
    message(FATAL_ERROR "A refused run created a control-plane log. Scratch directory retained at ${scratch}")
endif()

file(RENAME "${scratch}/control.log.cp.tip" "${store}/control.log.cp.tip")
file(WRITE "${store}/control.log" "not a control-plane log")
foreach(mode IN ITEMS --scope-run --cancel-only)
    expect_stop(${mode} "control.log: it did not recover" FALSE)
endforeach()

file(RENAME "${scratch}/control.log" "${store}/control.log")
expect_stop(--scope-run "scope key registration" TRUE)

# A second name for symbol_id 0 (the drill recorded BTCUSDT): neither mode can say which symbol an earlier order meant.
execute_process(COMMAND "${PROBE}" "${store}" ETHUSDT RESULT_VARIABLE probe_result OUTPUT_VARIABLE probe_output ERROR_VARIABLE probe_output)
if(NOT probe_result STREQUAL "0")
    message(FATAL_ERROR "The snapshot probe returned ${probe_result}. Scratch directory retained at ${scratch}.\n${probe_output}")
endif()
file(SHA256 "${store}/control.log" control_before)
foreach(mode IN ITEMS --scope-run --cancel-only)
    expect_stop(${mode} "does not give each symbol_id one symbol" TRUE)
endforeach()
file(SHA256 "${store}/control.log" control_after)
if(NOT control_after STREQUAL control_before)
    message(FATAL_ERROR "A refused run changed the control-plane log. Scratch directory retained at ${scratch}")
endif()

file(REMOVE_RECURSE "${scratch}")

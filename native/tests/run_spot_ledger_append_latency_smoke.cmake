cmake_minimum_required(VERSION 3.22)

# Smoke test for spot_ledger_append_latency_probe: it must run to the end on a small sample, print every report line, and clean up its scratch
# files. It does not look at how large any number is (that is the owner's call, on the target host).

if(NOT DEFINED PROBE OR NOT EXISTS "${PROBE}" OR IS_DIRECTORY "${PROBE}")
    message(FATAL_ERROR "PROBE must name the probe executable")
endif()
if(NOT DEFINED SCRATCH_ROOT OR NOT IS_DIRECTORY "${SCRATCH_ROOT}")
    message(FATAL_ERROR "SCRATCH_ROOT must name the build directory")
endif()

file(REAL_PATH "${PROBE}" probe_path)
file(REAL_PATH "${SCRATCH_ROOT}" scratch_root)
string(RANDOM LENGTH 24 ALPHABET 0123456789abcdef run_id)
set(prefix "${scratch_root}/slat-smoke-${run_id}")

execute_process(
    COMMAND "${probe_path}" 2 10 "${prefix}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr
    TIMEOUT 120)
if(NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "The latency probe returned '${result}', expected 0.
${stdout}${stderr}")
endif()

foreach(expected
        "stores=2 fills_per_store=10"
        "append_us: n=20 "
        "append_after_rotation_us: n=6 "
        "rotate_epoch_us: n=2 "
        "opening_us: n=2 ")
    string(FIND "${stdout}" "${expected}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "The latency probe output lacks '${expected}'.
${stdout}")
    endif()
endforeach()

# Windows can keep a just-deleted file listed for a moment (a scanner or indexer still holds a handle), so a leftover is given up to five
# seconds to disappear before it counts as left behind. A file that is still there after that is a real leftover.
set(leftovers "")
foreach(attempt RANGE 50)
    file(GLOB leftovers "${prefix}*")
    if(NOT leftovers)
        break()
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.1)
endforeach()
if(leftovers)
    message(FATAL_ERROR "The latency probe left scratch files behind: ${leftovers}")
endif()

# A bad argument must be refused, not measured.
execute_process(COMMAND "${probe_path}" 0 10 "${prefix}" RESULT_VARIABLE bad_result OUTPUT_QUIET ERROR_QUIET TIMEOUT 30)
if("${bad_result}" STREQUAL "0")
    message(FATAL_ERROR "The latency probe accepted stores=0.")
endif()

# A prefix that is already taken must be refused, and what was there must be left alone.
file(WRITE "${prefix}.taken" "x")
execute_process(COMMAND "${probe_path}" 1 5 "${prefix}" RESULT_VARIABLE taken_result OUTPUT_QUIET ERROR_QUIET TIMEOUT 30)
if("${taken_result}" STREQUAL "0")
    message(FATAL_ERROR "The latency probe accepted a prefix that was already in use.")
endif()
if(NOT EXISTS "${prefix}.taken")
    message(FATAL_ERROR "The latency probe removed a file it did not create.")
endif()
file(REMOVE "${prefix}.taken")

message(STATUS "Spot ledger append latency probe smoke passed")

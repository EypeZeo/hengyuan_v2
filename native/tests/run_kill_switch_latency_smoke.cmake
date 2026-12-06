cmake_minimum_required(VERSION 3.22)

# Smoke test for kill_switch_latency_probe: it must run to the end on a small sample, print every report line, and clean up
# its scratch files. It does not look at how large any number is (that is the owner's call, on the target host).

if(NOT DEFINED PROBE OR NOT EXISTS "${PROBE}" OR IS_DIRECTORY "${PROBE}")
    message(FATAL_ERROR "PROBE must name the probe executable")
endif()
if(NOT DEFINED SCRATCH_ROOT OR NOT IS_DIRECTORY "${SCRATCH_ROOT}")
    message(FATAL_ERROR "SCRATCH_ROOT must name the build directory")
endif()

file(REAL_PATH "${PROBE}" probe_path)
file(REAL_PATH "${SCRATCH_ROOT}" scratch_root)
string(RANDOM LENGTH 24 ALPHABET 0123456789abcdef run_id)
set(prefix "${scratch_root}/kslat-smoke-${run_id}")

execute_process(
    COMMAND "${probe_path}" 30 "${prefix}" 1
    RESULT_VARIABLE result
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr
    TIMEOUT 60)
if(NOT "${result}" STREQUAL "0")
    message(FATAL_ERROR "The latency probe returned '${result}', expected 0.\n${stdout}${stderr}")
endif()

foreach(expected
        "iterations=30 warmup=3 readers=1"
        "write.reset_us: n=30 "
        "write.trigger_us: n=30 "
        "reader.snapshot.during_write_ns: n="
        "reader.snapshot.idle_ns: n="
        "reader.claim.during_write_ns: n="
        "reader.claim.idle_ns: n="
        "reader.claims: granted=")
    string(FIND "${stdout}" "${expected}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "The latency probe output lacks '${expected}'.\n${stdout}")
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
execute_process(COMMAND "${probe_path}" 0 "${prefix}" RESULT_VARIABLE bad_result OUTPUT_QUIET ERROR_QUIET TIMEOUT 30)
if("${bad_result}" STREQUAL "0")
    message(FATAL_ERROR "The latency probe accepted iterations=0.")
endif()

message(STATUS "Kill-switch latency probe smoke passed")

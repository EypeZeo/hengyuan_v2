cmake_minimum_required(VERSION 3.22)

# Order submission killed from outside (FI-001, FI-002). A child process submits orders in a loop over a real durable log; its parent
# (submit-and-kill) ends it with SIGKILL on POSIX, TerminateProcess on Windows, at a moment it did not choose, and waits until it is gone.
# A second process then checks that the log accounts for every order the submit port saw and carries on without sending any of them again.

if(NOT DEFINED PROBE OR NOT EXISTS "${PROBE}" OR IS_DIRECTORY "${PROBE}")
    message(FATAL_ERROR "PROBE must name the child process executable")
endif()
if(NOT DEFINED SCRATCH_ROOT OR NOT IS_DIRECTORY "${SCRATCH_ROOT}")
    message(FATAL_ERROR "SCRATCH_ROOT must name the build directory")
endif()

file(REAL_PATH "${PROBE}" probe_path)
file(REAL_PATH "${SCRATCH_ROOT}" scratch_root)

set(total_orders 0)
# A different moment each round; where inside an order it falls is up to the machine.
foreach(milliseconds IN ITEMS 350 470 610 740 880 1030 1190 1360)
    string(RANDOM LENGTH 24 ALPHABET 0123456789abcdef run_id)
    set(fixture "${scratch_root}/order-submit-kill-${run_id}")
    file(MAKE_DIRECTORY "${fixture}")

    execute_process(COMMAND "${probe_path}" init-store "${fixture}"
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr TIMEOUT 60)
    if(NOT "${result}" STREQUAL "0")
        message(FATAL_ERROR "init-store returned '${result}'.\nFiles retained in ${fixture}.\n${stdout}${stderr}")
    endif()

    # It fails if the child ended by itself, which it never should.
    execute_process(COMMAND "${probe_path}" submit-and-kill "${fixture}" ${milliseconds}
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr TIMEOUT 60)
    if(NOT "${result}" STREQUAL "0")
        message(FATAL_ERROR "submit-and-kill returned '${result}'.\nFiles retained in ${fixture}.\n${stdout}${stderr}")
    endif()

    execute_process(COMMAND "${probe_path}" verify-after-kill "${fixture}"
        RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr TIMEOUT 60)
    if(NOT "${result}" STREQUAL "0" OR NOT "${stdout}" MATCHES "orders=([0-9]+)")
        message(FATAL_ERROR "killed after ${milliseconds}ms: verify-after-kill returned '${result}'.\nFiles retained in ${fixture}.\n${stdout}${stderr}")
    endif()
    math(EXPR total_orders "${total_orders} + ${CMAKE_MATCH_1}")
    message(STATUS "killed after ${milliseconds}ms: ${stdout}")
    file(REMOVE_RECURSE "${fixture}")
endforeach()

# A machine too slow to send anything before every kill would have checked nothing.
if(total_orders EQUAL 0)
    message(FATAL_ERROR "no order was sent in any round")
endif()
message(STATUS "Order-submit forced-kill recovery passed: ${total_orders} orders over 8 kills")

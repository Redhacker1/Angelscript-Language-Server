if(NOT DEFINED TEST_EXECUTABLE OR NOT EXISTS "${TEST_EXECUTABLE}")
    message(FATAL_ERROR "Catch2 test executable does not exist: ${TEST_EXECUTABLE}")
endif()

execute_process(
    COMMAND "${TEST_EXECUTABLE}" --list-tests
    RESULT_VARIABLE normal_result
    OUTPUT_VARIABLE normal_output
    ERROR_VARIABLE normal_error
)
if(NOT "${normal_result}" STREQUAL "0")
    message(FATAL_ERROR "Catch2 normal test listing failed: ${normal_error}")
endif()

execute_process(
    COMMAND "${TEST_EXECUTABLE}" --list-tests --verbosity quiet
    RESULT_VARIABLE quiet_result
    OUTPUT_VARIABLE quiet_output
    ERROR_VARIABLE quiet_error
)
if(NOT "${quiet_result}" STREQUAL "0")
    message(FATAL_ERROR "Catch2 quiet test listing failed: ${quiet_error}")
endif()

string(REPLACE "\r\n" "\n" normal_output "${normal_output}")
string(REPLACE "\r\n" "\n" quiet_output "${quiet_output}")
string(REPLACE "\n" ";" test_names "${quiet_output}")
set(test_count 0)
set(wrapped_names)
foreach(test_name IN LISTS test_names)
    string(STRIP "${test_name}" test_name)
    if(test_name STREQUAL "")
        continue()
    endif()
    math(EXPR test_count "${test_count} + 1")
    string(FIND "${normal_output}" "${test_name}\n" name_position)
    if(name_position EQUAL -1)
        list(APPEND wrapped_names "${test_name}")
    endif()
endforeach()

if(test_count LESS 1)
    message(FATAL_ERROR "Catch2 quiet test listing did not discover any test cases")
endif()
if(wrapped_names)
    string(JOIN "\n  " wrapped_listing ${wrapped_names})
    message(FATAL_ERROR "Catch2 normal test listing wraps these test names:\n  ${wrapped_listing}")
endif()

message(STATUS "Catch2 listed ${test_count} complete test names without wrapping")
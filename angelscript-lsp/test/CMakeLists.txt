find_package(Catch2 3 QUIET)
if(NOT TARGET Catch2::Catch2WithMain)
    include(FetchContent)
    FetchContent_Declare(Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG v3.5.4
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(Catch2)
endif()

add_executable(AngelscriptLspTests lsp_worker_tests.cpp)
target_link_libraries(AngelscriptLspTests PRIVATE
    AngelscriptLspCore
    Catch2::Catch2WithMain
)
if(WIN32)
    target_compile_definitions(AngelscriptLspTests PRIVATE NOMINMAX)
endif()
add_test(NAME AngelscriptLspTests COMMAND AngelscriptLspTests)
add_test(NAME AngelscriptLspTestDiscovery
    COMMAND ${CMAKE_COMMAND}
        "-DTEST_EXECUTABLE=$<TARGET_FILE:AngelscriptLspTests>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_catch2_discovery.cmake"
)
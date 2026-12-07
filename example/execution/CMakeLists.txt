#
# Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
# Official repository: https://github.com/cppalliance/corosio
#

find_package(stdexec 0.11.0 CONFIG QUIET)
if(NOT stdexec_FOUND)
    include(FetchContent)
    set(_corosio_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    set(STDEXEC_BUILD_TESTS OFF)
    set(STDEXEC_BUILD_EXAMPLES OFF)
    set(STDEXEC_BUILD_DOCS OFF)
    set(STDEXEC_ENABLE_CUDA OFF)
    FetchContent_Declare(
        stdexec
        URL https://github.com/NVIDIA/stdexec/archive/307b83c5689ea7c2e5b31561cdc428697705333e.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SYSTEM
        FIND_PACKAGE_ARGS 0.11.0 CONFIG NAMES stdexec
    )
    FetchContent_MakeAvailable(stdexec)
    set(BUILD_TESTING "${_corosio_saved_build_testing}")
endif()

add_custom_target(corosio_execution_examples)
set_target_properties(corosio_execution_examples PROPERTIES
    FOLDER "examples/execution")

function(corosio_add_exec_demo target source)
    cmake_parse_arguments(_ARGS "" "" "TEST_ARGS" ${ARGN})
    add_executable(${target} ${source})
    target_compile_features(${target} PRIVATE cxx_std_23)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 23
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
        FOLDER "examples/execution")
    target_link_libraries(${target} PRIVATE
        Boost::corosio
        STDEXEC::stdexec)
    if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
            AND NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        target_compile_options(${target} PRIVATE -Wno-unknown-argument)
    endif()
    add_dependencies(corosio_execution_examples ${target})
    add_test(NAME ${target} COMMAND ${target} ${_ARGS_TEST_ARGS})
endfunction()

corosio_add_exec_demo(corosio_example_exec_smoke demo_0_smoke.cpp)
corosio_add_exec_demo(corosio_example_exec_demo_1 demo_1_work_queue_and_echo_server.cpp)
corosio_add_exec_demo(
    corosio_example_exec_demo_2
    demo_2_http_client.cpp
    TEST_ARGS --self-test)
corosio_add_exec_demo(
    corosio_example_exec_demo_3
    demo_3_when_all_and_compute_offload.cpp)
corosio_add_exec_demo(
    corosio_example_exec_demo_4
    demo_4_allocators_and_telemetry.cpp)
corosio_add_exec_demo(
    corosio_example_exec_demo_5
    demo_5_counting_scope.cpp)

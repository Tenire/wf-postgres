cmake_minimum_required(VERSION 3.10)
project(wf_postgres VERSION 0.1.1 LANGUAGES C CXX)

set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "build type")
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(BUILD_TESTING "Build test programs" OFF)
option(BUILD_TUTORIAL "Build tutorial programs" ON)

find_package(OpenSSL 3 REQUIRED)
find_package(Threads REQUIRED)
include(GNUInstallDirs)

# ---------------------------------------------------------------------------
# Locate Workflow library:
# Supports three clean ways:
# 1. Standard system package: find_package(Workflow)
# 2. Pre-built directory via -DWORKFLOW_DIR=/path/to/workflow
# 3. Sibling directory ../workflow
# ---------------------------------------------------------------------------
if(NOT WORKFLOW_DIR)
    find_package(workflow CONFIG QUIET)
    set(WORKFLOW_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../workflow")
endif()

if(TARGET Workflow::workflow)
    set(WORKFLOW_LIB Workflow::workflow)
elseif(TARGET workflow-static)
    set(WORKFLOW_LIB workflow-static)
elseif(TARGET workflow)
    set(WORKFLOW_LIB workflow)
else()
    find_library(WORKFLOW_LIB NAMES workflow libworkflow.a
                 HINTS "${WORKFLOW_DIR}/_lib" "${WORKFLOW_DIR}/lib" "${WORKFLOW_LIB_DIR}"
                 PATH_SUFFIXES lib lib64)
    find_path(WORKFLOW_INCLUDE_DIR NAMES workflow/Workflow.h
              HINTS "${WORKFLOW_DIR}/_include" "${WORKFLOW_DIR}/include"
              PATH_SUFFIXES include)

    if(NOT WORKFLOW_LIB OR NOT WORKFLOW_INCLUDE_DIR)
        message(FATAL_ERROR "Workflow library not found. Build workflow first or pass -DWORKFLOW_DIR=/path/to/workflow")
    endif()

endif()

# Core static library
file(GLOB_RECURSE PG_SRC
    "src/factory/*.cc"
    "src/client/*.cc"
    "src/protocol/*.cc"
    "src/auth/*.cc"
)

add_library(wf_postgres STATIC ${PG_SRC})
add_library(wfpg::wf_postgres ALIAS wf_postgres)

target_include_directories(wf_postgres
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
        ${CMAKE_CURRENT_SOURCE_DIR}/src/auth
        ${CMAKE_CURRENT_SOURCE_DIR}/src/factory
        ${CMAKE_CURRENT_SOURCE_DIR}/src/client
)

target_link_libraries(wf_postgres
    PUBLIC
        ${WORKFLOW_LIB}
        OpenSSL::SSL
        OpenSSL::Crypto
    PRIVATE
        Threads::Threads
)
if(WORKFLOW_INCLUDE_DIR)
    target_include_directories(wf_postgres SYSTEM PUBLIC ${WORKFLOW_INCLUDE_DIR})
endif()
install(TARGETS wf_postgres ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# Tutorials
if(BUILD_TUTORIAL)
    file(GLOB TUTORIAL_SRCS "tutorial/*.cc")
    foreach(TUTORIAL_SRC ${TUTORIAL_SRCS})
        get_filename_component(TUTORIAL_NAME ${TUTORIAL_SRC} NAME_WE)
        add_executable(${TUTORIAL_NAME} ${TUTORIAL_SRC})
        target_link_libraries(${TUTORIAL_NAME} PRIVATE wf_postgres)
    endforeach()
endif()

# Tests
if(BUILD_TESTING)
    enable_testing()
    function(pg_live name target fixture)
        add_test(NAME ${name} COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/test/live.sh"
                 $<TARGET_FILE:${target}> ${fixture} ${ARGN})
        set_tests_properties(${name} PROPERTIES LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 45 RUN_SERIAL TRUE)
    endfunction()
    file(GLOB TEST_SRCS "test/test_*.cc")
    foreach(TEST_SRC ${TEST_SRCS})
        get_filename_component(TEST_NAME ${TEST_SRC} NAME_WE)
        add_executable(${TEST_NAME} ${TEST_SRC})
        target_link_libraries(${TEST_NAME} PRIVATE wf_postgres)
        if(TEST_NAME MATCHES "^test_(main|scalar|array|request|abstractions|fuzzer|scram)$")
            add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
            set_tests_properties(${TEST_NAME} PROPERTIES LABELS unit TIMEOUT 30)
        elseif(TEST_NAME STREQUAL "test_ssl")
            foreach(mode default direct connection connection_disconnect)
                pg_live(test_ssl_${mode} test_ssl tls ${mode})
            endforeach()
        else()
            pg_live(${TEST_NAME} ${TEST_NAME} plain)
            if(TEST_NAME MATCHES "^test_(copy|notify|state|dispatch|cancel|reconnect)$")
                pg_live(${TEST_NAME}_tls ${TEST_NAME} tls)
            endif()
        endif()
        if(TEST_NAME STREQUAL "test_scram")
            target_include_directories(test_scram PRIVATE src/auth)
            pg_live(test_scram_live test_scram scram)
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WORKFLOW_LIB MATCHES "\\.a$")
                target_compile_definitions(test_scram PRIVATE WFPG_RUNTIME_PROBE)
                target_link_libraries(test_scram PRIVATE -Wl,--wrap=epoll_wait,--wrap=PKCS5_PBKDF2_HMAC)
            endif()
        endif()
    endforeach()
endif()

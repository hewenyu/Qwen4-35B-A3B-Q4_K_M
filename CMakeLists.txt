cmake_minimum_required(VERSION 3.24)
project(qwen4_basalt_gateway LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(QWEN4_EMBED_ENGINE "Embed vendored C++/CUDA Basalt-Ada engine directly into qwen4-gateway" OFF)

find_package(Threads REQUIRED)

if(QWEN4_EMBED_ENGINE)
    if(NOT DEFINED BASALT_MODELS OR BASALT_MODELS STREQUAL "")
        set(BASALT_MODELS "qwen4exp" CACHE STRING "" FORCE)
    endif()
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    add_subdirectory(engine)
endif()

set(QWEN4_CORE_SOURCES
    cpp/src/json.cpp
    cpp/src/sha256.cpp
    cpp/src/basalt_pack.cpp
    cpp/src/presets.cpp
    cpp/src/qwen4_protocol.cpp
    cpp/src/video_guard.cpp
    cpp/src/basalt_engine.cpp
    cpp/src/model_downloader.cpp
    cpp/src/http_server.cpp
)
if(NOT QWEN4_EMBED_ENGINE)
    list(APPEND QWEN4_CORE_SOURCES
        engine/src/program/tokenizer/bpe.cpp
        engine/src/program/tokenizer/pretok_qwen35.cpp
        engine/src/program/tokenizer/unicode_flags.cpp
    )
endif()

add_library(qwen4_core STATIC ${QWEN4_CORE_SOURCES})

target_include_directories(qwen4_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
    ${CMAKE_CURRENT_SOURCE_DIR}/engine/include
)

if(QWEN4_EMBED_ENGINE)
    target_link_libraries(qwen4_core PUBLIC tokenizer)
endif()

if(WIN32)
    target_compile_definitions(qwen4_core PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(qwen4_core PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(qwen4_core PUBLIC Threads::Threads ws2_32 winhttp bcrypt shell32)
else()
    target_link_libraries(qwen4_core PUBLIC Threads::Threads)
endif()

if(MSVC)
    target_compile_options(qwen4_core PRIVATE /W3 /utf-8 $<$<CONFIG:Release>:/O2>)
else()
    target_compile_options(qwen4_core PRIVATE -Wall -Wextra -Wpedantic $<$<CONFIG:Release>:-O3>)
endif()

add_executable(qwen4-gateway cpp/src/main.cpp)
target_link_libraries(qwen4-gateway PRIVATE qwen4_core)
if(QWEN4_EMBED_ENGINE)
    target_compile_definitions(qwen4-gateway PRIVATE QWEN4_EMBED_ENGINE=1)
    target_link_libraries(qwen4-gateway PRIVATE basalt_runtime)
    if(MSVC)
        set(_qwen4_manifest "${CMAKE_CURRENT_SOURCE_DIR}/engine/src/platform/basalt.exe.manifest")
        target_link_options(qwen4-gateway PRIVATE "/MANIFEST:EMBED" "/MANIFESTINPUT:${_qwen4_manifest}")
        set_property(TARGET qwen4-gateway APPEND PROPERTY LINK_DEPENDS "${_qwen4_manifest}")
    endif()
endif()

option(QWEN4_BUILD_TESTS "Build C++ unit and integration tests" ON)
if(QWEN4_BUILD_TESTS)
    enable_testing()

    add_executable(qwen4-mock-basalt cpp/tests/mock_basalt.cpp)
    if(MSVC)
        target_compile_options(qwen4-mock-basalt PRIVATE /W3 /utf-8)
    else()
        target_compile_options(qwen4-mock-basalt PRIVATE -Wall -Wextra)
    endif()

    add_executable(qwen4-tests cpp/tests/test_main.cpp)
    target_link_libraries(qwen4-tests PRIVATE qwen4_core)
    target_compile_definitions(qwen4-tests PRIVATE
        QWEN4_MOCK_BASALT_PATH="$<TARGET_FILE:qwen4-mock-basalt>"
    )
    add_dependencies(qwen4-tests qwen4-mock-basalt)
    add_test(NAME qwen4_unit_and_integration COMMAND qwen4-tests)
endif()

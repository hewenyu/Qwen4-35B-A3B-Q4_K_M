cmake_minimum_required(VERSION 3.20)
project(qwen4_basalt_gateway LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(qwen4_core STATIC
    cpp/src/json.cpp
    cpp/src/sha256.cpp
    cpp/src/basalt_pack.cpp
    cpp/src/presets.cpp
    cpp/src/qwen4_protocol.cpp
    cpp/src/basalt_engine.cpp
    cpp/src/model_downloader.cpp
    cpp/src/http_server.cpp
    engine/src/program/tokenizer/bpe.cpp
    engine/src/program/tokenizer/pretok_qwen35.cpp
    engine/src/program/tokenizer/unicode_flags.cpp
)

target_include_directories(qwen4_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
    ${CMAKE_CURRENT_SOURCE_DIR}/engine/include
)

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

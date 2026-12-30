cmake_minimum_required(VERSION 3.22)

if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()

project(CallTap VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CALLTAP_BUILD_TESTS "Build CallTap unit tests" ON)
option(CALLTAP_STATIC_MSVC_RUNTIME "Link MSVC static runtime (/MT) for single-file portability" ON)

if(MSVC AND CALLTAP_STATIC_MSVC_RUNTIME)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Threads REQUIRED)

function(calltap_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4
            /WX
            /utf-8
            /permissive-
            /Zc:__cplusplus
            /EHsc
        )
        target_compile_definitions(${target_name} PRIVATE
            NOMINMAX
            WIN32_LEAN_AND_MEAN
            UNICODE
            _UNICODE
            _WIN32_WINNT=0x0A00
            NTDDI_VERSION=0x0A00000C
        )
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            -Wno-unused-parameter
        )
    endif()
endfunction()

# Platform-independent core library (100% C++20 STL, zero external dependencies)
add_library(calltap_core STATIC
    src/core/logger.cpp
    src/core/hash.cpp
    src/core/toml_parser.cpp
    src/core/json_writer.cpp
    src/core/archive_planner.cpp
    src/core/resampler.cpp
    src/core/wav_rf64.cpp
    src/core/flac_encoder.cpp
    src/core/trigger_engine.cpp
)

target_include_directories(calltap_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(calltap_core PUBLIC
    Threads::Threads
)

calltap_apply_warnings(calltap_core)

# Windows 11 native WASAPI & Win32 tray application
if(WIN32)
    add_library(calltap_win STATIC
        src/win/process_inspector.cpp
        src/win/session_monitor.cpp
        src/win/process_loopback.cpp
        src/win/mic_capture.cpp
        src/win/recording_orchestrator.cpp
        src/win/tray_app.cpp
    )

    target_include_directories(calltap_win PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    target_link_libraries(calltap_win PUBLIC
        calltap_core
        ole32
        oleaut32
        uuid
        mmdevapi
        avrt
        psapi
        shell32
        advapi32
        shlwapi
        gdi32
        user32
        propsys
    )

    calltap_apply_warnings(calltap_win)

    add_executable(CallTap WIN32
        src/win/main_win.cpp
        src/win/CallTap.rc
    )

    target_link_libraries(CallTap PRIVATE
        calltap_win
    )

    calltap_apply_warnings(CallTap)

    if(MSVC)
        # Embed our custom application manifest via CallTap.rc instead of duplicate mt.exe generation
        set_target_properties(CallTap PROPERTIES
            LINK_FLAGS "/MANIFEST:NO"
        )
    endif()
endif()

# Unit test suite
if(CALLTAP_BUILD_TESTS)
    enable_testing()
    add_executable(calltap_tests
        tests/test_main.cpp
    )
    target_link_libraries(calltap_tests PRIVATE
        calltap_core
    )
    calltap_apply_warnings(calltap_tests)
    add_test(NAME calltap_tests COMMAND calltap_tests)
endif()

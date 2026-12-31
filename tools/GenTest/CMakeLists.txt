cmake_minimum_required(VERSION 3.22)

project(GenTest VERSION 0.1.0)

# Headless sanity test for the pattern generators (no JUCE GUI, no audio).

# Stand-alone (cmake -S tools/GenTest): bring JUCE along. As part of the root
# project JUCE and the C++ standard are already set up.
if(NOT TARGET juce::juce_core)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)

    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/JUCE/CMakeLists.txt")
        message(FATAL_ERROR
            "JUCE 9.0.7 was not found in third_party/JUCE. Clone it from the repository root with:\n"
            "  git clone --depth 1 --branch 9.0.7 --single-branch https://github.com/juce-framework/JUCE.git third_party/JUCE")
    endif()

    add_subdirectory(../../third_party/JUCE JUCE)
endif()

add_executable(GenTest
    main.cpp
    ../../src/Pattern.h
    ../../src/Scale.h
    ../../src/StylePresets.h
    ../../src/Generator.h)

target_compile_definitions(GenTest PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0)

target_include_directories(GenTest PRIVATE ../../src)
target_link_libraries(GenTest PRIVATE
    juce::juce_core
    juce::juce_recommended_warning_flags)

if(MSVC)
    target_compile_options(GenTest PRIVATE /utf-8)
endif()

# "ctest" in the build directory runs it; the exit code is non-zero on failure.
# It takes a few seconds: the timeout turns a generator that never returns
# into a failed test.
enable_testing()
add_test(NAME GenTest COMMAND GenTest)
set_tests_properties(GenTest PROPERTIES TIMEOUT 300)

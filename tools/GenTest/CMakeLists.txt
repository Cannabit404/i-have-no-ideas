cmake_minimum_required(VERSION 3.22)

project(GenTest VERSION 0.1.0)

# Headless sanity test for the pattern generators (no JUCE GUI, no audio).
add_subdirectory(../../third_party/JUCE JUCE)

add_executable(GenTest
    main.cpp
    ../../src/Pattern.h
    ../../src/Scale.h
    ../../src/Generator.h)

target_compile_definitions(GenTest PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0)

target_include_directories(GenTest PRIVATE ../../src)
target_link_libraries(GenTest PRIVATE juce::juce_core)

if(MSVC)
    target_compile_options(GenTest PRIVATE /utf-8)
endif()
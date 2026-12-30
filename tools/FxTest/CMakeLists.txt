cmake_minimum_required(VERSION 3.22)

project(FxTest VERSION 0.1.0)

# Headless test for the sequencer engine + musical effects: drives
# processBlock with a fake playhead and asserts the MIDI output.
add_subdirectory(../../third_party/JUCE JUCE)

add_executable(FxTest
    main.cpp
    ../../src/PluginProcessor.cpp
    ../../src/PluginEditor.cpp)

target_compile_definitions(FxTest PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0)

target_include_directories(FxTest PRIVATE ../../src)
target_link_libraries(FxTest PRIVATE
    juce::juce_audio_processors
    juce::juce_gui_basics)

if(MSVC)
    target_compile_options(FxTest PRIVATE /utf-8)
endif()
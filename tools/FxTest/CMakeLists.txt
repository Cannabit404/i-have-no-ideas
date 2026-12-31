cmake_minimum_required(VERSION 3.22)

project(FxTest VERSION 0.1.0)

# Headless test for the sequencer engine + musical effects, the state and
# presets, and the editor: drives processBlock with a fake playhead and
# asserts the MIDI output; the editor is driven without opening a window.

# Stand-alone (cmake -S tools/FxTest): bring JUCE along. As part of the root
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
    juce::juce_gui_basics
    juce::juce_recommended_warning_flags)

if(MSVC)
    target_compile_options(FxTest PRIVATE /utf-8)
endif()

# "ctest" in the build directory runs it; the exit code is non-zero on failure.
# It takes well under a minute: the timeout turns a test that hangs into a
# failed one.
enable_testing()
add_test(NAME FxTest COMMAND FxTest)
set_tests_properties(FxTest PROPERTIES TIMEOUT 300)

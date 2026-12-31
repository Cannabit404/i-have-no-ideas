cmake_minimum_required(VERSION 3.22)

project(IHaveNoIdeas VERSION 0.7.0)

# C++20 everywhere, without compiler-specific extensions.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link the MSVC runtime statically, so the plugin loads on machines without
# the Visual C++ redistributable. Has to be set before JUCE is added.
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# JUCE lives in third_party (shallow clone of the 9.0.7 tag) and is not committed.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JUCE/CMakeLists.txt")
    message(FATAL_ERROR
        "JUCE 9.0.7 was not found in third_party/JUCE. Clone it from the repository root with:\n"
        "  git clone --depth 1 --branch 9.0.7 --single-branch https://github.com/juce-framework/JUCE.git third_party/JUCE")
endif()

add_subdirectory(third_party/JUCE)

juce_add_plugin(IHaveNoIdeas
    COMPANY_NAME "Cannabit"
    PLUGIN_NAME "I Have No Ideas"
    PLUGIN_MANUFACTURER_CODE "Cann"
    PLUGIN_CODE "Ihni"
    FORMATS VST3 Standalone
    PRODUCT_NAME "I Have No Ideas"
    # Built as an instrument, NOT a MIDI effect: Ableton Live refuses
    # third-party VST3 MIDI effects on MIDI tracks, but instruments work and
    # their MIDI output bus can be routed to other tracks ("MIDI From").
    IS_SYNTH TRUE
    IS_MIDI_EFFECT FALSE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT TRUE
    COPY_PLUGIN_AFTER_BUILD FALSE)

juce_generate_juce_header(IHaveNoIdeas)

target_sources(IHaveNoIdeas
    PRIVATE
        src/PluginEditor.cpp
        src/PluginProcessor.cpp)

target_compile_definitions(IHaveNoIdeas
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0)

# The sources are UTF-8: MSVC assumes the system code page unless told. (Only
# comments hold characters outside ASCII; the texts spell theirs as escapes.)
if(MSVC)
    target_compile_options(IHaveNoIdeas PRIVATE /utf-8)
endif()

target_link_libraries(IHaveNoIdeas
    PRIVATE
        juce::juce_audio_utils
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
        juce::juce_recommended_lto_flags)

# Tests: GenTest (generators), FxTest (engine, state, presets, editor) and
# Vst3LoadTest are built with the plugin and run by CTest:
#   ctest --test-dir build -C Release --output-on-failure
# Each test has a timeout of five minutes (they take seconds), so that one
# that hangs fails instead of holding up the run.
option(IHNI_BUILD_TESTS "Build the tests and register them with CTest" ${PROJECT_IS_TOP_LEVEL})

if(IHNI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tools/GenTest)
    add_subdirectory(tools/FxTest)

    # Loads the VST3 that was just built, the way a host does.
    add_subdirectory(tools/Vst3LoadTest)
    add_dependencies(Vst3LoadTest IHaveNoIdeas_VST3)
    add_test(NAME Vst3LoadTest
        COMMAND Vst3LoadTest
            "$<TARGET_GENEX_EVAL:IHaveNoIdeas_VST3,$<TARGET_PROPERTY:IHaveNoIdeas_VST3,JUCE_PLUGIN_ARTEFACT_FILE>>")
    set_tests_properties(Vst3LoadTest PROPERTIES TIMEOUT 300)
endif()

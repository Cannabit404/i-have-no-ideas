cmake_minimum_required(VERSION 3.22)

project(IHaveNoIdeas VERSION 0.1.0)

# JUCE lives in third_party (shallow clone of the 9.0.7 tag).
add_subdirectory(third_party/JUCE)

juce_add_plugin(IHaveNoIdeas
    COMPANY_NAME "Cannabit"
    PLUGIN_NAME "I Have No Ideas"
    PLUGIN_MANUFACTURER_CODE "Cann"
    PLUGIN_CODE "Ihni"
    FORMATS VST3 Standalone
    PRODUCT_NAME "I Have No Ideas"
    IS_SYNTH FALSE
    IS_MIDI_EFFECT TRUE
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

# Our sources contain UTF-8 literals (playhead symbols etc.).
if(MSVC)
    target_compile_options(IHaveNoIdeas PRIVATE /utf-8)
endif()

target_link_libraries(IHaveNoIdeas
    PRIVATE
        juce::juce_audio_utils
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)
cmake_minimum_required(VERSION 3.22)

project(Vst3LoadTest VERSION 0.1.0)

add_subdirectory(../../third_party/JUCE juce)

add_executable(Vst3LoadTest main.cpp)

target_link_libraries(Vst3LoadTest
    PRIVATE
        juce::juce_audio_processors)

target_compile_definitions(Vst3LoadTest
    PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_PLUGINHOST_VST3=1)

if(MSVC)
    target_compile_options(Vst3LoadTest PRIVATE /utf-8)
endif()
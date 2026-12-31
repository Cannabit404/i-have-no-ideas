cmake_minimum_required(VERSION 3.22)

project(Vst3LoadTest VERSION 0.1.0)

# Stand-alone (cmake -S tools/Vst3LoadTest): bring JUCE along. As part of the root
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

    add_subdirectory(../../third_party/JUCE juce)
endif()

add_executable(Vst3LoadTest main.cpp)

target_link_libraries(Vst3LoadTest
    PRIVATE
        juce::juce_audio_processors
        juce::juce_recommended_warning_flags)

target_compile_definitions(Vst3LoadTest
    PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_PLUGINHOST_VST3=1)

if(MSVC)
    target_compile_options(Vst3LoadTest PRIVATE /utf-8)
endif()

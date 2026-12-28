cmake_minimum_required(VERSION 3.22)
project(RingSnap VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")

include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
                     GIT_TAG 8.0.4 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(RingSnap
    PRODUCT_NAME "Ring Snap"
    PLUGIN_MANUFACTURER_CODE Rsnp
    PLUGIN_CODE Rg01
    FORMATS VST3 AU Standalone
    VST3_CATEGORIES Fx Modulation
    COPY_PLUGIN_AFTER_BUILD TRUE)

target_sources(RingSnap PRIVATE Source/Plugin.cpp)
target_compile_definitions(RingSnap PUBLIC
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(RingSnap PRIVATE
    juce::juce_audio_utils juce::juce_dsp
    PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)

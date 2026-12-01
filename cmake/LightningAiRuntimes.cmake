include_guard(GLOBAL)

option(LIGHTNING_ENABLE_LOCAL_AI
    "Build the experimental local AI runtime protocol and job manager" ON)

if(NOT LIGHTNING_ENABLE_LOCAL_AI)
    return()
endif()

include(GNUInstallDirs)

add_library(lightning-ai-runtime-sdk STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiTypes.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiTypes.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/AiLog.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/AiFrame.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/AiFrame.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/RuntimeMain.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtime/RuntimeMain.cpp"
)
target_include_directories(lightning-ai-runtime-sdk
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lightning-ai-runtime-sdk PUBLIC Qt6::Core)
set_target_properties(lightning-ai-runtime-sdk PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

# Every runtime is a separate executable so an engine crash or hang cannot
# take the GUI down. Output sits beside the app in uninstalled builds.
function(lightning_add_ai_runtime)
    cmake_parse_arguments(AI "" "NAME" "SOURCES;LIBS" ${ARGN})
    if(NOT AI_NAME)
        message(FATAL_ERROR "lightning_add_ai_runtime requires NAME <engine>")
    endif()

    set(_target "lightning-ai-${AI_NAME}")
    add_executable(${_target} ${AI_SOURCES})
    target_include_directories(${_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(${_target} PRIVATE lightning-ai-runtime-sdk ${AI_LIBS})

    set(_output_dir "${CMAKE_BINARY_DIR}/ai-runtimes")
    set_target_properties(${_target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_output_dir}")
    foreach(_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_config}" _config_upper)
        set_target_properties(${_target} PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${_config_upper}" "${_output_dir}")
    endforeach()

    if(APPLE)
        install(TARGETS ${_target} RUNTIME DESTINATION "Contents/MacOS")
    elseif(WIN32)
        install(TARGETS ${_target} RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    else()
        install(TARGETS ${_target}
            RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/lightning")
    endif()
endfunction()

set(LIGHTNING_AI_WHISPER AUTO CACHE STRING
    "Build the whisper.cpp transcription runtime (AUTO, ON, OFF)")
set_property(CACHE LIGHTNING_AI_WHISPER PROPERTY STRINGS AUTO ON OFF)
if(NOT LIGHTNING_AI_WHISPER STREQUAL "OFF")
    set(_whisper_lib "")
    find_package(whisper CONFIG QUIET)
    if(TARGET whisper)
        set(_whisper_lib whisper)
    elseif(PkgConfig_FOUND)
        pkg_check_modules(WHISPER QUIET IMPORTED_TARGET whisper)
        if(TARGET PkgConfig::WHISPER)
            set(_whisper_lib PkgConfig::WHISPER)
        endif()
    endif()

    if(_whisper_lib)
        lightning_add_ai_runtime(NAME whisper
            SOURCES
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/main.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/WhisperBackend.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/whisper/WhisperCppEngine.cpp"
            LIBS ${_whisper_lib})
        message(STATUS "whisper.cpp found — building lightning-ai-whisper")
    elseif(LIGHTNING_AI_WHISPER STREQUAL "ON")
        message(FATAL_ERROR
            "LIGHTNING_AI_WHISPER=ON but the whisper.cpp library was not found")
    else()
        message(STATUS "whisper.cpp not found — lightning-ai-whisper skipped")
    endif()
endif()

if(BUILD_TESTING)
    add_executable(lightning-ai-mock
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ai/runtimes/mock/main.cpp")
    target_include_directories(lightning-ai-mock PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(lightning-ai-mock PRIVATE lightning-ai-runtime-sdk)
    set(_mock_output_dir "${CMAKE_BINARY_DIR}/ai-runtimes")
    set_target_properties(lightning-ai-mock PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_mock_output_dir}")
    foreach(_config ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_config}" _config_upper)
        set_target_properties(lightning-ai-mock PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${_config_upper}" "${_mock_output_dir}")
    endforeach()
endif()

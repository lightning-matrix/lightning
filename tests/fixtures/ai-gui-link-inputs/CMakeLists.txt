cmake_minimum_required(VERSION 3.21)
project(ai_gui_link_inputs_fixture LANGUAGES CXX)

set(AI_LINK_CASE "generator" CACHE STRING "")
set(_module "${CMAKE_CURRENT_SOURCE_DIR}/../../../cmake/AiLinkSnapshot.cmake")
include("${_module}")

add_library(benign_support INTERFACE)
add_library(benign_core INTERFACE)
target_link_libraries(benign_core INTERFACE benign_support)
add_library(benign_helper_dep INTERFACE)

set(_root lightning-matrix)
set(_dependencies benign_core)

if(AI_LINK_CASE STREQUAL "generator")
    add_library(generic_helper INTERFACE)
    target_link_libraries(generic_helper INTERFACE benign_helper_dep whisper)
    list(APPEND _dependencies $<$<NOT:$<CONFIG:None>>:generic_helper>)
elseif(AI_LINK_CASE STREQUAL "imported")
    add_library(imported_engine INTERFACE IMPORTED)
    set_target_properties(imported_engine PROPERTIES
        INTERFACE_LINK_LIBRARIES whisper)
    list(APPEND _dependencies imported_engine)
elseif(AI_LINK_CASE STREQUAL "subdir")
    add_subdirectory(subdir)
    list(APPEND _dependencies subdir_helper)
elseif(AI_LINK_CASE STREQUAL "scoped-import")
    add_subdirectory(subdir)
    list(APPEND _dependencies scoped_helper)
elseif(AI_LINK_CASE STREQUAL "renamed-scoped-import"
       OR AI_LINK_CASE STREQUAL "clean-scoped-import")
    set(_hidden_library whisper)
    if(AI_LINK_CASE STREQUAL "clean-scoped-import")
        set(_hidden_library benign_support)
    endif()
    set(_scoped_source "${CMAKE_CURRENT_BINARY_DIR}/scoped-source")
    file(MAKE_DIRECTORY "${_scoped_source}")
    file(WRITE "${_scoped_source}/CMakeLists.txt"
        "add_library(hidden_engine INTERFACE IMPORTED)\n"
        "set_target_properties(hidden_engine PROPERTIES INTERFACE_LINK_LIBRARIES ${_hidden_library})\n"
        "add_library(hidden_helper INTERFACE)\n"
        "target_link_libraries(hidden_helper INTERFACE hidden_engine)\n")
    add_subdirectory("${_scoped_source}" "${CMAKE_CURRENT_BINARY_DIR}/scoped-build")
    list(APPEND _dependencies hidden_helper)
elseif(AI_LINK_CASE STREQUAL "missing-root")
    set(_root fixture-root)
endif()

add_library(${_root} INTERFACE)
target_link_libraries(${_root} INTERFACE ${_dependencies})

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/link_probe.cpp"
    "int main() { return 0; }\n")
add_executable(link_probe "${CMAKE_CURRENT_BINARY_DIR}/link_probe.cpp")
target_link_libraries(link_probe PRIVATE ${_dependencies})
if(AI_LINK_CASE STREQUAL "renamed-scoped-import"
   OR AI_LINK_CASE STREQUAL "clean-scoped-import")
    set_target_properties(link_probe PROPERTIES
        OUTPUT_NAME resolved_probe SUFFIX ".fixture"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/output folder")
endif()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/ai-link-probe-path-$<CONFIG>.txt"
    CONTENT "$<TARGET_FILE:link_probe>")

ai_write_link_snapshot("${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/ai-gui-link-inputs-$<CONFIG>.txt")

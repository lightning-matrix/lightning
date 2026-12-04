if(NOT DEFINED SOURCE_DIR OR NOT DEFINED BUILD_DIR)
    message(FATAL_ERROR "SOURCE_DIR and BUILD_DIR are required")
endif()
if(NOT DEFINED GENERATOR OR GENERATOR STREQUAL "")
    set(GENERATOR "Ninja")
endif()

if(NOT DEFINED CONFIG)
    set(CONFIG "")
endif()

foreach(_case IN ITEMS generator imported subdir scoped-import
                       renamed-scoped-import clean-scoped-import
                       missing-root missing-rule)
    set(_build_dir "${BUILD_DIR}/${_case}")
    file(REMOVE_RECURSE "${_build_dir}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${SOURCE_DIR}" -B "${_build_dir}"
            -G "${GENERATOR}" "-DAI_LINK_CASE=${_case}"
            "-DCMAKE_BUILD_TYPE=${CONFIG}"
        RESULT_VARIABLE _configure
        OUTPUT_VARIABLE _configure_output
        ERROR_VARIABLE _configure_error)
    if(NOT _configure EQUAL 0)
        message(FATAL_ERROR
            "fixture ${_case} configure failed:\n${_configure_output}\n${_configure_error}")
    endif()

    set(_snapshot "${_build_dir}/ai-gui-link-inputs-${CONFIG}.txt")
    if(NOT EXISTS "${_snapshot}")
        message(FATAL_ERROR "fixture ${_case}: snapshot missing: ${_snapshot}")
    endif()
    file(READ "${_build_dir}/ai-link-probe-path-${CONFIG}.txt" _target_file)
    set(_target link_probe)
    if(_case STREQUAL "missing-rule")
        set(_target missing_probe)
        set(_target_file "${_build_dir}/missing_probe")
    endif()

    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DLINK_FILE=${_snapshot}"
            "-DBUILD_DIR=${_build_dir}" "-DTARGET=${_target}"
            "-DTARGET_FILE=${_target_file}" "-DCONFIG=${CONFIG}"
            -P "${CMAKE_CURRENT_LIST_DIR}/AiGuiLinkInputsTest.cmake"
        RESULT_VARIABLE _check
        OUTPUT_VARIABLE _check_output
        ERROR_VARIABLE _check_error)
    if(_case STREQUAL "clean-scoped-import")
        if(NOT _check EQUAL 0)
            message(FATAL_ERROR
                "fixture ${_case}: clean link rejected:\n${_check_output}\n${_check_error}")
        endif()
        continue()
    endif()
    if(_check EQUAL 0)
        message(FATAL_ERROR
            "fixture ${_case}: the link-input check passed:\n${_check_output}")
    endif()

    set(_message "${_check_output}${_check_error}")
    if(_case STREQUAL "missing-root")
        string(FIND "${_message}" "no lightning-matrix record" _position)
        if(_position EQUAL -1)
            message(FATAL_ERROR
                "fixture ${_case}: the check did not reject the missing root:\n${_message}")
        endif()
    elseif(_case STREQUAL "missing-rule")
        string(FIND "${_message}"
            "could not resolve the GUI target's effective link inputs" _position)
        if(_position EQUAL -1)
            message(FATAL_ERROR
                "fixture ${_case}: missing linker rule was not rejected:\n${_message}")
        endif()
    else()
        string(FIND "${_message}"
            "the GUI target links an inference library: whisper" _position)
        if(_position EQUAL -1)
            message(FATAL_ERROR
                "fixture ${_case}: the check did not report whisper:\n${_message}")
        endif()
    endif()
endforeach()

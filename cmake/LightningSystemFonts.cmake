# LIGHTNING_SYSTEM_FONTS: no font file is compiled in or read; every face is
# found by family among the installed fonts (Fedora and other distributions).
#
# The bundled icon font is an instance of Material Symbols Rounded at wght 500,
# opsz 20 (scripts/generate-icon-font.sh). The installed variable font needs
# those axes set by the text item that draws a glyph, and QML's
# font.variableAxes exists only from Qt 6.7, so the line is added to a build
# copy of the QML files that draw glyphs instead of to the files themselves.

set(LIGHTNING_ICON_FONT_QML_FILES qml/Icon.qml qml/ThemePreviewDemo.qml)

# Writes `input` to `output` with the icon axes after the icon family.
function(lightning_write_system_icon_qml input output)
    file(READ "${input}" _qml)
    set(_family "font.family: AppTheme.iconFont\n")
    string(FIND "${_qml}" "${_family}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "${input} no longer sets AppTheme.iconFont on a line of its own")
    endif()
    string(REPLACE "${_family}"
        "${_family}    font.variableAxes: ({ \"FILL\": 0, \"GRAD\": 0, \"opsz\": 20, \"wght\": 500 })\n"
        _qml "${_qml}")
    set(_previous "")
    if(EXISTS "${output}")
        file(READ "${output}" _previous)
    endif()
    if(NOT _qml STREQUAL _previous)
        file(WRITE "${output}" "${_qml}")
    endif()
endfunction()

# Replaces the glyph-drawing files in the list variable with their build copies.
function(lightning_use_system_icon_qml list_variable)
    set(_files "${${list_variable}}")
    foreach(_file IN LISTS LIGHTNING_ICON_FONT_QML_FILES)
        list(FIND _files "${_file}" _index)
        if(_index EQUAL -1)
            message(FATAL_ERROR "${_file} is not in ${list_variable}")
        endif()
        set(_copy "${CMAKE_CURRENT_BINARY_DIR}/system-fonts/${_file}")
        lightning_write_system_icon_qml("${CMAKE_CURRENT_SOURCE_DIR}/${_file}" "${_copy}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/${_file}")
        list(REMOVE_AT _files ${_index})
        list(INSERT _files ${_index} "${_copy}")
    endforeach()
    set(${list_variable} "${_files}" PARENT_SCOPE)
endfunction()

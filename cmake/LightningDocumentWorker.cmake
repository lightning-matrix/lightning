# The optional `lightning-doc-worker` helper.
#
# The helper is a separate, credential-free process built by the Rust backend.
# It is installed beside the application (in libexec with
# LIGHTNING_INSTALL_APP_ID_FILES), never looked up on PATH and never
# downloaded at runtime. Its protocol version is read from the Rust source at
# configure time so the app cannot advertise a version its packaged helper
# does not speak. Without the Rust backend the helper is simply absent and the
# document feature stays unavailable; the rest of the application builds and
# runs unchanged.

# Reads `pub const PROTOCOL_VERSION: u32 = N;` from the helper's parent side.
function(lightning_document_worker_read_protocol out)
    set(_source "${CMAKE_SOURCE_DIR}/rust/src/document/worker.rs")
    if(NOT EXISTS "${_source}")
        message(FATAL_ERROR
            "Document helper protocol source is missing: ${_source}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_source}")
    file(READ "${_source}" _text)
    if(NOT _text MATCHES "pub const PROTOCOL_VERSION: u32 = ([0-9]+);")
        message(FATAL_ERROR
            "Could not find PROTOCOL_VERSION in ${_source}")
    endif()
    if(NOT CMAKE_MATCH_1 GREATER 0)
        message(FATAL_ERROR
            "Document helper PROTOCOL_VERSION must be positive")
    endif()
    set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

function(lightning_document_worker_artifact_name out)
    if(WIN32)
        set(${out} "lightning-doc-worker.exe" PARENT_SCOPE)
    else()
        set(${out} "lightning-doc-worker" PARENT_SCOPE)
    endif()
endfunction()

# RUST_ENABLED: the Rust backend is configured.
# RUST_OUT_DIR: cargo's target directory for this build.
# RUST_PROFILE: cargo profile subdirectory (debug or release).
function(lightning_document_worker_configure RUST_ENABLED RUST_OUT_DIR RUST_PROFILE)
    lightning_document_worker_read_protocol(_protocol)
    lightning_document_worker_artifact_name(_artifact)
    set(LIGHTNING_DOCUMENT_WORKER_PROTOCOL_VERSION "${_protocol}"
        CACHE INTERNAL "Document helper wire-protocol version")
    set(LIGHTNING_DOCUMENT_WORKER_ARTIFACT_NAME "${_artifact}"
        CACHE INTERNAL "Installed document helper file name")

    if(NOT RUST_ENABLED)
        set(LIGHTNING_DOCUMENT_WORKER_HELPER_PATH "" CACHE INTERNAL
            "Document helper binary (empty: Rust backend off)")
        message(STATUS
            "Document helper disabled with the Rust backend; documents unavailable")
        return()
    endif()

    set(_helper "${RUST_OUT_DIR}/${RUST_PROFILE}/${_artifact}")
    set(LIGHTNING_DOCUMENT_WORKER_HELPER_PATH "${_helper}" CACHE INTERNAL
        "Document helper binary beside the application")

    # `cargo build` already builds this crate's bins, so the helper appears
    # with the SDK library and needs no second cargo invocation.
    set(_destination bin)
    set(_place "beside the application")
    if(LIGHTNING_INSTALL_APP_ID_FILES)
        # A distribution package: not a user command, so not in PATH.
        include(GNUInstallDirs)
        set(_destination "${CMAKE_INSTALL_LIBEXECDIR}/lightning-matrix")
        set(_place "in ${_destination}")
    endif()
    install(PROGRAMS "${_helper}" DESTINATION "${_destination}")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(_installed "\${CMAKE_INSTALL_PREFIX}/${_destination}/${_artifact}")
        if(IS_ABSOLUTE "${_destination}")
            set(_installed "${_destination}/${_artifact}")
        endif()
        install(CODE "
            execute_process(COMMAND \"${Python3_EXECUTABLE}\"
                \"${CMAKE_SOURCE_DIR}/cmake/PatchGnuStackAlign.py\"
                \"\$ENV{DESTDIR}${_installed}\"
                RESULT_VARIABLE _patch_result)
            if(NOT _patch_result EQUAL 0)
                message(FATAL_ERROR \"GNU-stack patch failed for ${_artifact}\")
            endif()
        ")
    endif()
    message(STATUS
        "Document helper v${_protocol}: ${_artifact} (installed ${_place})")
endfunction()

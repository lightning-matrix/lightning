# Contract test for cmake/LightningDocumentWorker.cmake, run via `ctest`.
#
# The helper must be a deterministic, platform-named artifact that is compiled
# and installed beside the application, and its wire protocol must be the one
# the app is configured with. A build without the Rust backend must not
# require the helper at all.
#
# Required -D args:
#   SOURCE_ROOT        repository root
#   BINARY_DIR         configured build tree
#   MODULE             cmake/LightningDocumentWorker.cmake
#   EXPECTED_PROTOCOL  value the module parsed at configure time
#   RUST_ENABLED       ON or OFF
#   ARTIFACT_NAME      installed helper file name
#   HELPER_PATH        configured helper binary, or empty

if(NOT SOURCE_ROOT OR NOT BINARY_DIR OR NOT MODULE
   OR NOT DEFINED EXPECTED_PROTOCOL OR NOT DEFINED RUST_ENABLED)
    message(FATAL_ERROR "SOURCE_ROOT, BINARY_DIR, MODULE, EXPECTED_PROTOCOL and RUST_ENABLED are required")
endif()

set(_failures 0)
function(_fail message)
    message(SEND_ERROR "FAIL: ${message}")
    math(EXPR _n "${_failures} + 1")
    set(_failures "${_n}" PARENT_SCOPE)
endfunction()
function(_ok message)
    message(STATUS "ok: ${message}")
endfunction()

# --- 1. The module is the only place that names and installs the helper -----
if(NOT EXISTS "${MODULE}")
    _fail("cmake/LightningDocumentWorker.cmake is missing")
else()
    _ok("document worker module exists")
    file(READ "${MODULE}" _module)
    if(_module MATCHES "find_program")
        _fail("module must not resolve the helper with find_program/PATH")
    else()
        _ok("helper is never resolved through PATH")
    endif()
    if(_module MATCHES "install\\(PROGRAMS")
        _ok("helper is registered with the CMake install manifest")
    else()
        _fail("module does not install the helper")
    endif()
    if(_module MATCHES "rust/src/document/worker\\.rs")
        _ok("module reads the helper protocol from its source")
    else()
        _fail("module does not bind the helper protocol to its source")
    endif()
endif()

if(NOT DEFINED PROTOCOL_SOURCE_INDEX OR PROTOCOL_SOURCE_INDEX LESS 0)
    _fail("protocol source edits must trigger CMake reconfiguration")
endif()

# --- 2. The app's configured protocol is the helper's actual one ------------
set(_worker_source "${SOURCE_ROOT}/rust/src/document/worker.rs")
if(NOT EXISTS "${_worker_source}")
    _fail("rust/src/document/worker.rs is missing")
else()
    file(READ "${_worker_source}" _worker_text)
    if(NOT _worker_text MATCHES "pub const PROTOCOL_VERSION: u32 = ([0-9]+);")
        _fail("helper PROTOCOL_VERSION is not declared where expected")
    elseif(NOT CMAKE_MATCH_1 STREQUAL "${EXPECTED_PROTOCOL}")
        _fail("configured protocol ${EXPECTED_PROTOCOL} != helper source ${CMAKE_MATCH_1}")
    elseif(NOT EXPECTED_PROTOCOL GREATER 0)
        _fail("configured protocol must be positive")
    else()
        _ok("app and helper agree on protocol ${EXPECTED_PROTOCOL}")
    endif()
endif()

# --- 3. Installed artifacts: present only in a Rust backend build -----------
set(_install "${BINARY_DIR}/cmake_install.cmake")
if(NOT EXISTS "${_install}")
    _fail("the configured install manifest is missing")
else()
    file(READ "${_install}" _install_text)
    if(RUST_ENABLED)
        if(NOT HELPER_GENERATED)
            _fail("helper must be a declared build output, not an untracked Cargo side effect")
        endif()
        if(NOT EXISTS "${HELPER_PATH}")
            _fail("configured helper binary is missing after the build")
        endif()
        if(ARTIFACT_NAME STREQUAL "")
            _fail("Rust backend build did not configure a helper artifact name")
        elseif(NOT _install_text MATCHES "${ARTIFACT_NAME}")
            _fail("install manifest does not register ${ARTIFACT_NAME}")
        elseif(NOT _install_text MATCHES "/bin")
            _fail("helper is not installed beside the application binary")
        else()
            _ok("install manifest ships ${ARTIFACT_NAME} in bin")
        endif()
        if(NOT HELPER_PATH MATCHES "${ARTIFACT_NAME}$")
            _fail("configured helper path does not end in ${ARTIFACT_NAME}")
        else()
            _ok("configured helper path is ${HELPER_PATH}")
        endif()
    else()
        if(_install_text MATCHES "lightning-doc-worker")
            _fail("non-Rust build must not require the helper")
        else()
            _ok("non-Rust install manifest leaves the helper out")
        endif()
        if(NOT HELPER_PATH STREQUAL "")
            _fail("non-Rust build configured a helper path")
        else()
            _ok("non-Rust build leaves the helper unavailable")
        endif()
    endif()
endif()

if(_failures GREATER 0)
    message(FATAL_ERROR "${_failures} document worker layout check(s) failed")
endif()
message(STATUS "document worker layout checks passed")

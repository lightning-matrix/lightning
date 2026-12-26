# System SQLCipher and OpenSSL for the Rust backend.
#
# Sets:
#   LIGHTNING_RUST_SYSTEM_LIBRARIES   link after the Rust archive
#   LIGHTNING_CARGO_ENV               extra NAME=value pairs for cargo

option(LIGHTNING_SYSTEM_SQLCIPHER
    "Link the installed SQLCipher instead of the bundled one" OFF)
option(LIGHTNING_SYSTEM_OPENSSL
    "Link the bundled SQLCipher against the installed OpenSSL instead of a vendored one" OFF)

set(LIGHTNING_RUST_SYSTEM_LIBRARIES "")
set(LIGHTNING_CARGO_ENV "")

if(ENABLE_RUST_SDK_BACKEND AND LIGHTNING_SYSTEM_SQLCIPHER)
    if(WIN32 OR APPLE)
        message(FATAL_ERROR "LIGHTNING_SYSTEM_SQLCIPHER is for Linux and BSD packages only")
    endif()
    if(NOT PkgConfig_FOUND)
        message(FATAL_ERROR "LIGHTNING_SYSTEM_SQLCIPHER=ON needs pkg-config")
    endif()
    # libsqlite3-sys looks for exactly this module name and library. Since 4.7
    # SQLCipher installs itself as sqlite3 unless the package renames it.
    pkg_check_modules(LIGHTNING_SQLCIPHER IMPORTED_TARGET sqlcipher)
    if(NOT LIGHTNING_SQLCIPHER_FOUND)
        message(FATAL_ERROR
            "LIGHTNING_SYSTEM_SQLCIPHER=ON but pkg-config has no 'sqlcipher' "
            "module (Fedora: sqlcipher-devel).")
    endif()
    # Checked by running it: a library that is too old or built without what the
    # stores need must stop here, never fall back to plain SQLite.
    unset(LIGHTNING_SQLCIPHER_PROBE_RUN CACHE)
    unset(LIGHTNING_SQLCIPHER_PROBE_COMPILED CACHE)
    set(_probe_dir "${CMAKE_CURRENT_BINARY_DIR}/sqlcipher-probe")
    file(MAKE_DIRECTORY "${_probe_dir}")
    try_run(LIGHTNING_SQLCIPHER_PROBE_RUN LIGHTNING_SQLCIPHER_PROBE_COMPILED
        "${_probe_dir}"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SystemSqlCipherProbe.cpp"
        LINK_LIBRARIES PkgConfig::LIGHTNING_SQLCIPHER
        COMPILE_OUTPUT_VARIABLE _probe_compile_output
        RUN_OUTPUT_VARIABLE _probe_output
        ARGS "${_probe_dir}/probe.sqlite3")
    if(NOT LIGHTNING_SQLCIPHER_PROBE_COMPILED)
        message(FATAL_ERROR
            "LIGHTNING_SYSTEM_SQLCIPHER=ON: the check program does not build "
            "against the installed SQLCipher:\n${_probe_compile_output}")
    endif()
    if(NOT LIGHTNING_SQLCIPHER_PROBE_RUN STREQUAL "0")
        message(FATAL_ERROR
            "The installed SQLCipher cannot hold Lightning's encrypted stores:\n"
            "${_probe_output}\n"
            "Lightning needs SQLCipher 4.14.0 or newer (SQLite 3.51.3) built with "
            "FTS5 and column metadata. Install such a build or configure with "
            "-DLIGHTNING_SYSTEM_SQLCIPHER=OFF to use the bundled one.")
    endif()
    string(REGEX MATCH "SQLCipher [^\n]*SQLite [0-9.]+" _probe_output "${_probe_output}")
    message(STATUS "SQLCipher: system library (${_probe_output})")
    set(LIGHTNING_RUST_SYSTEM_LIBRARIES PkgConfig::LIGHTNING_SQLCIPHER)
    # The same pkg-config, so cargo links the library that was checked.
    set(LIGHTNING_CARGO_ENV "PKG_CONFIG=${PKG_CONFIG_EXECUTABLE}")
elseif(ENABLE_RUST_SDK_BACKEND AND LIGHTNING_SYSTEM_OPENSSL)
    if(NOT OPENSSL_CRYPTO_LIBRARY OR NOT OPENSSL_INCLUDE_DIR)
        message(FATAL_ERROR "LIGHTNING_SYSTEM_OPENSSL=ON but libcrypto was not located")
    endif()
    get_filename_component(_openssl_lib_dir "${OPENSSL_CRYPTO_LIBRARY}" DIRECTORY)
    # libsqlite3-sys uses these two only when both are set.
    set(LIGHTNING_CARGO_ENV
        "OPENSSL_LIB_DIR=${_openssl_lib_dir}"
        "OPENSSL_INCLUDE_DIR=${OPENSSL_INCLUDE_DIR}")
    set(LIGHTNING_RUST_SYSTEM_LIBRARIES OpenSSL::Crypto)
    message(STATUS "SQLCipher: bundled, with the system OpenSSL ${OPENSSL_VERSION}")
endif()

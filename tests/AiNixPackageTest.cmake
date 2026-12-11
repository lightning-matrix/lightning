if(NOT DEFINED SOURCE_DIR OR NOT EXISTS "${SOURCE_DIR}/nix/package.nix")
    message(FATAL_ERROR "nix/package.nix not found under SOURCE_DIR")
endif()

file(READ "${SOURCE_DIR}/nix/package.nix" _package)
file(READ "${SOURCE_DIR}/nix/overlay.nix" _overlay)

foreach(_needle IN ITEMS
        "whisper-cpp"
        "tesseract"
        "leptonica"
        "llama-cpp"
        "LIGHTNING_AI_WHISPER\" true"
        "LIGHTNING_AI_TESSERACT\" true"
        "LIGHTNING_AI_LLAMA\" true"
        "LIGHTNING_AI_BERGAMOT\" true"
        "Bergamot_ROOT"
        "isx86_64"
        "bergamot.nix")
    string(FIND "${_package}" "${_needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "nix/package.nix is missing required Local AI wiring: ${_needle}")
    endif()
endforeach()

string(FIND "${_overlay}" "pkgs = final" _at)
if(_at EQUAL -1)
    message(FATAL_ERROR "nix/overlay.nix does not pass pkgs to package.nix for the Bergamot derivation")
endif()

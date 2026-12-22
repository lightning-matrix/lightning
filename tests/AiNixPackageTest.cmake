if(NOT DEFINED SOURCE_DIR OR NOT EXISTS "${SOURCE_DIR}/nix/package.nix")
    message(FATAL_ERROR "nix/package.nix not found under SOURCE_DIR")
endif()

file(READ "${SOURCE_DIR}/nix/package.nix" _package)
file(READ "${SOURCE_DIR}/nix/overlay.nix" _overlay)

foreach(_needle IN ITEMS
        "whisper-cpp"
        "tesseract"
        "leptonica"
        "libarchive"
        "openblas"
        "curl"
        "llama-cpp"
        "cmakeBool \"LIGHTNING_AI_WHISPER\" true"
        "cmakeBool \"LIGHTNING_AI_TESSERACT\" true"
        "cmakeBool \"LIGHTNING_AI_LLAMA\" true"
        "cmakeBool \"LIGHTNING_AI_BERGAMOT\" bergamotLane"
        "Bergamot_ROOT"
        "withLocalAi ? true"
        "aiLane = withLocalAi &&"
        "cmakeBool \"LIGHTNING_ENABLE_LOCAL_AI\" withLocalAi"
        "isx86_64"
        "bergamot.nix")
    string(FIND "${_package}" "${_needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "nix/package.nix is missing required Local AI wiring: ${_needle}")
    endif()
endforeach()

string(FIND "${_package}" "lib.optionals aiLane [" _ai_begin)
if(_ai_begin EQUAL -1)
    message(FATAL_ERROR "nix/package.nix has no aiLane buildInputs block")
endif()
math(EXPR _ai_begin "${_ai_begin} + 22")
string(LENGTH "${_package}" _len)
math(EXPR _rest "${_len} - ${_ai_begin}")
string(SUBSTRING "${_package}" ${_ai_begin} ${_rest} _ai_tail)
string(FIND "${_ai_tail}" "]" _ai_end)
if(_ai_end EQUAL -1)
    message(FATAL_ERROR "nix/package.nix aiLane buildInputs block has no closing bracket")
endif()
math(EXPR _ai_len "${_ai_end} + 1")
string(SUBSTRING "${_ai_tail}" 0 ${_ai_len} _ai_block)
foreach(_needle IN ITEMS "libarchive" "openblas" "curl")
    string(FIND "${_ai_block}" "${_needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "nix/package.nix aiLane buildInputs are missing: ${_needle}")
    endif()
endforeach()

string(FIND "${_overlay}" "pkgs = final" _at)
if(_at EQUAL -1)
    message(FATAL_ERROR "nix/overlay.nix does not pass pkgs to package.nix for the Bergamot derivation")
endif()

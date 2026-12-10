if(NOT DEFINED INSTALL_SCRIPT OR NOT EXISTS "${INSTALL_SCRIPT}")
    message(FATAL_ERROR "cmake_install.cmake not found: ${INSTALL_SCRIPT}")
endif()

file(READ "${INSTALL_SCRIPT}" _install)

string(FIND "${_install}" "lightning-ai-mock" _mock)
if(NOT _mock EQUAL -1)
    message(FATAL_ERROR "the test-only mock runtime must not be installed")
endif()

string(FIND "${_install}" "lightning-ai-runtime-sdk" _sdk)
if(NOT _sdk EQUAL -1)
    message(FATAL_ERROR "the runtime SDK must not be an installed artifact")
endif()

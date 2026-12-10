# Bergamot translator library (public service/model API).
#
# Imported target: Bergamot::bergamot
#
# The nix prefix records its include roots in share/bergamot/include-dirs.txt
# (relative to the prefix) and its runtime library dirs in
# share/bergamot/runtime-lib-dirs.txt. A conventional include/ + lib/ prefix is
# also accepted; point Bergamot_ROOT or BERGAMOT_ROOT at it.
#
# find_package(Bergamot REQUIRED) fails when the package is absent;
# find_package(Bergamot QUIET) leaves Bergamot_FOUND false.

set(_bergamot_prefixes)
foreach(_bergamot_root IN ITEMS "${Bergamot_ROOT}" "$ENV{BERGAMOT_ROOT}" ${CMAKE_PREFIX_PATH})
  if(_bergamot_root)
    list(APPEND _bergamot_prefixes "${_bergamot_root}")
  endif()
endforeach()
list(APPEND _bergamot_prefixes "${CMAKE_INSTALL_PREFIX}" /usr/local /usr)

set(Bergamot_INCLUDE_DIRS)
set(Bergamot_RUNTIME_LIBRARY_DIRS)
set(Bergamot_LIBRARY "")

find_path(Bergamot_PREFIX_DIR
  NAMES share/bergamot/include-dirs.txt
  PATHS ${_bergamot_prefixes}
  NO_DEFAULT_PATH)

if(Bergamot_PREFIX_DIR)
  file(STRINGS "${Bergamot_PREFIX_DIR}/share/bergamot/include-dirs.txt" _bergamot_include_dirs)
  foreach(_bergamot_include IN LISTS _bergamot_include_dirs)
    list(APPEND Bergamot_INCLUDE_DIRS "${Bergamot_PREFIX_DIR}/${_bergamot_include}")
  endforeach()
  # The nix prefix writes a fixed layout, so its archive is named directly.
  if(EXISTS "${Bergamot_PREFIX_DIR}/lib/libbergamot.a")
    set(Bergamot_LIBRARY "${Bergamot_PREFIX_DIR}/lib/libbergamot.a")
  endif()
  if(EXISTS "${Bergamot_PREFIX_DIR}/share/bergamot/runtime-lib-dirs.txt")
    file(STRINGS "${Bergamot_PREFIX_DIR}/share/bergamot/runtime-lib-dirs.txt"
      Bergamot_RUNTIME_LIBRARY_DIRS)
  endif()
else()
  find_path(Bergamot_INCLUDE_DIR
    NAMES translator/service.h
    PATHS ${_bergamot_prefixes}
    PATH_SUFFIXES include/bergamot/src include/bergamot include/src include
    NO_DEFAULT_PATH)
  if(Bergamot_INCLUDE_DIR)
    list(APPEND Bergamot_INCLUDE_DIRS "${Bergamot_INCLUDE_DIR}")
  endif()
  find_library(Bergamot_LIBRARY
    NAMES bergamot Bergamot bergamot-translator
    PATHS ${_bergamot_prefixes}
    PATH_SUFFIXES lib lib64
    NO_DEFAULT_PATH)
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(Bergamot
  REQUIRED_VARS Bergamot_LIBRARY Bergamot_INCLUDE_DIRS)

if(Bergamot_FOUND AND NOT TARGET Bergamot::bergamot)
  add_library(Bergamot::bergamot UNKNOWN IMPORTED)
  set_target_properties(Bergamot::bergamot PROPERTIES
    IMPORTED_LOCATION "${Bergamot_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${Bergamot_INCLUDE_DIRS}")
  if(Bergamot_RUNTIME_LIBRARY_DIRS)
    set(_bergamot_rpath_options)
    foreach(_bergamot_runtime_dir IN LISTS Bergamot_RUNTIME_LIBRARY_DIRS)
      list(APPEND _bergamot_rpath_options "-Wl,-rpath,${_bergamot_runtime_dir}")
    endforeach()
    set_property(TARGET Bergamot::bergamot PROPERTY
      INTERFACE_LINK_OPTIONS "${_bergamot_rpath_options}")
  endif()
endif()

mark_as_advanced(Bergamot_PREFIX_DIR Bergamot_INCLUDE_DIR Bergamot_LIBRARY)

cmake_minimum_required(VERSION 3.20)
project(bergamot_link_smoke LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(BERGAMOT_MODE "AUTO" CACHE STRING "ON fails when Bergamot is absent; AUTO accepts absence")

if(BERGAMOT_MODE STREQUAL "ON")
  find_package(Bergamot MODULE REQUIRED)
else()
  find_package(Bergamot MODULE QUIET)
endif()

if(Bergamot_FOUND)
  add_executable(bergamot-link-smoke main.cpp)
  target_link_libraries(bergamot-link-smoke PRIVATE Bergamot::bergamot)
endif()

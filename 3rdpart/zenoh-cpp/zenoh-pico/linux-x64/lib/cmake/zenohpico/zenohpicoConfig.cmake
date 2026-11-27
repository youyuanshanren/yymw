# Zenoh-pico for Linux x86_64
# Note: Binary libraries (.so/.a) are not included.
# This config creates a header-only INTERFACE target.
# You need to build zenoh-pico from source or provide pre-built binaries.

include(CMakeFindDependencyMacro)

set(ZENOHPICO_FEATURE_UNSTABLE_API 0)
set(ZENOHPICO_FEATURE_CONNECTIVITY 0)
set(ZENOHPICO_FEATURE_MULTI_THREAD 1)
set(ZENOHPICO_FEATURE_PUBLICATION 1)
set(ZENOHPICO_FEATURE_ADVANCED_PUBLICATION 0)
set(ZENOHPICO_FEATURE_SUBSCRIPTION 1)
set(ZENOHPICO_FEATURE_ADVANCED_SUBSCRIPTION 0)
set(ZENOHPICO_FEATURE_QUERY 1)
set(ZENOHPICO_FEATURE_QUERYABLE 1)
set(ZENOHPICO_FEATURE_RAWETH_TRANSPORT 0)
set(ZENOHPICO_FEATURE_INTEREST 1)
set(ZENOHPICO_FEATURE_LIVELINESS 1)
set(ZENOHPICO_FEATURE_BATCHING 1)

# Compute the installation prefix relative to this file.
get_filename_component(_IMPORT_PREFIX "${CMAKE_CURRENT_LIST_FILE}" PATH)
get_filename_component(_IMPORT_PREFIX "${_IMPORT_PREFIX}" PATH)
get_filename_component(_IMPORT_PREFIX "${_IMPORT_PREFIX}" PATH)
get_filename_component(_IMPORT_PREFIX "${_IMPORT_PREFIX}" PATH)
if(_IMPORT_PREFIX STREQUAL "/")
  set(_IMPORT_PREFIX "")
endif()

if(ON)
  find_dependency(Threads REQUIRED)
endif()

# Check for shared library
set(_zenohpico_so "${_IMPORT_PREFIX}/lib/libzenohpico.so")
set(_zenohpico_a "${_IMPORT_PREFIX}/lib/libzenohpico.a")
set(_zenohpico_found FALSE)

if(NOT TARGET zenohpico::zenohpico_shared)
  if(EXISTS "${_zenohpico_so}")
    add_library(zenohpico::zenohpico_shared SHARED IMPORTED)
    set_target_properties(zenohpico::zenohpico_shared PROPERTIES
      INTERFACE_COMPILE_DEFINITIONS "ZENOH_C_STANDARD=11"
      INTERFACE_INCLUDE_DIRECTORIES "${_IMPORT_PREFIX}/include"
      IMPORTED_LOCATION "${_zenohpico_so}"
    )
    target_link_libraries(zenohpico::zenohpico_shared INTERFACE pthread rt)
    set(ZENOHPICO_SHARED_AVAILABLE TRUE)
    set(_zenohpico_found TRUE)
    message(STATUS "zenoh-pico (Linux x64): found shared library at ${_zenohpico_so}")
  else()
    set(ZENOHPICO_SHARED_AVAILABLE FALSE)
  endif()
endif()

if(NOT TARGET zenohpico::zenohpico_static)
  if(EXISTS "${_zenohpico_a}")
    add_library(zenohpico::zenohpico_static STATIC IMPORTED)
    set_target_properties(zenohpico::zenohpico_static PROPERTIES
      INTERFACE_COMPILE_DEFINITIONS "ZENOH_C_STANDARD=11"
      INTERFACE_INCLUDE_DIRECTORIES "${_IMPORT_PREFIX}/include"
      IMPORTED_LOCATION "${_zenohpico_a}"
    )
    target_link_libraries(zenohpico::zenohpico_static INTERFACE pthread rt)
    set(ZENOHPICO_STATIC_AVAILABLE TRUE)
    set(_zenohpico_found TRUE)
    message(STATUS "zenoh-pico (Linux x64): found static library at ${_zenohpico_a}")
  else()
    set(ZENOHPICO_STATIC_AVAILABLE FALSE)
  endif()
endif()

# 静态优先：默认部署不携带 zenoh 运行库；ZENOH_CPP_PREFER_STATIC=OFF 可退回动态
if(NOT DEFINED ZENOH_CPP_PREFER_STATIC)
  set(ZENOH_CPP_PREFER_STATIC ON)
endif()

if(TARGET zenohpico::zenohpico_static)
  add_library(zenohpico::static ALIAS zenohpico::zenohpico_static)
endif()
if(TARGET zenohpico::zenohpico_shared)
  add_library(zenohpico::shared ALIAS zenohpico::zenohpico_shared)
endif()

if(ZENOH_CPP_PREFER_STATIC AND ZENOHPICO_STATIC_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_static)
elseif(ZENOHPICO_SHARED_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_shared)
elseif(ZENOHPICO_STATIC_AVAILABLE)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_static)
else()
  # No binary library found, create header-only fallback
  message(WARNING "zenoh-pico (Linux x64): no library found at ${_IMPORT_PREFIX}/lib/. "
                  "Creating header-only interface target. You must link the zenoh-pico "
                  "library from another source.")
  if(NOT TARGET zenohpico::zenohpico_shared)
    add_library(zenohpico::zenohpico_shared INTERFACE IMPORTED)
    set_target_properties(zenohpico::zenohpico_shared PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${_IMPORT_PREFIX}/include"
    )
  endif()
  add_library(zenohpico::shared ALIAS zenohpico::zenohpico_shared)
  add_library(zenohpico::lib ALIAS zenohpico::zenohpico_shared)
endif()

#
# Copyright (c) 2022 ZettaScale Technology.
#
# This program and the accompanying materials are made available under the
# terms of the Eclipse Public License 2.0 which is available at
# http://www.eclipse.org/legal/epl-2.0, or the Apache License, Version 2.0
# which is available at https://www.apache.org/licenses/LICENSE-2.0.
#
# SPDX-License-Identifier: EPL-2.0 OR Apache-2.0
#
# Contributors:
#   ZettaScale Zenoh team, <zenoh@zettascale.tech>
#
# Modified: Platform auto-detection for bundled zenoh-c and zenoh-pico backends.

include(CMakeFindDependencyMacro)

# Compute the installation prefix relative to this file.
# This file is at: zenoh-cpp/cmake/zenoh-cpp/zenoh-cppConfig.cmake
# _ZENOH_CPP_PREFIX should be the zenoh-cpp/ directory
# 这里直接用 CMAKE_CURRENT_LIST_DIR + ABSOLUTE 计算（三级路径），
# 交叉编译工具链下 CMAKE_CURRENT_LIST_FILE 可能不是绝对路径，
# 逐级 PATH 会得到空串，进而产生 "/include" 这种不存在的路径。
get_filename_component(_ZENOH_CPP_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(_ZENOH_CPP_PREFIX STREQUAL "/")
  set(_ZENOH_CPP_PREFIX "")
endif()

# ========================================================================
# Platform detection
# ========================================================================

if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
  set(_ZENOH_PLATFORM "win")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
  set(_ZENOH_PLATFORM "android")
elseif(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  set(_ZENOH_PLATFORM "qnx")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_ZENOH_PLATFORM "linux")
else()
  message(WARNING "zenoh-cpp: unsupported platform '${CMAKE_SYSTEM_NAME}'. "
                  "Supported pre-built layouts: linux, android, qnx.")
  set(_ZENOH_PLATFORM "unknown")
endif()

# Determine architecture
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
    if(_ZENOH_PLATFORM STREQUAL "qnx")
      # QNX 预编译目录用 aarch64 命名（zenoh-pico/qnx-aarch64）
      set(_ZENOH_ARCH "aarch64")
    else()
      set(_ZENOH_ARCH "arm64")
    endif()
  else()
    set(_ZENOH_ARCH "x64")
  endif()
elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
  set(_ZENOH_ARCH "x86")
else()
  message(FATAL_ERROR "zenoh-cpp: unknown pointer size, cannot determine architecture")
endif()

message(STATUS "zenoh-cpp: detected platform=${_ZENOH_PLATFORM}, arch=${_ZENOH_ARCH}")

set(_ZENOH_PLATFORM_DIR "${_ZENOH_PLATFORM}-${_ZENOH_ARCH}")

# ========================================================================
# Backend discovery
# ========================================================================

# Users can set ZENOH_CPP_BACKEND to "zenohc" or "zenohpico" to force a
# specific backend. Otherwise both are tried.
if(DEFINED ZENOH_CPP_BACKEND)
  set(_ZENOH_CPP_BACKEND_LIST "${ZENOH_CPP_BACKEND}")
else()
  set(_ZENOH_CPP_BACKEND_LIST "zenohc" "zenohpico")
endif()

set(_ZENOH_CPP_BACKEND_FOUND FALSE)

foreach(_backend ${_ZENOH_CPP_BACKEND_LIST})
  if(_ZENOH_CPP_BACKEND_FOUND)
    break()
  endif()

  if(_backend STREQUAL "zenohc")
    set(_zenohc_config "${_ZENOH_CPP_PREFIX}/zenoh-c/${_ZENOH_PLATFORM_DIR}/lib/cmake/zenohc/zenohcConfig.cmake")
    if(EXISTS "${_zenohc_config}")
      message(STATUS "zenoh-cpp: loading zenoh-c backend from ${_zenohc_config}")
      include("${_zenohc_config}")
      if(TARGET zenohc::lib)
        set(_ZENOH_CPP_BACKEND_FOUND TRUE)
        set(ZENOH_CPP_ACTIVE_BACKEND "zenohc")
        message(STATUS "zenoh-cpp: successfully loaded zenoh-c backend")
      endif()
    endif()
  elseif(_backend STREQUAL "zenohpico")
    set(_zenohpico_config "${_ZENOH_CPP_PREFIX}/zenoh-pico/${_ZENOH_PLATFORM_DIR}/lib/cmake/zenohpico/zenohpicoConfig.cmake")
    if(EXISTS "${_zenohpico_config}")
      message(STATUS "zenoh-cpp: loading zenoh-pico backend from ${_zenohpico_config}")
      include("${_zenohpico_config}")
      if(TARGET zenohpico::lib)
        set(_ZENOH_CPP_BACKEND_FOUND TRUE)
        set(ZENOH_CPP_ACTIVE_BACKEND "zenohpico")
        message(STATUS "zenoh-cpp: successfully loaded zenoh-pico backend")
      endif()
    endif()
  endif()
endforeach()

if(NOT _ZENOH_CPP_BACKEND_FOUND)
  message(FATAL_ERROR "zenoh-cpp: no backend found for platform '${_ZENOH_PLATFORM_DIR}'. "
                      "Tried backends: ${_ZENOH_CPP_BACKEND_LIST}. "
                      "Set ZENOH_CPP_BACKEND to 'zenohc' or 'zenohpico' to force a specific one, "
                      "or ensure the backend library files exist under:\n"
                      "  ${_ZENOH_CPP_PREFIX}/zenoh-c/${_ZENOH_PLATFORM_DIR}/\n"
                      "  ${_ZENOH_CPP_PREFIX}/zenoh-pico/${_ZENOH_PLATFORM_DIR}/")
endif()

# ========================================================================
# Create zenoh-cpp INTERFACE target
# ========================================================================

if(NOT TARGET zenoh-cpp)
  add_library(zenoh-cpp INTERFACE IMPORTED)
  target_include_directories(zenoh-cpp INTERFACE "${_ZENOH_CPP_PREFIX}/include")
endif()

# zenoh-cpp for zenohpico
if(TARGET zenohpico::lib AND NOT TARGET zenoh-cpp_zenohpico)
  message(STATUS "zenoh-cpp: creating target zenoh-cpp::zenohpico")
  add_library(zenoh-cpp_zenohpico INTERFACE IMPORTED)
  target_compile_definitions(zenoh-cpp_zenohpico INTERFACE ZENOHCXX_ZENOHPICO)
  target_include_directories(zenoh-cpp_zenohpico INTERFACE "${_ZENOH_CPP_PREFIX}/include")
  add_dependencies(zenoh-cpp_zenohpico zenohpico::lib)
  target_link_libraries(zenoh-cpp_zenohpico INTERFACE zenohpico::lib)
  add_library(zenoh-cpp::zenohpico ALIAS zenoh-cpp_zenohpico)
endif()

# zenoh-cpp for zenohc
if(TARGET zenohc::lib AND NOT TARGET zenoh-cpp_zenohc)
  message(STATUS "zenoh-cpp: creating target zenoh-cpp::zenohc")
  add_library(zenoh-cpp_zenohc INTERFACE IMPORTED)
  target_compile_definitions(zenoh-cpp_zenohc INTERFACE ZENOHCXX_ZENOHC)
  target_include_directories(zenoh-cpp_zenohc INTERFACE "${_ZENOH_CPP_PREFIX}/include")
  add_dependencies(zenoh-cpp_zenohc zenohc::lib)
  target_link_libraries(zenoh-cpp_zenohc INTERFACE zenohc::lib)
  add_library(zenoh-cpp::zenohc ALIAS zenoh-cpp_zenohc)
endif()

if(NOT TARGET zenoh-cpp_zenohpico AND NOT TARGET zenoh-cpp_zenohc)
  message(FATAL_ERROR "zenoh-cpp: failed to create backend targets. "
                      "Make sure either zenoh-c or zenoh-pico is available.")
endif()

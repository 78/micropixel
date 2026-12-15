# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20)
set(MPX_BOARD bl616cl)
include_directories("${CMAKE_CURRENT_LIST_DIR}/../../config" "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/config")
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/host.cmake")
project(micropixel_${MPX_BOARD})
include("${MPX_ROOT}/cmake/image.cmake")

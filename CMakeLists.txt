cmake_minimum_required(VERSION 3.22)
project(kecepatan LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PRELOADER_ANDROID_ROOT "${CMAKE_CURRENT_LIST_DIR}/preloader"
    CACHE PATH "Path to LiteLDev/preloader-android")
if(NOT EXISTS "${PRELOADER_ANDROID_ROOT}/include/pl/Mod.hpp")
  message(FATAL_ERROR "preloader-android not found at ${PRELOADER_ANDROID_ROOT}")
endif()

include(FetchContent)
if(NOT TARGET fmt::fmt)
  FetchContent_Declare(fmt GIT_REPOSITORY https://github.com/fmtlib/fmt.git GIT_TAG 11.2.0)
  set(FMT_DOC OFF CACHE BOOL "" FORCE)
  set(FMT_TEST OFF CACHE BOOL "" FORCE)
  set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(fmt)
endif()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out/${ANDROID_ABI}")

if(NOT TARGET preloader)
  add_subdirectory("${PRELOADER_ANDROID_ROOT}" "${CMAKE_BINARY_DIR}/_preloader_android")
endif()

add_library(kecepatan SHARED src/KecepatanMod.cpp)
set_target_properties(kecepatan PROPERTIES OUTPUT_NAME "kecepatan")
target_include_directories(kecepatan PRIVATE "${PRELOADER_ANDROID_ROOT}/include")
target_compile_options(kecepatan PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden)
find_library(LOG_LIB log)
target_link_libraries(kecepatan PRIVATE preloader fmt::fmt ${LOG_LIB})

cmake_minimum_required(VERSION 3.28)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" RH_VERSION)
string(STRIP "${RH_VERSION}" RH_VERSION)

project(RenameHub VERSION ${RH_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus)
  add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
endif()

set(RH_GIT_COMMIT "unknown" CACHE STRING "Git commit injected into build metadata")
if(RH_GIT_COMMIT STREQUAL "unknown")
  execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE RH_GIT_COMMIT_LOCAL
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE RH_GIT_RESULT)
  if(RH_GIT_RESULT EQUAL 0)
    set(RH_GIT_COMMIT "${RH_GIT_COMMIT_LOCAL}")
  endif()
endif()

message(STATUS "RenameHub version: ${RH_VERSION}, commit: ${RH_GIT_COMMIT}")

include(CTest)
add_subdirectory(engine)

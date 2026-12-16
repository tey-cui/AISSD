cmake_minimum_required(VERSION 3.16)
project(iodirect VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

option(IODIRECT_ENABLE_CUDA "Build CUDA portal stubs when nvcc is available" ON)
option(IODIRECT_BUILD_EXAMPLES "Build example programs" ON)
option(IODIRECT_BUILD_TESTS "Build smoke tests" ON)

if(WIN32)
  message(STATUS "Windows build: TCP + LocalSlab demos; Unix sockets disabled")
  # winsock2.h pulls in windows.h; keep its min/max macros away from std::min/max.
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  # CUDA optional; Windows audience demo does not require it.
endif()

include(CheckLanguage)
if(IODIRECT_ENABLE_CUDA)
  check_language(CUDA)
  if(CMAKE_CUDA_COMPILER)
    enable_language(CUDA)
    set(IODIRECT_HAS_CUDA ON)
    message(STATUS "CUDA found: building GPU portal stubs")
  else()
    set(IODIRECT_HAS_CUDA OFF)
    message(STATUS "CUDA not found: using CPU portal only")
  endif()
else()
  set(IODIRECT_HAS_CUDA OFF)
endif()

add_library(iodirect_proto INTERFACE)
target_include_directories(iodirect_proto INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_subdirectory(common)
add_subdirectory(server)
add_subdirectory(client)
add_subdirectory(engine)

if(IODIRECT_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(IODIRECT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

install(DIRECTORY include/iodirect DESTINATION include)
install(DIRECTORY engine/include/iodirect DESTINATION include)

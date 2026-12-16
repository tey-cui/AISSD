add_library(iodirect_common STATIC
  net.cpp
  os_socket.cpp
  time.cpp
  slab_store.cpp
)
target_include_directories(iodirect_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_common PUBLIC iodirect_proto Threads::Threads)
if(WIN32)
  target_link_libraries(iodirect_common PUBLIC ws2_32)
  target_compile_definitions(iodirect_common PUBLIC IODIRECT_PLATFORM_WINDOWS=1)
else()
  target_compile_definitions(iodirect_common PUBLIC IODIRECT_PLATFORM_WINDOWS=0)
  target_compile_options(iodirect_common PRIVATE -Wall -Wextra -Wpedantic)
endif()

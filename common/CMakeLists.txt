add_library(iodirect_common STATIC
  net.cpp
  time.cpp
  slab_store.cpp
)
target_include_directories(iodirect_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_common PUBLIC iodirect_proto)
target_compile_options(iodirect_common PRIVATE -Wall -Wextra -Wpedantic)

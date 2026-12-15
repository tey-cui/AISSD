add_library(iodirect_server_lib STATIC
  slab_store.cpp
  session.cpp
)
target_include_directories(iodirect_server_lib PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_server_lib PUBLIC iodirect_common)
target_compile_options(iodirect_server_lib PRIVATE -Wall -Wextra -Wpedantic)

add_executable(iodirectd main.cpp)
target_link_libraries(iodirectd PRIVATE iodirect_server_lib)
target_compile_options(iodirectd PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS iodirectd RUNTIME DESTINATION bin)

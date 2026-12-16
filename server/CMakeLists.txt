add_library(iodirect_server_lib STATIC
  session.cpp
)
target_include_directories(iodirect_server_lib PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_server_lib PUBLIC iodirect_common)
if(NOT WIN32)
  target_compile_options(iodirect_server_lib PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(iodirectd main.cpp)
target_link_libraries(iodirectd PRIVATE iodirect_server_lib)
if(NOT WIN32)
  target_compile_options(iodirectd PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS iodirectd RUNTIME DESTINATION bin)

add_library(iodirect_engine STATIC
  block_pool.cpp
  kv_connector.cpp
  kv_page_manager.cpp
  fake_model.cpp
  engine.cpp
)
target_include_directories(iodirect_engine PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_engine PUBLIC iodirect_client)
if(NOT WIN32)
  target_compile_options(iodirect_engine PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS iodirect_engine ARCHIVE DESTINATION lib)
install(DIRECTORY include/iodirect DESTINATION include)

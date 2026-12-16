add_library(iodirect_engine STATIC
  block_pool.cpp
  kv_connector.cpp
  kv_page_manager.cpp
  fake_model.cpp
  engine.cpp
  tiering/notify.cpp
  tiering/slot_l2_adapter.cpp
  tiering/mock_l2_adapter.cpp
  tiering/slab_l2_adapters.cpp
  tiering/kv_tier_manager.cpp
  tiering/l1_manager.cpp
  tiering/store_controller.cpp
  tiering/prefetch_controller.cpp
  tiering/eviction_controller.cpp
  tiering/storage_manager.cpp
)
target_include_directories(iodirect_engine PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_engine PUBLIC iodirect_client)
find_package(Threads REQUIRED)
target_link_libraries(iodirect_engine PUBLIC Threads::Threads)
if(NOT WIN32)
  target_compile_options(iodirect_engine PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS iodirect_engine ARCHIVE DESTINATION lib)
install(DIRECTORY include/iodirect DESTINATION include)

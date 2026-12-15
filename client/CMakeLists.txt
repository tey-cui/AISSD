set(IODIRECT_CLIENT_SOURCES
  store.cpp
  portal.cpp
  gpu_sim.cpp
)

if(IODIRECT_HAS_CUDA)
  list(APPEND IODIRECT_CLIENT_SOURCES portal_cuda.cu gpu_sim_cuda.cu)
endif()

add_library(iodirect_client STATIC ${IODIRECT_CLIENT_SOURCES})
target_include_directories(iodirect_client PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(iodirect_client PUBLIC iodirect_common Threads::Threads)
if(NOT WIN32)
  target_compile_options(iodirect_client PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(IODIRECT_HAS_CUDA)
  target_compile_definitions(iodirect_client PUBLIC IODIRECT_HAS_CUDA=1)
  set_target_properties(iodirect_client PROPERTIES CUDA_SEPARABLE_COMPILATION ON)
else()
  target_compile_definitions(iodirect_client PUBLIC IODIRECT_HAS_CUDA=0)
endif()

install(TARGETS iodirect_client ARCHIVE DESTINATION lib)

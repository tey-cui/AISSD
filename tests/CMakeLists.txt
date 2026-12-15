add_executable(test_protocol test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE iodirect_client iodirect_server_lib)
target_compile_options(test_protocol PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME test_protocol COMMAND test_protocol)

add_executable(test_gpu_sim test_gpu_sim.cpp)
target_link_libraries(test_gpu_sim PRIVATE iodirect_client iodirect_server_lib)
target_compile_options(test_gpu_sim PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME test_gpu_sim COMMAND test_gpu_sim)

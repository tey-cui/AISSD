add_executable(smoke_demo smoke_demo.cpp)
target_link_libraries(smoke_demo PRIVATE iodirect_client)
target_compile_options(smoke_demo PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bench_latency bench_latency.cpp)
target_link_libraries(bench_latency PRIVATE iodirect_client)
target_compile_options(bench_latency PRIVATE -Wall -Wextra -Wpedantic)

add_executable(gpu_sim_demo gpu_sim_demo.cpp)
target_link_libraries(gpu_sim_demo PRIVATE iodirect_client)
target_compile_options(gpu_sim_demo PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bench_gpu_sim bench_gpu_sim.cpp)
target_link_libraries(bench_gpu_sim PRIVATE iodirect_client)
target_compile_options(bench_gpu_sim PRIVATE -Wall -Wextra -Wpedantic)

add_executable(test_protocol test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE iodirect_client iodirect_server_lib)
target_compile_options(test_protocol PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME test_protocol COMMAND test_protocol)

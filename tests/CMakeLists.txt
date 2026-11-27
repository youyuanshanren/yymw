foreach(test_name
        test_descriptor
        test_refcount
        test_allocator
        test_fd_channel
        test_pool_header)
    add_executable(${test_name} ${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE yymw::yymw)
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# 全量构建链 yymw::yymw；YYMW_SHM_ONLY=ON 时只有 yymw::yymw_shm
set(YYMW_TEST_TARGET yymw::yymw)
if(NOT TARGET yymw::yymw)
    set(YYMW_TEST_TARGET yymw::yymw_shm)
endif()

set(YYMW_TEST_LIST
    test_descriptor
    test_refcount
    test_allocator
    test_pool_header)

# fd 通道用例依赖 AF_UNIX + SCM_RIGHTS，Windows 无此机制
if(NOT WIN32)
    list(APPEND YYMW_TEST_LIST test_fd_channel test_crash_reap)
else()
    # Windows 侧对应的数据面冒烟：命名映射 allocate/attach
    list(APPEND YYMW_TEST_LIST test_win32_shm)
endif()

foreach(test_name ${YYMW_TEST_LIST})
    add_executable(${test_name} ${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE ${YYMW_TEST_TARGET})
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

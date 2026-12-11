# =============================================================================
# yymw-router — 类 zenoh router 的中心节点进程（DESIGN §18 / ROADMAP OPT-05）。
# 就是一个开了全部中心能力的 yymw 节点：链接 PRIVATE yymw::yymw，零新协议栈。
# =============================================================================
add_executable(yymw-router main.cpp)
target_link_libraries(yymw-router PRIVATE yymw::yymw)

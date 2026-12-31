# =============================================================================
# yymw-router — 类 zenoh router 的中心节点进程（DESIGN §18 / ROADMAP OPT-05）。
# 就是一个开了全部中心能力的 yymw 节点：链接 PRIVATE yymw::yymw，零新协议栈。
# =============================================================================
add_executable(yymw-router main.cpp router_config.cpp)
target_link_libraries(yymw-router PRIVATE yymw::yymw)

# yypack/nlohmann 仅对 router 进程生效，不进入 libyymw 产物与安装头
target_include_directories(yymw-router PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/yypack/include)

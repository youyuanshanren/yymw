#include "yymw/rpc_server.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "yymw/middleware.h"

// 用法：
//   yymw_rpc_server [config.json]
//
// 不传配置文件时使用默认配置（zenoh 传输）。自定义传输后端通过
// Middleware / MiddlewareFactory 注入 IBackendManager 实现。
int main(int argc, char** argv)
{
    auto& mw = yymw::MiddlewareFactory::get_or_create("default");

    const bool ok = argc > 1 ? mw.initialize(std::string(argv[1]))
                             : mw.initialize(yymw::Config::create_default());
    if (!ok) {
        std::fprintf(stderr, "initialize failed\n");
        return 1;
    }

    auto server = mw.create_rpc_server(
        "demo/rpc", [](const std::string& request) { return std::string("echo:") + request; });
    if (!server) {
        std::fprintf(stderr, "create_rpc_server failed\n");
        return 1;
    }

    std::printf("rpc server ready (backend=%s)\n", mw.backend_name());
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

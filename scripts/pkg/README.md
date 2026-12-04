# yymw — 通信中间件（预编译包，自研 core 后端）

yymw 是跨进程通信中间件，本分支的传输后端为**完全自研的 core 网络层**，零第三方传输依赖（不链接 zenoh / nng，包内无 `3rdpart/`）。本工程只集成预编译产物，源码仓库位于 `/mnt/hdd_data/05-git/yymw`（`backend-selfbuilt` 分支）。

## 目录结构

```
3rd/yymw/
├── include/               yymw / yyshm 头文件（与库版本一致，见 MANIFEST.txt）
├── lib/
│   ├── linux-x64/         libyymw.a / libyymw.so
│   ├── android-arm64/     libyymw.a / libyymw.so
│   └── qnx-aarch64/       libyymw.a / libyymw.so
├── cmake/yymw/            find_package(yymw) 配置
├── USAGE.md               使用指南
└── MANIFEST.txt           产物来源 commit 与 sha256（更新产物必须刷新）
```

上层只面对 `yymw::yymw` 一个目标；自研 core 后端已完整编入 `libyymw.a`，无需随包携带第三方运行库。

## 使用（CMake）

```cmake
list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/3rd/yymw/cmake)
find_package(yymw REQUIRED)              # 或 add_subdirectory(3rd/yymw)
target_link_libraries(${tgt} PRIVATE yymw::yymw)
```

- 默认**静态链接** `libyymw.a`；`-DYYMW_USE_SHARED=ON` 切到 `libyymw.so`，此时需把 `YYMW_RUNTIME_LIBS` 列出的 .so 部署到可执行文件旁。
- C++ 接口：命名空间 `yymw::`（主库）/ `yyshm::`（共享内存层），头文件 `#include <yymw/middleware.h>`。

## 更新产物

在 yymw 源仓库执行（可指定 `--platform`，默认仅 linux-x64）：

```bash
scripts/package.sh --platform linux-x64 --platform android-arm64 --platform qnx-aarch64
```

产物写入 `dist/yymw`，再用 `temp_scripts/sync_yymw.sh` 增量同步到本目录。不要手工编辑 `MANIFEST.txt`：其中的来源 commit 与 sha256 由打包脚本生成。

# yymw — 通信中间件（预编译包）

yymw 是原 `zmw` 更名的跨进程通信中间件（zenoh 后端 + yyshm 共享内存层）。
本工程只集成**预编译产物**，源码仓库位于 `/mnt/hdd_data/05-git/yymw`。

## 目录结构

```
3rd/yymw/
├── include/               yymw / yyshm 头文件（与库版本一致，见 MANIFEST.txt）
├── lib/
│   ├── linux-x64/         libyymw.{a,so}
│   ├── android-arm64/     libyymw.{a,so}
│   └── qnx-aarch64/       libyymw.{a,so} + libzenohpico.so（仅 QNX 共享版运行时需）
├── cmake/yymw/            find_package(yymw) 配置
└── MANIFEST.txt           产物来源 commit 与 sha256（更新产物必须刷新）
```

上层只面对 `yymw::yymw` 一个目标，**不感知底层传输实现**：zenoh 库已预先
合并进各平台 `libyymw.a`（自包含），包内不再随附 `3rdpart/zenoh-cpp` 树。

## 使用（CMake）

```cmake
list(APPEND CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/3rd/yymw/cmake)
find_package(yymw REQUIRED)              # 或 add_subdirectory(3rd/yymw)
target_link_libraries(${tgt} PRIVATE yymw::yymw)
```

- 默认**静态链接** `libyymw.a`（与历史 zmw 用法一致）；`-DYYMW_USE_SHARED=ON` 切到
  `libyymw.so`，此时需把 `YYMW_RUNTIME_LIBS` 列出的 .so 部署到可执行文件旁。
- C++ 接口：命名空间 `yymw::`（主库）/ `yyshm::`（共享内存层），头文件
  `#include <yymw/middleware.h>`。
- linux/android 的 .so 已把 zenoh 静态链入，自包含；QNX 版 .so 运行期还需
  `libzenohpico.so`（已随包放在 `lib/qnx-aarch64/`，yymwConfig 自动处理）。

## 更新产物

在 yymw 源仓库分别为三平台执行（每平台两次 configure：SHARED ON/OFF）：

```bash
cmake -S . -B <dir> -DYYMW_BUILD_SHARED=<ON|OFF> -DCMAKE_POSITION_INDEPENDENT_CODE=ON ...
cmake --build <dir> --target yymw
```

然后拷贝 `include/` 与各 `output/lib/libyymw.*` 覆盖本目录，并重新把 zenoh 静态库
合并进各 `libyymw.a`（否则静态链入方会报 undefined symbol）：

```bash
# linux: zenoh-c/linux-x64/lib/libzenohc.a；android/qnx: 对应 zenoh-pico 的 .a
printf 'CREATE libyymw.a\nADDLIB <原 libyymw.a>\nADDLIB <zenoh 静态库>\nSAVE\nEND\n' | ar -M
```

最后刷新 `MANIFEST.txt`（含合并后 sha256）。

# 05 zenoh-cpp 后端编译指南（Linux / QNX / Android）

> 本文档整理 `zenoh-cpp` 在 Linux、QNX、Android 三个平台上的编译情况与方法，涵盖 C 后端（zenoh-pico）与 Rust 后端（zenoh-c）两条路线，并记录踩过的坑，包括 Rust 交叉编译的尝试。

调研日期：2026-11-16

> **路径说明**：本文写作时调研对象是前身 middleware 工程，文中 `middleware/3rdpart/zenoh-cpp` 指 middleware 仓库的集成副本；yymw 自带的集成树为 `yymw/3rdpart/zenoh-cpp`（目录布局一致：`zenoh-c/<plat>`、`zenoh-pico/<plat>`、`cmake/zenoh-cpp/` 包配置），yymw 的 CMake 通过 `ZENOH_CPP_ROOT`（默认 `3rdpart/zenoh-cpp`）引用。middleware 的 `MW_ZENOH_LINK_STATIC` 选项在 yymw 中对应 `ZENOH_CPP_PREFER_STATIC`（默认 ON，见 [`03-custom-and-build.md`](03-custom-and-build.md) §2.9）。

---

## 1. 总体架构：zenoh-cpp 的两个后端

`zenoh-cpp` 是 Zenoh 的 C++ 封装库（`include/zenoh/api/*.hxx`），不实现协议，而是通过**两个后端**接入 Zenoh 协议栈：

| 后端 | 底层实现 | 库产物 | 构建方式 | 语言/工具链 |
|------|----------|--------|----------|-------------|
| **zenohc** | `zenoh-c`（Rust 实现，cbindgen 生成 C 头） | `libzenohc.so` / `libzenohc.a` | CMake 驱动 cargo | Rust 工具链 + cbindgen |
| **zenohpico** | `zenoh-pico`（纯 C 实现，面向受限设备） | `libzenohpico.so` / `libzenohpico.a` | 纯 CMake | C 编译器（gcc/clang/qcc/NDK clang） |

**关键差异**：

- **zenohc 后端**：协议栈在 Rust 侧，`zenoh-c` 只是 C 绑定层。交叉编译需要 Rust 工具链 + 目标平台 linker，构建期 cbindgen 生成头文件。`Cargo.toml` 要求 `rust-version = 1.75.0`，工程内 `rust-toolchain.toml` 锁定 **1.97.1**。
- **zenohpico 后端**：协议栈全部是 C 代码，无 Rust 依赖，**交叉编译只需 C 工具链**，是资源受限/嵌入式目标的首选，也是本项目在 QNX、Android 上实际落地的方案。

**源码位置**：

- `zenoh-cpp/zenoh-c/`：Rust 后端（`CMakeLists.txt`、`Cross.toml`、`rust-toolchain.toml`、`cbindgen.toml`、`build.rs`）
- `zenoh-cpp/zenoh-pico/`：C 后端（`cmake/platforms/` 各平台 profile）
- `middleware/3rdpart/zenoh-cpp/`：中间件使用的集成副本（`zenoh-c/`、`zenoh-pico/` + `cmake/zenoh-cpp/` 包配置）

**中间件集成方式**（`middleware/CMakeLists.txt`）：

```cmake
option(MW_ZENOH_LINK_STATIC "Link zenoh libraries statically (default: ON)" ON)
set(ZENOH_CPP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zenoh-cpp")
list(APPEND CMAKE_PREFIX_PATH "${ZENOH_CPP_DIR}/cmake/zenoh-cpp")
set(ZENOH_BACKEND "" CACHE STRING "Backend selection: zenohc or zenohpico (default: auto-detect)")
find_package(zenoh-cpp REQUIRED)
```

- `MW_ZENOH_LINK_STATIC=ON`（默认）：业务静态链接 Zenoh 库，部署简单。
- `ZENOH_BACKEND=zenohc|zenohpico`：显式指定后端，留空则自动探测。

---

## 2. Linux 编译

### 2.1 zenoh-pico（C 后端）

**平台 profile**：`zenoh-pico/cmake/platforms/linux.cmake`，`ZP_PLATFORM_SYSTEM_LAYER=linux`、编译宏 `ZENOH_LINUX`，复用 `src/system/unix/` 系统层（system.c、network.c、raweth_unix.c、tcp_posix.c、udp_posix.c、tty_posix.c，按需附加 udp_multicast_posix.c）。

**构建方法**：

```bash
cmake -S zenoh-pico -B build-linux \
  -DZP_PLATFORM=linux \
  -DBUILD_SHARED_LIBS=ON \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF
cmake --build build-linux -j
```

**已产出**：

- `middleware/3rdpart/zenoh-cpp/zenoh-pico/linux-x64/lib/libzenohpico.so`（ELF64 x86-64）
- `middleware/3rdpart/zenoh-cpp/zenoh-pico/linux-x64/lib/libzenohpico.a`

**注意点**：系统层随机数使用 `getrandom()`（`system.c` 的 `ZENOH_LINUX` 分支），Linux 原生支持；`shm_open` 走 `/dev/shm`，可用。

### 2.2 zenoh-c（Rust 后端）

**构建方法**（CMake 驱动 cargo）：

```bash
cmake -S zenoh-c -B build-linux \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON
cmake --build build-linux -j
```

**CMake 关键开关**：

| 变量 | 作用 |
|------|------|
| `ZENOHC_CUSTOM_TARGET` | 指定 Rust 交叉编译 target（Linux 原生编译留空） |
| `ZENOHC_BUILD_WITH_SHARED_MEMORY` | 启用 `shared-memory` cargo feature |
| `BUILD_SHARED_LIBS` | `ON` 产出 cdylib `libzenohc.so`，同时生成 staticlib `libzenohc.a` |

**已产出**（集成副本）：

- `middleware/3rdpart/zenoh-cpp/zenoh-c/linux-x64/lib/libzenohc.so`、`libzenohc.a`（ELF64 x86-64）
- `middleware/3rdpart/zenoh-cpp/zenoh-c/linux-arm64/lib/libzenohc.so`、`libzenohc.a`（ELF64 AArch64）

> `linux-arm64` 即在 Linux 宿主上用 aarch64 交叉工具链（如 `aarch64-linux-gnu-gcc`）编译，Rust target 用 `aarch64-unknown-linux-gnu`，链接器在 `.cargo/config.toml` 或 `RUSTFLAGS` 中指定。

### 2.3 中间件 Linux 构建结果

| 构建目录 | 用途 | 产物 |
|----------|------|------|
| `middleware/build/` | 默认（动态后端） | `demo_mw_device_client`、`demo_mw_pub`、`demo_mw_rpc_client`、`demo_mw_rpc_server` |
| `middleware/build-clean/` | 干净重建 | 同上 |
| `middleware/build-static/` | 静态链接验证 | `demo_pub`、`demo_sub`、`demo_rpc_client`、`demo_rpc_server` |
| `middleware/build-verify/` | 链路验证 | `demo_verify_client`、`demo_verify_server`、`libzenohc.so` |

**坑（通用）**：`zenoh-c` 依赖 `zenoh` crate（git main，v1.10.2）。`Cargo.toml` 中注释了若干**版本降级钉子**：`hyper-util >=0.1.21` 需 edition 2024（Cargo 1.75 无法解析）、`thiserror` 2.0.21 需 Rust 1.77、`tokio-util` 0.7.20 需 Rust 1.85。**不要随意升级这些依赖**，否则与 rust-version 要求冲突。

---

## 3. QNX 编译（已验证通过，仅 zenoh-pico）

> QNX 上**只落地了 zenoh-pico（C 后端）**，未尝试 zenoh-c（Rust）：QNX 交叉编译 Rust 需要额外 target/linker 配置，成本高，pico 已满足需求。

### 3.1 工具链

- **QNX SDP 7.10**（`qnx710_hqx4560_es11`），编译器 `qcc -Vgcc_ntoaarch64le`（AArch64）。
- 编译前必须 `source qnxsdp-env.sh`，`qcc` 依赖 `QNX_HOST`/`QNX_TARGET` 环境变量。
- **坑**：直接把 `qcc` 交给 CMake 会因环境变量问题失败，采用 **qcc 包装脚本** `zenoh-cpp/zenoh-pico-build-qnx/qcc-wrapper.sh` 供 CMake 调用。

**工具链文件**：`zenoh-cpp/zenoh-pico-build-qnx/qnx-aarch64le-toolchain.cmake`

```cmake
# 要点
set(CMAKE_SYSTEM_NAME QNX)
set(CMAKE_C_COMPILER <QNX_HOST>/usr/bin/qcc)
set(CMAKE_C_FLAGS "-Vgcc_ntoaarch64le -D_QNX_SOURCE -D_QNX_ -D_QNX_710_")
set(CMAKE_SYSROOT <QNX_TARGET>/aarch64le)
```

### 3.2 平台 profile（新增）

新增 `zenoh-pico/cmake/platforms/qnx.cmake`（基于 posix_compatible，QNX 是 POSIX 兼容系统）：

- `ZP_PLATFORM_SYSTEM_LAYER=qnx`
- 编译宏 `ZENOH_QNX`
- 复用 unix 系统层源码（system.c、network.c、raweth_unix.c、tcp_posix.c、udp_posix.c、tty_posix.c，按需 udp_multicast_posix.c）
- QNX 的 pthread 已合并进 libc，由 qcc 默认链接，`CHECK_THREADS=OFF`（无需 `find_package(Threads)`）

### 3.3 构建命令

```bash
# 动态库
cmake -S zenoh-pico -B zenoh-pico-build-qnx/build \
  -DCMAKE_TOOLCHAIN_FILE=<...>/qnx-aarch64le-toolchain.cmake \
  -DZP_PLATFORM=qnx \
  -DBUILD_SHARED_LIBS=ON \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF
cmake --build zenoh-pico-build-qnx/build -j

# 静态库（另建目录）
cmake -S zenoh-pico -B zenoh-pico-build-qnx/build-static \
  -DCMAKE_TOOLCHAIN_FILE=<...>/qnx-aarch64le-toolchain.cmake \
  -DZP_PLATFORM=qnx -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF
cmake --build zenoh-pico-build-qnx/build-static -j
```

### 3.4 产物（已验证）

| 产物 | 类型 | 说明 |
|------|------|------|
| `zenoh-pico-build-qnx/build/lib/libzenohpico.so` | ELF64 AArch64 动态库 | 依赖 QNX `libc.so.5`、`libgcc_s.so.1` |
| `zenoh-pico-build-qnx/build-static/lib/libzenohpico.a` | ELF64 ARM 静态库 | 成员为 AArch64 relocatable 对象 |

### 3.5 QNX 踩坑清单（源码修改明细）

zenoh-pico 相对上游的改动：6 个文件修改 + 1 个新增平台文件。

**坑 1：`-pipe` 与 QNX 的 cc1 不兼容**

`CMakeLists.txt` RELEASE 默认对 UNIX 加 `-pipe`，但 QNX 的 gcc 驱动 `qcc` 会把 `-pipe` 透传给 `cc1`，`cc1` 不认识该选项直接报错。

修复：为 QNX 分支去掉 `-pipe`：

```cmake
if(CMAKE_SYSTEM_NAME MATCHES "QNX")
  add_compile_options(-O3)
else()
  add_compile_options(-pipe -O3)
endif()
```

**坑 2：QNX 头文件不间接包含 `sys/socket.h`**

QNX 的 `netinet/in.h`、`netdb.h` 等**不会**间接引入 `sys/socket.h`，导致 `SO_RCVTIMEO`、`SO_KEEPALIVE`、`SO_LINGER`、`struct linger`、`SHUT_RDWR`、`recv`、`send`、`shutdown` 等符号未声明，编译报错。

修复：显式加 `#include <sys/socket.h>`：

- `src/link/transport/tcp/tcp_posix.c`
- `src/link/transport/udp/udp_multicast_posix.c`
- `src/system/unix/network.c`

（`udp_posix.c` 原本已包含，无需改。）

**坑 3：平台头选择遗漏 QNX**

`include/zenoh-pico/system/common/platform.h` 中 `ZP_PLATFORM_SOCKET_POSIX` 宏判定条件、`unix.h` 包含条件都只列了 `ZENOH_LINUX/ZENOH_MACOS/ZENOH_BSD`。若不追加 `|| defined(ZENOH_QNX)`，QNX 会落入 void.h，`_z_sys_net_socket_t` 未定义。

修复：两处条件均追加 `|| defined(ZENOH_QNX)`。

**坑 4：QNX 无 `getrandom()` / `sys/random.h`**

`src/system/unix/system.c` 的 `ZENOH_LINUX` 分支用 `getrandom()`，QNX 没有该接口。

修复：新增 `#if defined(ZENOH_QNX)` 分支，从 `/dev/urandom` 读随机字节（不可用时退化为 stdlib `random()`），覆盖 `z_random_u8/u16/u32/u64` 与 `z_random_fill`。

---

## 4. Android 编译

### 4.1 zenoh-pico（C 后端，已验证通过）

**思路**：Android（bionic）是 POSIX 兼容系统，**直接复用 Linux 平台 profile**（`ZP_PLATFORM=linux`），编译宏 `ZENOH_LINUX` + NDK 自带的 `-DANDROID`，系统层全部走 `src/system/unix/`。不需要新增 Android 专用 profile。

**工具链**：Android NDK **r27d**，`<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin/clang`，通过 CMake `android.toolchain.cmake` 接入。

**构建命令**：

```bash
cmake -S <zenoh-pico源码> -B <out_arm64> \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DZP_PLATFORM=linux \
  -DBUILD_SHARED_LIBS=ON \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF
cmake --build <out_arm64> -j
```

**实际编译命令实录**（compile_commands.json）：

```
/home/wangyongliang/android/ndk/android-ndk-r27d/toolchains/llvm/prebuilt/linux-x86_64/bin/clang \
  --target=aarch64-none-linux-android28 \
  --sysroot=<ndk>/toolchains/llvm/prebuilt/linux-x86_64/sysroot \
  -DZENOH_COMPILER_CLANG -DZENOH_C_STANDARD=11 -DZENOH_LINUX \
  -DZ_BUILD_LOG=0 -DZ_TEST_HOOKS=1 -Dzenohpico_shared_EXPORTS \
  -DANDROID -fdata-sections -ffunction-sections -funwind-tables \
  -fstack-protector-strong -no-canonical-prefixes -D_FORTIFY_SOURCE=2 \
  -O3 -DNDEBUG -std=gnu11 -fPIC -pipe -O3 -pthread
```

**产物**：`middleware/build/android_src/out_arm64/lib/libzenohpico.so`（aarch64 ELF 动态库）。

**NDK 工具链验证（sanity check）**：`middleware/build/t_ndk/` 用最小 C++ 程序（`printf("ndk-ok")`）交叉编译出 `t_arm64`，确认为 `ELF 64-bit LSB pie executable, ARM aarch64, interpreter /system/bin/linker64`——证明 NDK 链路可用，之后才在其上构建 zenoh-pico。

**Android（pico）注意点**：

- 复用 Linux 平台时 `ZENOH_LINUX` 宏生效，`system.c` 走 `getrandom()` 分支——NDK r27d 的 bionic **支持 `getrandom()`**，可正常编译运行。
- 若 NDK 版本过老没有 `getrandom()`，会编译失败，需回退到 QNX 式的 `/dev/urandom` 分支（建议在 `system.c` 中做条件兼容）。

### 4.2 zenoh-c（Rust 后端）——尝试记录（未产出最终库）

**尝试现场**：`zenoh-c/out_arm64/`。CMake 配置成功，cargo 构建进行到依赖阶段后中断/失败，**未产出 `libzenohc.so/.a`**。

**CMake 配置（已生效）**：

```cmake
ZENOHC_CUSTOM_TARGET:STRING=aarch64-linux-android
ZENOHC_BUILD_WITH_SHARED_MEMORY:BOOL=TRUE
BUILD_SHARED_LIBS:BOOL=TRUE
CMAKE_BUILD_TYPE:STRING=Release
```

**实际执行的 cargo 命令**（CMake 生成的 build.make 实录）：

```
cargo build --release \
  --manifest-path=<...>/out_arm64/release/Cargo.toml \
  --features=shared-memory \
  --target=aarch64-linux-android
```

**Rust 工具链**：`rust-toolchain.toml` 锁定 **1.97.1**。

**依赖编译情况**：`out_arm64/release/target/aarch64-linux-android/release/` 下有完整依赖编译痕迹（fingerprint/deps 可见 `zenoh-shm`、`zenoh-config`、`quinn-proto`、`serde_with`、`ahash` 等已编译），但**最终 `zenoh-c` 本体（`libzenohc.so/.a`）没有生成**——`.fingerprint/zenoh-c-*/` 目录存在但为空，说明在编译/链接最终 crate 阶段中断或失败。

**未产出的疑似原因与风险点**：

1. **linker 未正确配置**：`.cargo/config.toml` 中只有 musl target 的 rustflags（`-Ctarget-feature=-crt-static`），**没有**为 `aarch64-linux-android` 配置 NDK linker（`aarch64-linux-android<api>-clang`）。Android 目标必须通过 `[target.aarch64-linux-android] linker=...` 或 `RUSTFLAGS="-C linker=<ndk>/.../aarch64-linux-android28-clang"` 指定 NDK 的 clang，否则链接器缺失/不匹配会失败。
2. **共享内存特性的平台适配**：Android **没有 `/dev/shm`**。`--features=shared-memory` 依赖 `zenoh-shm` crate：
   - 需启用 `shm_external_lockfile`（bsd 模式，锁文件放到 `temp_dir` 而非 `/dev/shm`）；
   - `advisory-lock 0.3.0`（基于 fcntl 记录锁）在 Android/bionic 上的兼容性需实测验证；
   - `nix 0.29.0` 的 `shm_open/mmap/ftruncate` 在 bionic 上可用，但 `shm_open` 实际映射 `/dev/ashmem`，**受 SELinux 策略影响**，运行期可能被拒绝。
3. **Rust target 支持**：`aarch64-linux-android` 是官方 target，但交叉编译还需 NDK 的 sysroot 与 `clang` 作 linker，纯 `rustup target add` 不够。

**结论**：Rust 后端在 Android 上的交叉编译**配置复杂、运行期风险高**（尤其 shared-memory 在 Android 的适配），本项目在 Android 上**没有继续走 zenoh-c 路线**，改用纯 C 的 zenoh-pico（见 4.1），规避了 Rust 工具链与 Android SHM 适配的所有坑。

---

## 5. Rust 编译相关总结

### 5.1 zenoh-c 的 Rust 构建模型

- `zenoh-c` = Rust 协议栈（`zenoh` crate v1.10.2，git main）+ cbindgen 生成 C 头。
- `Cargo.toml` 关键特性：`shared-memory`、`unstable`、`auth_pubkey`、`auth_usrpwd`、`transport_*`（tcp/udp/tls/ws/quic/...）、`stats`。默认特性集包含多数传输。
- release profile：`panic="abort"`、`lto="fat"`、`codegen-units=1`、`opt-level=3`（追求体积/性能，编译慢）。
- 构建由 CMake 驱动：`CMakeLists.txt` 中 `cargo_flags` 追加 `--target=${ZENOHC_CUSTOM_TARGET}`（仅在非空时）。

### 5.2 Rust 交叉编译要点

- **Linux 交叉（aarch64）**：Rust target `aarch64-unknown-linux-gnu`，linker 用 `aarch64-linux-gnu-gcc/cc`。
- **Android（arm64）**：Rust target `aarch64-linux-android`，linker 必须用 NDK 的 `aarch64-linux-android<api>-clang`（r27d 位于 `toolchains/llvm/prebuilt/linux-x86_64/bin/`）。
- **musl 静态**：`.cargo/config.toml` 为 `x86_64/aarch64-unknown-linux-musl` 配置 `-Ctarget-feature=-crt-static`（去掉静态 CRT 标志，用于 musl 目标）。

### 5.3 Rust 侧踩过的坑

1. **依赖版本与 Rust 版本强耦合**：`zenoh-c` 声明 `rust-version=1.75.0`，但仓库用 1.97.1 构建；`hyper-util`/`thiserror`/`tokio-util` 的新版本要求更高 Rust，`Cargo.toml` 中已注释的降级钉子不能随意删除。
2. **Android 目标缺 linker 配置**：`.cargo/config.toml` 未覆盖 `aarch64-linux-android`，导致 cargo 无法链接（本次尝试未产出最终库的直接配置缺陷）。
3. **shared-memory 特性的平台差异**：`zenoh-shm` 依赖 `/dev/shm` + fcntl 锁，在 Android 上无原生支持，需 `shm_external_lockfile` 特性并实测 SELinux 影响。
4. **LTO fat + panic=abort 的构建耗时**：release profile 对大型依赖树编译时间显著增加，交叉编译时尤甚。

---

## 6. 平台方案总结

| 平台 | 后端 | 状态 | 工具链 | 关键产物 |
|------|------|------|--------|----------|
| Linux (x64/arm64) | zenoh-pico | 已验证 | gcc/clang | `libzenohpico.so/.a` |
| Linux (x64/arm64) | zenoh-c | 已验证 | Rust 1.97.1 + cargo | `libzenohc.so/.a` |
| QNX (aarch64le) | zenoh-pico | 已验证 | qcc -Vgcc_ntoaarch64le | `libzenohpico.so/.a` |
| Android (arm64) | zenoh-pico | 已验证 | NDK r27d clang | `libzenohpico.so` |
| Android (arm64) | zenoh-pico 静态库 | 已验证（2026-11-27，见 §7） | NDK r27d clang | `libzenohpico.a` |
| Android (arm64) | zenoh-c | **尝试未成功** | Rust + NDK（linker 未配） | 无最终产物 |

**选型建议**：

- 嵌入式/受限平台（QNX、Android、RTOS）：**优先 zenoh-pico**，纯 C、交叉编译简单、无运行期 SHM 风险。
- 桌面/服务端（Linux）：两个后端均可；需要完整特性（如多传输、TLS、stats）且不排斥 Rust 运行时时选 zenoh-c，需要最小依赖、纯 C 环境时选 zenoh-pico。
- Android 上**不推荐 zenoh-c**：Rust 交叉编译链路长，且 shared-memory 特性与 Android 的 `/dev/ashmem`/SELinux 存在适配风险。

---

## 7. Android arm64 静态库补编（2026-11-27 实测）

yymw 默认 `ZENOH_CPP_PREFER_STATIC=ON`（见 [`03-custom-and-build.md`](03-custom-and-build.md) §2.9），`3rdpart/zenoh-cpp/zenoh-pico/android-arm64/` 此前只有 `libzenohpico.so`，需要补编静态库 `libzenohpico.a` 并放入预编译树。以下为本次实测步骤。

### 7.1 源码

- zenoh-cpp 仓库：`/mnt/hdd_data/05-git/zenoh-cpp`（`release/1.10.2` 合入 main，`zenoh-pico` submodule 指向 **0bedc5a1**）。
- pico 源码路径：`/mnt/hdd_data/05-git/zenoh-cpp/zenoh-pico`。

### 7.2 CMake 配置参数

沿用 §4.1 动态库验证过的思路：**强制 `ZP_PLATFORM=linux`**——zenoh-pico 的平台检测不识别 Android，必须走 posix/linux 系统层（`ZENOH_LINUX` 宏 + NDK 的 `-DANDROID`）。

```bash
ZP=/mnt/hdd_data/05-git/zenoh-cpp/zenoh-pico
NDK=/path/to/android-ndk-r27d   # 本机为 ~/android/ndk/android-ndk-r27d

cmake -S $ZP -B $ZP-build-android-a \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DZP_PLATFORM=linux \
  -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF \
  -DZ_FEATURE_UNSTABLE_API=0 \
  -DZ_FEATURE_CONNECTIVITY=0 \
  -DZ_FEATURE_ADVANCED_PUBLICATION=0 \
  -DZ_FEATURE_ADVANCED_SUBSCRIPTION=0 \
  -DZ_FEATURE_RAWETH_TRANSPORT=0 \
  -DZ_FEATURE_LINK_TLS=0 \
  -DZ_FEATURE_MULTI_THREAD=1 \
  -DZ_FEATURE_PUBLICATION=1 \
  -DZ_FEATURE_SUBSCRIPTION=1 \
  -DZ_FEATURE_QUERY=1 \
  -DZ_FEATURE_QUERYABLE=1 \
  -DZ_FEATURE_LIVELINESS=1 \
  -DZ_FEATURE_INTEREST=1 \
  -DZ_FEATURE_BATCHING=1 \
  -DZ_FEATURE_MULTICAST_DECLARATIONS=1
cmake --build $ZP-build-android-a -j
```

`Z_FEATURE_*` 的取值**必须与预编译树一致**（`3rdpart/zenoh-cpp/zenoh-pico/android-arm64/include/zenoh-pico/config.h`）：上表即当前预编译树的实际取值（`UNSTABLE_API=0`、`CONNECTIVITY=0`、`ADVANCED_PUB/SUB=0`、`RAWETH=0`、`LINK_TLS=0`、`MULTI_THREAD/PUBLICATION/SUBSCRIPTION/QUERY/QUERYABLE/LIVELINESS/INTEREST/BATCHING/MULTICAST_DECLARATIONS=1`；`SCOUTING/LINK_UDP_MULTICAST/MULTICAST_TRANSPORT=1` 用于组播发现，见 [`04-multicast-discovery.md`](04-multicast-discovery.md)）。特性不一致会导致描述符/能力通告语义错位或链接期符号缺失。

### 7.3 必须打的源码补丁：bionic 无 `pthread_cancel`

`src/system/unix/system.c` 的 `_z_task_cancel` 直接调 `pthread_cancel`，而 **bionic 不提供 `pthread_cancel`**，Android 目标下编译报 undeclared/链接失败。补丁：`__ANDROID__` 下改为 no-op：

```c
z_result_t _z_task_cancel(_z_task_t *task) {
#if defined(__ANDROID__)
    // bionic 无 pthread_cancel；库内部无调用点，no-op 安全
    (void)task;
    return _Z_RES_OK;
#else
    return _Z_CHECK_SYS_ERR(pthread_cancel(*task));
#endif
}
```

安全性依据：全库检索 `_z_task_cancel` 在 unix 平台源码内**没有任何调用点**（仅平台头声明与各平台实现），no-op 不会改变库行为。

### 7.4 特性配置一致性校验

编译完成后（或编译前）用 config.h 对比预编译树，确认特性取值一致：

```bash
grep "^#define Z_FEATURE" $ZP-build-android-a/include/zenoh-pico/config.h
grep "^#define Z_FEATURE" \
  <yymw>/3rdpart/zenoh-cpp/zenoh-pico/android-arm64/include/zenoh-pico/config.h
```

两边 diff 应为空（注意 `Z_FEATURE_UNSTABLE_API` 在预编译树中是 `/* #undef */` 形态，等价于 0）。

### 7.5 产物落位与效果

```bash
cp $ZP-build-android-a/libzenohpico.a \
   <yymw>/3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/
```

- 2026-11-27 已就位：`3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/libzenohpico.a`（约 6.2 MB，AArch64 relocatable）。
- 效果：`ZENOH_CPP_PREFER_STATIC=ON`（默认）下 `zenohpicoConfig.cmake` 自动选中静态库，`libyymw.so` 的 `DT_NEEDED` 不再包含 `libzenohpico.so`，设备端部署少推一个文件（推送清单见 [`03-custom-and-build.md`](03-custom-and-build.md) §2.4）。

---

## 8. zenoh-pico 源码模式（子模块随工具链现编）

§2–§7 讲的是"先手工编 pico、再把产物塞进 `3rdpart/zenoh-cpp/zenoh-pico/<plat>/` 预编译树"。换工具链时这一步容易版本漂移，因此仓库额外引入了 **zenoh-pico git 子模块**，用一个开关直接从源码现编：

- 子模块：`3rdpart/zenoh-pico-src` → `eclipse-zenoh/zenoh-pico`，钉在 **`1.10.1-15-g0bedc5a1`**（与现有预编译库同一份源码）。
- 平台补丁：上游 pico 缺两处目标平台支持，仓库把改动收在 `3rdpart/zenoh-pico-src-patches/`，配置期**幂等**地施加：
  - `android-support.patch`：bionic 无 `pthread_cancel`，`_z_task_cancel` 在 `__ANDROID__` 下改 no-op（见 §7.3）；
  - `qnx-support.patch` + `overlay/cmake/platforms/qnx.cmake`：上游无 qnx profile（`ZENOH_QNX`，见 §3）。
- 补丁施加在 **build 树内的源码副本**（`${BUILD}/_zenoh-pico-src`），子模块工作区始终保持干净，QNX / Android 可同一份子模块交替构建、互不污染。
- C++ 封装头仍取 `3rdpart/zenoh-cpp/include/zenoh/*.hxx`（header-only，不参与编译）。

### 8.1 用法

```bash
# 一键脚本（推荐，自动 init 子模块 + 选 profile + 打补丁）：
./scripts/build_pico_src.sh linux          # 本机 x64（默认）
./scripts/build_pico_src.sh android        # Android arm64（需 NDK，见 ANDROID_NDK）
./scripts/build_pico_src.sh qnx            # QNX aarch64（需 SDP 环境）
./scripts/build_pico_src.sh <target> clean # 清 build 目录全量重编

# 等价的裸 CMake 命令：
git submodule update --init 3rdpart/zenoh-pico-src
cmake -S . -B build-pico -DYYMW_BACKEND=zenohpico -DYYMW_ZENOH_PICO_FROM_SOURCE=ON
cmake --build build-pico -j
```

- 脚本可覆盖的环境变量：`BUILD_TYPE`、`YYMW_ZENOH_LINK`(static/shared)、`ANDROID_NDK`、`ANDROID_ABI`、`ANDROID_PLATFORM`、`HQX_TOOLCHAIN_PATH`（详见脚本头注释）。

- `YYMW_ZENOH_PICO_FROM_SOURCE` 默认 **OFF**：不设置时完全走原预编译树，CI / 新人 clone 行为不变。
- 仅对 `YYMW_BACKEND=zenohpico` 生效；**zenoh-c（Rust 原生 SHM）不参与源码模式**——本项目的共享内存引用计数已由 `yyshm` 自研实现，Rust 后端无额外收益，仍用预编译即可。
- profile 自动选择：QNX→`qnx`，Linux / Android→`linux`（Android bionic 复用 unix 系统层，见 §4）。
- 静态/动态跟随 `ZENOH_CPP_PREFER_STATIC`；静态模式下自动给 pico 打开 `-fPIC`（`libyymw` 是 SHARED，非 PIC 静态库链接会报 `R_X86_64_PC32` relocation）。

### 8.2 实现接线

`cmake/zenohPicoFromSource.cmake` 先把 pico 源码必要条目（`CMakeLists.txt/version.txt/include/src/cmake/...`）`file(COPY)` 到 build 树副本，用标准 `patch -p1 --forward` 按平台打补丁，再 `add_subdirectory` 该副本，最后把产物包装成下游既有目标名 `zenoh-cpp::zenohpico`（`target_link_libraries(zenohpico::lib)` + `ZENOHCXX_ZENOHPICO` + C++ 头 include）。因此 `src/CMakeLists.txt` 无需感知源码/预编译的区别。

> 用 `patch` 而非 `git apply`：副本位于外层仓库的 build 树内，`git apply` 会把非本仓库跟踪的文件判为 *Skipped* 而不生效。

### 8.3 子模块升版注意

改 `3rdpart/zenoh-pico-src` 指向的 commit 时：
1. 确认 `include/zenoh/*.hxx`（zenoh-cpp 版本）与 pico API 兼容；
2. 删掉旧 build 目录后重跑脚本，核对两个补丁是否仍能干净应用（脚本会校验返回码）。补丁基于副本、不动子模块本体，失败时直接 `rm -rf build-picosrc-*` 重来即可；若上游改了 `_z_task_cancel` / platform profile，需同步更新 `3rdpart/zenoh-pico-src-patches/` 下对应补丁。

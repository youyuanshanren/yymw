# 06 Windows / MSVC 兼容性测试报告

测试日期：2026-11-27
测试对象：`yymw`（跨平台通信中间件 + yyshm 共享内存层），仓库当前 HEAD
测试方式：本地副本 `C:\Users\wangyonglianghs\AppData\Local\Temp\yymw-win` 上构建与运行

> 本文记录 Windows 支持从"不可用"到"可构建、可运行、有测试覆盖"的完整过程：
> §1–§5 是首轮摸底测试（发现 P0/P1/P2 问题时的原始报告），§6 是修复实施记录，
> §7 是修复后代码审核仍遗留的问题清单。

---

## 1. 环境

| 项 | 值 |
| --- | --- |
| OS | Windows 10 (10.0.19045)，win32 |
| 编译器 | MSVC 19.43.34810.0（VS2022 Community，工具集 14.43.34808） |
| CMake | 3.30.5（`C:\App\Qt\Tools\CMake_64`） |
| Ninja | `C:\App\Qt\Tools\Ninja\ninja.exe` |
| Windows SDK | 10.0.22621.0 |
| Qt | `C:\App\Qt`（6.11.2 msvc2022_64 / 6.5.3 msvc2019_64）— 仅提供工具链，**本库不依赖 Qt** |

> 环境备注：本机 `HTTPS_PROXY` 与 `https_proxy` 同时存在，会让 MSBuild/DevShell 的 .NET Hashtable 抛 "已添加项" 异常；测试前已清空代理变量（`scripts/build_win.bat` 已内置清理）。另：沙箱会清除 `CMakeCache.txt`，故构建统一加 `-DCMAKE_SUPPRESS_REGENERATION=ON` 规避，属本机环境问题，用户本机不需要。

---

## 2. 测试矩阵与结论（首轮摸底）

| # | 测试项 | 方式 | 结果 |
| --- | --- | --- | --- |
| 1 | CMake 配置（默认 zenohc 全量） | `cmake -G Ninja` | ❌ 失败：无 `win-x64` 预编译后端 |
| 2 | CMake 配置（`YYMW_SHM_ONLY=ON`） | 同上 | ✅ 通过 |
| 3 | SHM 静态库编译（**不加** `/utf-8`） | `ninja` | ❌ 失败：100+ 语法错误（根因为编码，见 §3.1） |
| 4 | SHM 静态库编译（加 `/utf-8`） | `ninja` | ✅ 产出 `yymw_shm.lib`，0 error |
| 5 | 中间件层 + zenoh 后端 16 个 TU 编译 | `cl /c`（借用 linux-x64 zenoh 头） | ✅ 16/16 通过，0 error |
| 6 | `yyshm` 13 个头 + `yymw` 12 个公共头 包含检查 | `cl /c` | ✅ 通过 |
| 7 | `test_descriptor` | 运行 | ✅ PASS |
| 8 | `test_pool_header` | 运行 | ✅ PASS |
| 9 | `test_refcount` / `test_allocator` | 编译 | ❌ `std::aligned_alloc` 在 MSVC 不存在 |
| 10 | `test_fd_channel` | — | N/A：AF_UNIX + SCM_RIGHTS，POSIX 专属 |
| 11 | 运行时能力探测（`Registry::bootstrap`） | 运行探针 | ⚠️ 返回 `true` 但**注册 0 个协议** |
| 12 | `SHM_ONLY=ON` + `BUILD_TESTS=ON` | `cmake` | ❌ Generate 失败：`yymw::yymw` 目标不存在 |

**首轮判定：开箱即用的 Windows 支持 = 不可用（构建即断）；代码层可移植性 = 良好（仅需 `/utf-8` 与少量测试代码修补）。**

---

## 3. 关键证据

### 3.1 P0：UTF-8 源码 + MSVC 默认代码页 → 全量语法错误

不加 `/utf-8` 时的首错（连带 100+ 错误）：

```
include/yyshm/protocol.h(51): error C2838: "ZenohNative": 成员声明中的限定名称非法
include/yyshm/protocol.h(53): error C2838: "Dmabuf": 成员声明中的限定名称非法
include/yyshm/envelope.h(31): error C2838: "Release": 成员声明中的限定名称非法
include/yyshm/descriptor.h(86): error C2059: 语法错误:"{"
```

根因：源文件是无 BOM 的 UTF-8、注释里大量中文；MSVC 在中文 Windows 上按 CP936 解码，部分汉字的尾字节会吞掉后续换行，导致 `ZenohNative = 6,` 这类下一行 token 被并进上一行注释。**加 `/utf-8` 后同一批文件全部编译通过**，与代码逻辑无关。

### 3.2 P0：Windows 无 zenoh 预编译后端

```
-- zenoh-cpp: detected platform=win, arch=x64
CMake Error at 3rdpart/zenoh-cpp/cmake/zenoh-cpp/zenoh-cppConfig.cmake:114 (message):
  zenoh-cpp: no backend found for platform 'win-x64'.
  Tried backends: zenohc;zenohpico
  ...\3rdpart\zenoh-cpp\zenoh-c\win-x64\
  ...\3rdpart\zenoh-cpp\zenoh-pico\win-x64\
```

仓库 `3rdpart/zenoh-cpp/` 只有 `linux-x64 / android-arm64 / qnx-aarch64`；`zenoh-cppConfig.cmake` 已把 Windows 映射到 `win-x64`，因此全量构建在 find_package 阶段即失败。

### 3.3 P1：Windows 无任何 SHM provider，且 bootstrap 静默成功

首轮测试时 `src/shm/common/registry.cpp` 的 `bootstrap()` 用平台宏排除了 Posix（`!_WIN32`）、dmabuf（`!_WIN32`）、ashmem（`__ANDROID__`）、QNX 分支，Windows 落到"所有分支都不执行、`ok` 仍为 `true`"。探针实测：

```
bootstrap ok = true
err = ''
protocol count = 0
supports(Posix) = 0
```

即：Windows 上库能编能链，但数据面零拷贝能力为 0，且调用方无法通过返回值发现问题。

### 3.4 P2：测试代码与 CMake 组合缺陷

```
tests/test_refcount.cpp(24): error C2039: "aligned_alloc": 不是 "std" 的成员
tests/test_allocator.cpp(25): error C2039: "aligned_alloc": 不是 "std" 的成员
```

`SHM_ONLY=ON` 时 `src/CMakeLists.txt` 提前 `return()`，只留 `yymw_shm` 目标；`tests/CMakeLists.txt` 固定链接 `yymw::yymw` → Generate 阶段报 "the target was not found"。

---

## 4. 修复建议（首轮评审，按优先级）

**P0-1 全局 UTF-8（必做，1 行）** — 顶层 `CMakeLists.txt`（`project()` 之后）：

```cmake
if(MSVC)
    add_compile_options(/utf-8)
endif()
```

**P0-2 zenoh 后端二选一**
- 补 `3rdpart/zenoh-cpp/zenoh-c/win-x64/`（含 `lib/cmake/zenohc`）与 `zenoh-pico/win-x64/`；
- 或允许 `-DZENOH_CPP_ROOT=<自备 Windows zenoh>`；
- 若短期不支持，建议在 `CMakeLists.txt` 对 `WIN32` 明确 `FATAL_ERROR`，别让用户走到晦涩的 find_package 报错。

**P1 补 Windows SHM provider（若要真支持）**
新增 `src/shm/windows/win_shm.cpp`：`CreateFileMapping` + `MapViewOfFile` 做段映射，跨进程按名字 attach（不传句柄）；同时需要
- `include/yyshm/protocol.h` 增枚举值（注意 ABI/描述符兼容）、`platform_factories.h` 增工厂声明、
- `registry.cpp` 加 `#if defined(_WIN32)` 注册分支。

**P1 bootstrap 语义修正** — `registry.cpp` 末尾：

```cpp
if ( providers_.empty() ) {
    if ( err ) { *err = "no shm provider available on this platform"; }
    return false;
}
```

**P2 测试代码** — `tests/test_refcount.cpp`、`tests/test_allocator.cpp`：

```cpp
#if defined(_MSC_VER)
    void* mem = _aligned_malloc( kSize, 64 );   // 释放用 _aligned_free
#else
    void* mem = std::aligned_alloc( 64, kSize );
#endif
```
更干净的跨平台写法：`::operator new( kSize, std::align_val_t{ 64 } )`。

**P2 CMake 组合** — `SHM_ONLY` 分支里补 `add_library(yymw::yymw ALIAS yymw_shm)`，或在 `tests/CMakeLists.txt` 按 `YYMW_SHM_ONLY` 切换链接目标，并跳过 `test_fd_channel`。

---

## 5. 首轮结论

1. **代码质量层面**：yymw 的 C++ 代码对 MSVC 友好——中间件 8 个 TU + zenoh 后端 8 个 TU + SHM 公共层全部零错误通过（补齐 `/utf-8` 后），POSIX 依赖已被 `_WIN32` 宏正确隔离。
2. **构建层面**：首轮 Windows 开箱不可构建，两个硬阻断——缺 `win-x64` zenoh 预编译、缺 MSVC 的 UTF-8 编译选项。
3. **运行层面**：首轮 Windows 无任何 shm 实现，中间件只能退化到 zenoh 普通消息通道，零拷贝能力为 0；且 `bootstrap()` 会静默成功，属隐藏坑。
4. **与设计定位**：首轮测试时 `docs/01-architecture.md` 的目标平台是 Linux / QNX / Android（Windows 是前身 libmw 的平台）。该结论已过时——Windows 支持随后按 §6 落地，Windows 现为正式支持平台（shm 层已验证；zenoh 全量待 `win-x64` 预编译）。

---

## 附 A：首轮复现命令（本机）

```bash
# 1. SHM 层（可编译）
cmake -S . -B build-win -G Ninja -DYYMW_SHM_ONLY=ON -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_FLAGS=/utf-8
ninja -C build-win

# 2. 全量（当时预期失败：win-x64 缺失；现在改为配置期 FATAL_ERROR 提示）
cmake -S . -B build-full -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=/utf-8
```

---

## 6. 修复实施（2026-11-27）

上表问题已按 P0/P1/P2 全部落地，Windows 侧现在是**可构建、可运行、有测试覆盖**的状态。

### 6.1 新增平台抽象

| 文件 | 变更 |
| --- | --- |
| `include/yymw/platform.h`（新增） | 唯一平台判断入口：`YYMW_PLATFORM_WINDOWS/LINUX/ANDROID/QNX/APPLE`、派生 `YYMW_PLATFORM_POSIX`、`YYMW_PLATFORM_NAME`、`YYMW_SHM_PLATFORM_NAME` |
| `include/yymw/export.h` | 改用 `YYMW_PLATFORM_WINDOWS`；新增 `YYMW_STATIC_LIB` 静态库免 `declspec` |
| `include/yyshm/protocol.h` | 新增 `Protocol::Win32 = 8` + `protocol_name()` 返回 `"win32"`；新增 `default_platform_protocol()` |
| `src/shm/common/platform_factories.h` | 按平台声明工厂：Windows→win32、QNX→qnx、其它→posix；dmabuf 仅在非 Windows/非 QNX |
| `src/shm/common/registry.cpp` | 平台宏替换 `__QNX__/__ANDROID__/_WIN32` 裸判断；新增 Windows 注册分支；`providers_` 为空时返回 false 并给出 err |
| `src/backend/zenoh/zenoh_shm_strategy.cpp` | 识别 `"win32"` 配置名；平台默认协议统一走 `default_platform_protocol()` |

### 6.2 新增 Win32 共享内存实现

`src/shm/windows/win_shm.cpp`（约 500 行），语义对齐 `posix_shm.cpp`：

- 创建：`CreateFileMappingA(INVALID_HANDLE_VALUE, ..., "Local\\yymw_<pid>_<n>")` + `MapViewOfFile`
- 附加：`OpenFileMappingA` 按名字打开（无 fd 传递，`supports_fd_passing() == false`）
- 段头 / 引用计数 / 延迟回收复用 `yyshm` 公共实现；最后持有者关闭句柄即等价 `shm_unlink`
- 命名空间限制（`Local\` 仅同会话可见）已在文件头注明

### 6.3 编译脚本

| 文件 | 变更 |
| --- | --- |
| `cmake/yymwOptions.cmake` | Windows 分支强制 `YYMW_SHM_WIN32=ON`、POSIX/FD/Native 全关；新增 `YYMW_HAS_WIN32_SHM`；MSVC 统一注入 `/utf-8 /permissive- /Zc:__cplusplus /Zc:preprocessor /W3` + `NOMINMAX/WIN32_LEAN_AND_MEAN/_WIN32_WINNT=0x0A00/_CRT_SECURE_NO_WARNINGS` |
| `CMakeLists.txt` | 平台状态打印增加 `platform` / `shm win32`；Windows 缺 zenoh 预编译时直接 `FATAL_ERROR` 并列出三种解决方案 |
| `src/CMakeLists.txt` | 平台化源文件选择（Windows 只编 `win_shm.cpp`，排除 posix/dmabuf/fd_channel）；静态库导出 `YYMW_STATIC_LIB`；shm-only 安装补 `include/yymw` |
| `tests/CMakeLists.txt` | 链接目标自适应 `yymw::yymw` / `yymw::yymw_shm`（修 `SHM_ONLY+BUILD_TESTS` 冲突）；Windows 跳过 `test_fd_channel`、增加 `test_win32_shm` |
| `scripts/build_win.bat`（新增） | `shm / full / test / clean` 四模式，自动探测 VS 并加载 `vcvars64`，默认用 Qt 自带 cmake+ninja |

### 6.4 测试代码

- `tests/test_refcount.cpp`、`tests/test_allocator.cpp`：`std::aligned_alloc` → C++17 `::operator new(size, std::align_val_t)`（MSVC 无 C11 `aligned_alloc`）
- `tests/test_win32_shm.cpp`（新增）：bootstrap → allocate → 按名字 attach → 数据比对 → refcount=2 → 释放 → deallocate/shutdown

### 6.5 复测结果（MSVC 19.43 / Release）

| 项 | 结果 |
| --- | --- |
| `YYMW_SHM_ONLY=ON` 配置 | ✅ `platform: windows`、`shm win32: ON`、`shm posix: OFF` |
| 构建（无 `-DCMAKE_CXX_FLAGS`，靠脚本注入选项） | ✅ 0 error / 0 warning，产出 `yymw_shm.lib` |
| `ctest` | ✅ 5/5 PASS（含 `test_win32_shm`） |
| 中间件 + zenoh 后端 18 个 TU 编译回归 | ✅ 18/18 通过 |
| 全量构建（无 win-x64） | ✅ 在配置阶段给出可操作提示（三种解决方式） |

复现：

```bat
scripts\build_win.bat test
```

---

## 7. 遗留问题（代码审核结论，2026-11-27）

以下三条来自修复落地后的代码审核，**尚未修复**，Windows 功能验证不受影响，量产前应处理：

1. **yyshm 公共接口未标 `YYMW_API` 导出**
   `src/CMakeLists.txt` 中已注明：骨架阶段 yyshm 公共符号尚未标注导出宏，先使用默认可见性。当前 Windows 侧靠 `yymw_shm.lib` / 静态库（`YYMW_STATIC_LIB` 免 `declspec`）规避；一旦以 **DLL** 形式发布且消费方需要直接链接 `yyshm::` 符号（`Provider/Attacher/Segment/Registry` 等），符号将不可见。量产前需给 `include/yyshm/` 公共接口补 `YYMW_API` 并切回 hidden 可见性。

2. **reaper 线程二次 `init()` 死锁风险**
   `Win32Provider::init`（`src/shm/windows/win_shm.cpp`）先把 `reaper_stop_` 置回 `false` 再 `join` 旧 reaper 线程——旧线程的循环条件 `!reaper_stop_.load()` 永远为真，`join()` 永久阻塞。`QnxPosixProvider::init`（`src/shm/qnx/qnx_shm.cpp`）与 Linux `PosixProvider::init`（`src/shm/linux/posix_shm.cpp`）存在同型写法。当前 `Registry` 单例下每进程只 `init` 一次，不触发；修复方向是先置 stop → join → 再启动新线程。

3. **attach 越界校验的整数回绕**
   `Win32Attacher::attach`（`src/shm/windows/win_shm.cpp`）的 payload 越界判断 `total < ShmHeader::kHeaderSize + desc.offset + desc.length`：`desc.offset` 与 `desc.length` 来自线路上的描述符，`uint64` 回绕时可绕过检查造成越界读写。`AshmemAttacher`（`src/shm/android/ashmem_shm.cpp`）与 `PosixAttacher`（`src/shm/linux/posix_shm.cpp`）的 `desc.offset + desc.length > data_area_size(...)` 为同型判断，需一并复核。修复方向：改为不产生加法回绕的比较（如 `desc.offset > total - header_size || desc.length > total - header_size - desc.offset`）。

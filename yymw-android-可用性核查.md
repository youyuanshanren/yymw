# yymw 跨平台中间件 Android 端可用性核查

## 任务要求

### 用户原始 QUERY
> /mnt/hdd_data/03-Project/01-xms/work_code/workspace/xms_service/lk2a_8775_meter/3rd/yymw/， 这个是我自己封装的跨平台的通信中间件，并且封装了跨平台的共享内存。我设计之初，就考虑到在安卓端的共享内存实现，确认当前库，在安卓端是否可用。

### 明确调整
无

### 需求清单
- r1（must, content_quality）：以当前代码为准，核查 yymw 库在 Android 端是否可用，重点确认安卓侧共享内存实现（ashmem/memfd + fd 传递）是否真实可用。
- r2（must, delivery）：给出明确结论并附证据（代码定位、构建结果、运行验证），区分已验证 / 未验证 / 不可用。
- r3（ideal, content_quality）：指出 Android 端可用的前提条件、限制与已知风险。

## 环境理解
- 仓库：`3rd/yymw`，跨平台通信中间件（Linux/QNX/Android），控制面 zenoh-cpp，数据面自研 yyshm。
- 已有目录：`build`、`build-android`、`build-android-verify`、`build-qnx`、`build-mcast*`。
- 源码含 `src/shm/android/ashmem_shm.cpp`、`src/shm/posix/fd_channel.cpp`、`cmake/android_zenohpico.cmake`、`scripts/android_shm_test.sh`。
- README 声明 Android 已实测（ashmem+fd、1发2收、Pooled 等），但需独立核实。
- 待确认：本机是否有 Android NDK 工具链、是否有 adb 连接的设备。

## 规划及进度

### 当前计划
- [ ] 审阅 Android 平台层实现（ashmem provider/attacher、fd 通道、平台工厂、构建开关）
- [ ] 核实 Android 构建产物与构建日志的真实情况（build-android / build-android-verify）
- [ ] 实际执行 Android 构建（若工具链可用），确认编译无平台隔离缺陷
- [ ] 运行验证（有设备则 adb 实测；无设备则说明并给出可执行验证路径）
- [ ] 汇总结论、前提条件与风险

### 未解决项与下一步
- 需确认 NDK / adb 设备可用性。

## 关键证据及证据分析
（待补充）

## 工具使用与问题反馈
（待补充）

## 中间产物与文档
（待补充）
# bridge —— Linux 单机桥接 Android 与 Windows

## 场景

Linux 主机双网卡：

| 网卡 | IP | 对端 |
|---|---|---|
| USB RNDIS（`enx...`） | `192.168.42.1` | Android（`192.168.42.129`） |
| 局域网（`enp2s0`） | `10.75.50.193` | Windows（`10.75.50.208`） |

Android 与 Windows 不在同一子网、无法直接互通。在 Linux 上跑一个
`yymw-router`（router 角色 + 固定 relay），Android / Windows 各跑一个业务节点，
经静态 `connect_endpoint` 连到 Linux router，router 按 `system_id` 差异做跨系统中继：
Android pub → router → Windows sub，Windows pub → router → Android sub。

## 配置文件

配置采用普通参数 + `advanced{}` 分层（C++ 对应 `Config` 顶层与 `Config::advanced`）：

- `router_linux.json`：Linux router，`node_name="bridge-router"`、
  `listen_endpoint="tcp/0.0.0.0:7447"`（双网卡均可连）；`advanced` 内设置
  `node_role.router=true`、`router.enabled=true`、`relay.enabled=true`。
- `node_android.json`：Android 节点，`node_name="android-bridge"`、
  `connect_endpoint="tcp/192.168.42.1:7447"`；`advanced.node_role.system_id="android"`。
- `node_win.json`：Windows 节点，`node_name="win-bridge"`、
  `connect_endpoint="tcp/10.75.50.193:7447"`；`advanced.node_role.system_id="win"`。

三端在 `advanced` 内均关闭 SHM / 注册表并设置 `discovery.scope="local"`，纯走 TCP
静态连接，确定性强、无组播依赖。旧根级 section 写法仍兼容解析。

## 运行（用 bridge_demo 三角色）

```bash
# 1) Linux：启动 router（常驻）
./build/output/bin/bridge_demo router --listen tcp/0.0.0.0:7447

# 2) Windows：订阅端（连 Linux 局域网 IP）
ssh win10 "bridge_demo.exe sub --connect tcp/10.75.50.193:7447 --expect 10 --tag win"

# 3) Android：发布端（连 Linux RNDIS IP）
adb shell "/data/local/tmp/bridge_demo pub --connect tcp/192.168.42.1:7447 --count 10 --tag android"
```

反向（Windows 发布、Android 订阅）把 `pub` / `sub` 对调、`--tag` 对调即可。

## 验证结论（2026-12-21 真机）

- Android pub → Windows sub：10/10 到达，PASS。
- Windows pub → Android sub：10/10 到达，PASS。
- Linux router 单进程中继，两侧各经自己的网卡连入，跨子网数据双向互通。

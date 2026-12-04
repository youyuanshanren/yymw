# 04 组播自动发现（不填 IP，只按 topic 连接）

> 适用范围：**仅 zenoh 后端**（`YYMW_TRANSPORT=zenoh`）。nng 后端无组播 scouting，
> 用「周期信标 + 租约（beacon + lease）」在 yymw 内补齐发现与掉线检测，配置见
> [`09-standard-config.md`](09-standard-config.md) 的 `discovery{}`，设计见 [`08-selfbuilt-registry-design.md`](08-selfbuilt-registry-design.md)。

## 1. 结论

PC（zenohc / Rust）与 Android（zenoh-pico）**可以不写对端 IP、只靠 zenoh 标准组播 scouting 自动发现并通信**。
2026-11-23 在本工程 USB RNDIS 链路上实测通过：PC `demo_sub --iface <网卡>` 先启动，
Android `demo_pub --peer` 后启动，PC 连续收到 `Hello 1..11`。

权威参考：`/mnt/hdd_data/05-git/middleware/zenoh_demo/MULTICAST_DISCOVERY_TEST.md`（2026-11-18 首次验证）。

## 2. 工作原理

```
Android pico (peer，不配任何 connect/listen 端点)
   │ Session::open 时向 224.0.0.224:7446 发一次 SCOUT 请求（一次性，超时 1000 ms）
   ▼ (组播，穿 USB RNDIS)
PC zenohc (peer，--iface 指定网卡)
   │ 收到 SCOUT → 单播回复 HELLO（含 zid + locators）
   ▼ (单播)
Android pico → 用 HELLO 里的 locators 建 TCP → 业务数据走 TCP
```

SCOUT/HELLO 字节布局两端一致：`header(0x01=SCOUT / 0x02=HELLO) + version(0x09) + flags + [zid]`。

## 3. 可用库（关键）

| 端 | 库 | 要求 |
| --- | --- | --- |
| PC | `3rdpart/zenoh-cpp/zenoh-c/linux-x64/lib/libzenohc.so` | 默认带 multicast scouting |
| Android | `3rdpart/zenoh-cpp/zenoh-pico/android-arm64/lib/libzenohpico.so` | **必须带** `Z_FEATURE_SCOUTING=1`、`Z_FEATURE_LINK_UDP_MULTICAST=1`、`Z_FEATURE_MULTICAST_TRANSPORT=1` |

本工程自带的 Android pico 库已经满足（见 `zenoh-pico/android-arm64/include/zenoh-pico/config.h`）。
另一份已验证的定制库在
`/mnt/hdd_data/05-git/middleware/build/android_src/out_arm64_multicast/lib/libzenohpico.so`
（2026-11-18 验证时用），两者都可。若自己重编 pico，**必须打开上述三个特性**，
否则不会发 SCOUT，组播发现一定失败。

## 4. 标准配置（直接可用）

### 4.1 PC 端（zenohc）

```bash
# 先启动PC（peer + 组播，只指定网卡，不填对端IP）
LD_LIBRARY_PATH=<yymw>/build/output/bin \
  ./demo_sub demo/hello --iface <PC上连接设备的网卡名>
```

- `--iface` 必须写**实际连接安卓的那块网卡**（USB RNDIS 通常是 `enx...`/`usb...`；
  当前设备上是 `enx7e04238e3a50`，192.168.42.1；早期验证时叫 `enx0a8c83fe6479`）。
- 不写 `--connect`、不写 `--listen`。
- 作用：绑定组播出口网卡，避免 scout 包跑到办公网（默认路由那块网卡）去。

### 4.2 Android 端（pico）

```bash
adb shell 'cd /data/local/tmp/zenoh_mc && LD_LIBRARY_PATH=. \
  ./demo_pub demo/hello --peer'
```

- **只写 `--peer`，绝对不要写 `--connect` 或 `--listen`**（见第 5 节坑 1）。
- 不写 `--iface`（pico 的 `--iface` 会遍历所有 UP 网卡，安卓有几十个 VLAN，多数 NO-CARRIER，
  会报 `-92 _Z_ERR_CONFIG_LOCATOR_SCHEMA_UNKNOWN`；要指定得用 pico 专属写法 `#iface=rndis0`）。
- 启动顺序：**必须 PC 先启动、Android 后启动**（见坑 3）。

### 4.3 在 yymw 里用配置文件实现同样效果

`Config` 的三个关键字段：

```json
{
  "peer_mode": true,
  "connect_endpoint": "",
  "listen_endpoint": "",
  "multicast_interface": "enx7e04238e3a50"
}
```

- PC：`peer_mode=true` + 空 connect/listen + `multicast_interface=<网卡>` → `zenoh_backend.cpp`
  会写 `scouting/multicast/interface`，走标准 scouting。
- Android：`peer_mode=true` + 空 connect/listen，且**不设** `multicast_interface`
  → pico 分支只设置 `Z_CONFIG_MODE_KEY=peer`，其余端点留空，正好走标准 scouting。
- 两端 topic 一致即可（如 `xms/camera/image`）。

## 5. 五个必踩坑（务必按顺序检查）

1. **pico 不能配任何 listen/connect 端点**。
   一旦配了端点，pico 会走 *multicast transport* 通道（周期发 HELLO + Declare），
   而 Rust zenohc 的 multicast transport 是 unstable、默认不支持 → 两边语义不匹配，永远发现不了。
   标准 scouting 要求 pico **只配 `--peer`**。

2. **PC 必须 `--iface` 指定网卡**。
   否则组播按默认路由走办公网（如 `10.75.50.193`），到不了 RNDIS 网段。
   实测指定 `--iface enx...` 后，抓包只有 `192.168.42.1` 发 SCOUT，办公网卡不再收到。

3. **启动顺序：PC 先，pico 后，间隔尽量短**。
   pico 的 SCOUT 是一次性的，超时仅 `Z_CONFIG_SCOUTING_TIMEOUT_DEFAULT=1000ms`；
   PC peer 必须先起来进入 SCOUT 周期。实测 Android 先启动、PC 延迟 0.4s/2s 均失败。

4. **组播路由要指向正确网卡**。
   Linux 内核默认可能把 `224.0.0.224` 路由到别的网卡。检查：
   ```bash
   ip route get 224.0.0.224
   # 必须指向连接设备的网卡，否则：
   ip route replace 224.0.0.0/4 dev <网卡>     # 需 root
   adb shell 'ip route replace 224.0.0.0/4 dev rndis0'
   ```
   另：Linux 内核不会把组播包投递给绑定到具体单播地址的 socket（只能绑 `0.0.0.0` 或组播地址本身），
   这是 pico 的 scout socket 收不到组播、只能单向发送的原因。

5. **网卡名会变**。USB RNDIS 的 PC 侧网卡名在不同机器/插口下不同（`enx7e...`/`enx0a...`），
   每次换环境先 `ip -4 addr show` 确认 192.168.42.1 对应的网卡，再传给 `--iface`。

## 6. 验证步骤（排障用）

```bash
# 1) 确认两端同网段
ip -4 addr show | grep 192.168.42     # PC
adb shell 'ip -4 addr show rndis0'    # 设备，应为 192.168.42.129

# 2) 确认组播路由
ip route get 224.0.0.224
adb shell 'ip route get 224.0.0.224'

# 3) 设备侧抓包看 PC 的 SCOUT 是否到达（双向都应可见）
adb shell 'tcpdump -i rndis0 -nn "host 224.0.0.224"'

# 4) 按第 4 节顺序启动，PC 端应打印 Received: Hello N
```

实测抓包样例：
- PC Rust 的 SCOUT：`01 09 07`（what=0b111 通配，无 zid）
- Android pico 的 SCOUT：`01 09 fb <16B zid>`（what=0b011）

## 7. 尚未接通的产品链路

App 的 YYMW 页签目前**仍要求填 IP:端口**：`XmsRuntime` 把 UI 的 `ip:port` 传给
`xms_jni.cpp`，后者固定拼 `--yymw_connect=tcp/<host>:<port>`；topic 也写死为 `xms/camera/image`
（JNI 没传 `--yymw_topic`，所以改配置里的 `video.yymw.topic` 对 App 不生效）。

要支持"只填 topic 自动发现"，需要：
1. `yymw` 的 pico 分支保持"不配端点"的标准 scouting 路径（已支持，见 `zenoh_backend.cpp`）；
2. App 侧允许 UI 不填 IP 时不传 `--yymw_connect`；
3. 保证 PC 端先启动并指定 `--iface`，Android 端后启动；
4. 确保 Android 侧用的是带三个组播特性的 pico 库（第 3 节）。

## 8. 验证记录

| 日期 | 场景 | 结果 |
| --- | --- | --- |
| 2026-11-18 | PC Rust `demo_pub --iface enx0a8c83fe6479` → Android pico `demo_sub --peer` | ✅ 收到 Hello 2..17 |
| 2026-11-18 | Android pico `demo_pub --peer` → PC Rust `demo_sub` | ✅ 收到 Hello 1..14 |
| 2026-11-18 | 安卓 RPC client `--peer` → PC RPC server | ✅ Echo ping_1..7 |
| 2026-11-18 | 3 轮稳定性 | ✅ 3/3 |
| 2026-11-23 | PC `demo_sub --iface enx7e04238e3a50` → Android `demo_pub --peer` | ✅ 收到 Hello 1..11 |
| 2026-11-23 | 本仓 `yymw_mcast_discovery`：PC `sub --iface enx7e04238e3a50` → Android `pub`（无任何端点）+ topic `xms/test/mcast` | ✅ 收到 8/8 |

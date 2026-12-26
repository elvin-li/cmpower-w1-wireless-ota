# 中移动 / 铁通 CMPOWER W1 智能排插免拆机无线 OTA 刷入 ESPHome + 深度调优固件（`v6.6.1`）

本项目提供**开箱即刷的零凭据预编译固件**与完整源码，无需三角螺丝刀拆机、无需焊接任何焊盘，约 30 秒即可将中移动 / 铁通 **`CMPOWER W1`**（ESP8266 4MB DIO + `SY7T609` 计量芯片）无线刷入 **ESPHome `2026.12.2`（`v6.6.1`）**：

1. **`firmware/`（开箱即刷预编译零凭据固件 `v6.6.1`）**：**无需安装 ESPHome 编译环境**，`stage1/ota_bridge_server.py` 默认直接加载未改装原厂双继电器版预编译包（也支持 `--variant latching` 切换磁保持改装版）；刷完首次启动自动开放 `cmpower-w1-dual-<MAC末6位>` 热点，访问 `http://192.168.4.1/` 选择自家 2.4GHz Wi-Fi 后永久固化到 Flash（且后续 OTA 升级自动沿用，无需重配）。
2. **`stage1/`**：原厂 `boot_v1.7` 双槽位零拆机无线切换至 ESPHome `eboot` 的两段式中转固件源码、编译脚本与本地模拟服务端（内置 `0xE9` 镜像头与 `< 512 KiB` 容量防呆校验）。
3. **`esphome/`**：三层零重复 `v6.6.1` 深度调优 ESPHome 源码与 `sy7t609` / `ondemand_mdns` 本地组件（全面执行 **“零日志写闪存 + 仅配置变更落盘”** 策略、`uint64_t[9]` 精确整数 Wh 累加、`M15` 硬件故障 `0ms` 拒合闸联锁、首尾双重寄存器回读校验，静态 RAM 占用仅 **`45.3%`**、剩余 **`~43.8 KiB`** 连续堆空间，长期挂机零掉线）。

---

## 预编译零凭据固件清单（`v6.6.1` · ESPHome `2026.12.2`）

> 仓库 `firmware/` 目录与 GitHub **Releases（`v6.6.1`）** 均已内置以下零凭据二进制（全部通过 UTF-8 / UTF-16LE 双编码凭据与私有 IP 零泄漏扫描，对照 `firmware/SHA256SUMS.txt` 校验）：

| 文件 | 适用硬件 | 大小 | SHA-256 | 用途 |
| --- | --- | --- | --- | --- |
| `cmpower-w1-dual-v6.6.1.factory.bin` | **原厂未改装（双 5A 继电器）** | `421,040 B` | `8d790755f882933826bbace617acc399224213b1f163707fd7d8d42b367262b2` | **`stage1` 免拆无线首刷默认加载** / 拆机 `0x0` 线刷 |
| `cmpower-w1-dual-v6.6.1.ota.bin` | **原厂未改装（双 5A 继电器）** | `421,040 B` | `8d790755f882933826bbace617acc399224213b1f163707fd7d8d42b367262b2` | 已刷 ESPHome 后的日常无线 OTA 升级 |
| `cmpower-w1-latching-v6.6.1.factory.bin` | **改装磁保持单继电器版** | `421,280 B` | `1cd30d8716a1c61459a16f1242ad9cf7e2e42f8940d8c65ac349bb74887e90f2` | `stage1` 免拆无线首刷（传 `--variant latching`） |
| `cmpower-w1-latching-v6.6.1.ota.bin` | **改装磁保持单继电器版** | `421,280 B` | `1cd30d8716a1c61459a16f1242ad9cf7e2e42f8940d8c65ac349bb74887e90f2` | 改装版已刷 ESPHome 后的日常无线 OTA 升级 |

> ⚠️ **硬件选型注意**：凡是**没有自己拆机换过继电器**的原厂排插，100% 都是**原厂双继电器版（`dual`）**，直接运行默认命令即可，**切勿误刷 `latching` 磁保持脉冲版**！

---

## 一、免拆机无线 OTA 核心原理

CMPOWER W1 原厂云端已停服。设备配网连上路由器后，会解析 `power.cmlinker.com:4567`（控制通道）和 `fw.power.cmlinker.com:80`（固件下载）。

由于原厂使用 Espressif `boot_v1.7` 双槽位分区（`user1` @ `0x001000`，`user2` @ `0x081000`），而 ESPHome 使用单槽 `eboot`（`0x000000`），**绝不能直接给原厂下发 ESPHome `.ota.bin`**，必须经过两段式中转：

1. **原厂协议实测关键点（通过反汇编原厂 `image4M.bin` 确认）**：
   - 设备发送登录请求 `0x10 0x01`，服务端必须回 **`0x10 0x02`**（`{"sn":"...","result":0}`），回 `0x01` 会被忽略；
   - 服务端下发控制/OTA 指令必须用命令字 **`0x10 0x05`**（不能用 `0x02`），且 JSON **顶层**直接包含 `sn`、`commandType: 3`、`commandContent`（不能套 `messageBody`，否则原厂 `cJSON_GetObjectItem(root, "sn")` 判空缺失直接空指针崩溃重启）；
   - 设备收到 `0x05` 后会向 `fw.power.cmlinker.com:80` 发起 `GET http://<host>:8088/user1.bin`（或 `user2.bin`）绝对 URI 请求，HTTP 服务端需按文件名提取并返回 `200 OK`。
2. **两段式中转流程（`stage1/stage1.c`）**：
   - 原厂 OTA 将 `stage1_user1.bin` 写入 `user1` 并重启进入 `stage1_user1`；
   - `stage1_user1` 联网后从本地 `:18089` 拉取 `stage1_user2.bin` 写入 `user2`（`0x081000`），在 `tcp_recv_cb` 收满 `Content-Length` 字节后校验 CRC32，再通过 200ms `os_timer` 调用 `system_upgrade_flag_set(UPGRADE_FLAG_FINISH); system_upgrade_reboot();` 切槽进入 `user2`（避免在 `espconn_discon_cb` 回调内直接调用导致不重启）；
   - `stage1_user2` 在 `user2` 运行，从 `:18089` 拉取目标 `esphome_factory.bin`（须 `< 512KB`，`v6.6.1` 仅 `421KB`）写入暂存区 `0x100000`，校验 CRC32 后逐扇区覆盖 `0x000000` 起始的 `eboot` + ESPHome 主程序，校验通过后 `system_restart()` 直接进入 ESPHome；
   - `stage1` 内置 80 端口轻量救援 HTTP 服务（`GET /` 查看 `slot` / `boot_ver` / `rx` / `crc`，支持 `/retry`、`/boot2`、`/reboot`）。

---

## 二、路由器旁路劫持要点（OpenWrt / 局域网网关）

以目标插排 IP `<PLUG_IP>`、本地运行 `ota_bridge_server.py` 的电脑 IP `<HOST_IP>`、路由器 LAN IP `<ROUTER_IP>` 为例：

1. **DNS 指向虚拟 IP**（避开 Clash / ShellCrash 等本地 `5354` 透明代理劫持）：
   - 在路由器 `dnsmasq` 临时配置：
     ```text
     address=/power.cmlinker.com/10.255.0.1
     address=/fw.power.cmlinker.com/10.255.0.2
     ```
   - 在 `nat PREROUTING` 最顶部为 `<PLUG_IP>` 放行 UDP 53：`iptables -t nat -I PREROUTING 1 -s <PLUG_IP> -p udp --dport 53 -j ACCEPT`。
2. **DNAT + SNAT 回流转发**：
   - 将 `<PLUG_IP>` 访问 `10.255.0.1`（TCP）DNAT 到 `<HOST_IP>:14567`，`10.255.0.2` DNAT 到 `<HOST_IP>:14568`；
   - `POSTROUTING` 对 `-s <PLUG_IP> -d <HOST_IP>` 做 `SNAT --to-source <ROUTER_IP>`；
   - 若路由器启用了硬件加速（如高通 `qca_nss_ppe`）导致同网段 `br-lan -> br-lan` hairpin 回流丢包，刷机期间临时执行 `ip link set dev br-lan promisc on`，刷完后立即 `promisc off` 并清理所有临时规则。

---

## 三、保姆级免拆无线刷机步骤（无需安装 ESPHome）

1. **原厂配网联网（EspTouch）**：长按排插物理按键 5 秒直到指示灯进入橙色快闪配网模式，手机连上自家 **2.4GHz Wi-Fi**，打开通用 **EspTouch** App 下发配网，随后在路由器后台记下排插分到的局域网 IP `<PLUG_IP>`。
2. **准备中转固件 IP**：
   - 若运行脚本的电脑局域网 IP 恰好为 `192.168.1.100`，可直接使用仓库现成的 `stage1/stage1_user1.bin` 与 `stage1_user2.bin`；
   - 若电脑是其他 IP（例如 `192.168.1.50`），在 `stage1/` 下重新生成中转固件：
     ```bash
     cd stage1
     SERVER_IP="192 168 1 50" ./build.sh
     ```
3. **一键启动本地刷机服务端（默认自动加载 `firmware/cmpower-w1-dual-v6.6.1.factory.bin`）**：
   ```bash
   # 原厂未改装排插（默认 dual 双继电器版）：
   python3 stage1/ota_bridge_server.py

   # 如已自行改装为磁保持单继电器，改传：
   # python3 stage1/ota_bridge_server.py --variant latching
   ```
   （如自行用 `esphome/` 编译了带 Wi-Fi 密码的 `firmware.factory.bin`，放入 `stage1/firmware.factory.bin` 或传 `--firmware <路径>` 即可自动优先采用。）
4. **断电重插自动完成三段式升级**：配置好第二节路由器转发规则后，将排插断电重插一次，观察终端依次输出 `user1.bin -> stage1_user2.bin -> esphome_factory.bin` 发送完成（全程约 20–30 秒），最后清理路由器临时转发规则。
5. **首次通电手机配网固化 Wi-Fi（使用预编译零凭据包时）**：
   - 刷完重启约 5–10 秒后，手机连接排插开放的无密码热点 **`cmpower-w1-dual-<MAC末6位>`**；
   - 自动弹出配网页（或关闭移动数据访问 **`http://192.168.4.1/`**），选择自家 **2.4GHz Wi-Fi** 输入密码保存，凭据即刻固化写入 Flash（固定槽位 `88491487UL`，后续无线 OTA 升级固件自动沿用）；
   - 连上路由器后的前 **180 秒**自动开启 `ondemand_mdns` 供 Home Assistant / [UniHome](https://github.com/elvin-li/unihome) 自动发现（也可随时填排插 IP 直连 `6053` 端口接入）；长按排插物理按键 **10 秒以上**可一键恢复出厂设置并清除已存 Wi-Fi。

---

## 四、`v6.6.1` 深度调优固件架构亮点（`esphome/`）

如需自行定制静态 IP、节点名或默认过载阈值，在对应目录将 `secrets.yaml.example` 复制为 `secrets.yaml` 即可编译。`v6.6.1`（基于 **ESPHome `2026.12.2`**）相对早期版本的核心升级：

- **严格“零日志写闪存 + 仅配置变更落盘”策略（Flash 寿命极致保护）**：
  - `logger: level: NONE` + `baud_rate: 0`（既释放 `UART0` 给 `SY7T609` 计量芯片，又彻底消除日志字符串与 Flash 开销），`safe_mode: storage: rtc` 将安全模式启动计数迁入 RTC SRAM；
  - 实时电量与跨日/跨月/跨年标记全量驻留零磨损 `ESP_RTC_USER_MEM`（`id_kwh_rtc` / `id_mark_rtc`，`60s` 刷新，跨 OTA / 软重启 / 堆自愈 100% 保留电量且 **0 次 Flash 擦写**）；Flash 快照 `id_kwh_flash` / `id_mark` 设为 `update_interval: never`（默认 `P1.电量 Flash 保存` 关闭时全程 **0 周期写盘**；仅在你主动修改 HA 配置项或记忆开关状态时，才由 `flash_write_interval: 5min` 合并落盘一次）。
- **精简常驻内存、低碎片与网络防抖**：
  - 裁撤日常闲置的 `:80` `web_server` 与 `json` 树分配器（保留断网热点 `captive_portal` 救援页与网页固件上传），ESP8266 静态 RAM 占用降至 **`45.3%`（`37,088 B / 81,920 B`）**，释放 **`44,832 B`（`~43.8 KiB`）** 充裕运行堆；
  - `ondemand_mdns` 升级为 `180s` 离线发现窗口 + `15s` 重连防抖，配合 `api: max_connections: 3` 与双层堆碎片自愈守护，消除 HA 重启期间的组播堆抖动。
- **计量精度、保护联锁与三层零重复结构**：
  - **RAM `uint64_t[9]` 整数 Wh 累加**：彻底消除 IEEE-754 `float32` 在累计超过 `1,024 kWh` 后的小功率精度退化与 `32,768 kWh` 停滞问题，同时识别真实 24-bit `0xFFFFFF` 硬件计数器回绕并拦截清零伪跳变；
  - **`M15` 硬件故障 `0ms` 拒合闸联锁 + `ON→ON` 幂等防呆 + 双重寄存器回读**：存在未复位过流/过压/过温报警位（`M15 != 0`）时 `0ms` 拒绝合闸并回弹开关状态；重复开启指令不误清 `C1.本次用电量`、不重复冲击磁保持线圈；`SY7T609` 驱动对 `ADDR_VMAX_TH` 与 `ADDR_ALARM_STICKY` 首尾双重回读校验并支持 `power_deadband: 0.05` 零点死区；
  - **共享核心 + 硬件严格分目录**（默认关闭 `P12.指示灯节能模式`，首刷上电指示灯正常点亮；物理按键支持 **单击开关 / 双击 2h 定时充电 / 三击 8h 定时充电 / 长按 10s 恢复出厂**）：
    - `esphome/common/.cmpower-core.yaml` + `esphome/components/{sy7t609,ondemand_mdns}`：单一零重复共享核心与组件；
    - `esphome/standard-dual-relay/`：**原厂常规双继电器版**（`GPIO0` 主控 + `GPIO12` 分控电平一致保持 + `GPIO15` 10ms D 锁存时钟，`on_boot` `priority: 797` 确定性闭锁）；
    - `esphome/latching-single-relay/`：**磁保持单继电器改装版**（`queued` 串行 `70ms` 双线圈置位/复位脉冲，稳态零线圈功耗，附 `power-outage-restore-example.yaml` 来电恢复示例与 `high-power-appliance-example.yaml` 大功率延时过载保护示例）。

---

## 五、USB-TTL 拆机线刷教程（救砖 / 备用方案）

如果遇到原厂固件版本异常、无线中断或需要从零刷入整片 Flash，可按以下步骤拆机线刷：

1. **拆机准备**：底壳隐藏螺丝为**三角螺丝**，需准备三角螺丝刀；烧录器使用 **3.3V USB-TTL**（严禁接 5V 到 ESP8266）。
2. **接线与进烧录模式**：
   - 断电状态下连接主板上烧录焊盘的 **`3V3`、`GND`、`TX`、`RX`**（交叉接 TTL 的 `RX`/`TX`）；
   - 将 **`GPIO0` 短接到 `GND`**，再给 USB-TTL 上电，进入 ESP8266 串口下载模式。
3. **备份原厂 Flash（强烈建议先备份）**：
   ```bash
   esptool --chip esp8266 --port <串口> --baud 460800 read_flash 0x0 0x400000 cmpower_stock_backup.bin
   ```
4. **写入 ESPHome 整片固件**（直接刷入仓库现成的 `firmware/cmpower-w1-dual-v6.6.1.factory.bin`，Flash 模式必须为 **`dio`**、容量 **`4MB`**）：
   ```bash
   esptool --chip esp8266 --port <串口> --baud 460800 write_flash -fm dio -fs 4MB 0x0 firmware/cmpower-w1-dual-v6.6.1.factory.bin
   ```
5. 刷完断开 `GPIO0` 与 `GND` 短接，装回外壳上电，按第三节第 5 步连接热点配网即可。

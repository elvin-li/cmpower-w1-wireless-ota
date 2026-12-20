# 中移动 / 铁通 CMPOWER W1 智能排插免拆机无线 OTA 刷入 ESPHome + 深度调优固件

本项目提供：
1. **`stage1/`**：中移动 / 铁通 CMPOWER W1（ESP8266 4MB DIO、`boot_v1.7`）**零拆机、零焊接**无线 OTA 刷入 ESPHome 的完整两段式中转固件源码、编译脚本与本地模拟服务端；
2. **`esphome/`**：多款铁通 / 中移排插 ESPHome 配置（已剥离所有 Wi-Fi / AP 凭据，保留 `secrets.yaml.example`），**历经多轮深度调优并重写了 `sy7t609` UART 串口驱动与堆内存保护，碎片率低，长期运行稳定不掉线**。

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
   - `stage1_user2` 在 `user2` 运行，从 `:18089` 拉取目标 `firmware.factory.bin`（须 `< 512KB`）写入暂存区 `0x100000`，校验 CRC32 后逐扇区覆盖 `0x000000` 起始的 `eboot` + ESPHome 主程序，校验通过后 `system_restart()` 直接进入 ESPHome；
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

## 三、操作步骤

1. **原厂配网联网（EspTouch）**：长按排插物理按键直到指示灯进入快闪配网模式，使用手机 **EspTouch** App 将排插接入 2.4GHz Wi-Fi（原厂 App 已停服，直接用通用 EspTouch 即可连网），随后在路由器后台记下它分配到的局域网 IP `<PLUG_IP>`；
2. 编译你的 ESPHome 目标固件（确保开启 `firmware.factory.bin` 且大小 `< 512KB`），放到 `stage1/firmware.factory.bin`；
3. 根据你的电脑 IP 编译中转固件（或使用仓库内默认指向 `192.168.1.100` 的预编译件）：
   ```bash
   cd stage1
   SERVER_IP="192 168 1 100" ./build.sh
   ```
4. 启动服务端：
   ```bash
   python3 stage1/ota_bridge_server.py
   ```
5. 配置好路由器转发规则后给插排断电重插一次，等待约 20–30 秒即可看到 `user1.bin -> stage1_user2.bin -> esphome_factory.bin` 依次完成并上线 ESPHome（80 / 6053 / 8266 端口就绪），最后清理路由器临时规则。

---

## 四、附带 ESPHome 调优固件说明（`esphome/`）

仓库内整理了多台铁通 / 中移排插的实际生产配置，**所有版本均已剥离个人 Wi-Fi / AP 凭据**（使用前在对应目录复制 `secrets.yaml.example` 为 `secrets.yaml` 并填入自己的凭据即可）：

- **多轮深度调优，堆碎片率低、长期稳定不掉线**：
  - 重写了 `components/sy7t609/` UART 计量采集状态机（容错多余/残缺字节、单寄存器超时跳过，避免轮询卡死或内存抖动）；
  - 关闭串口日志（释放 UART0 给 SY7T609）、启用 `ondemand_mdns` 按需广播、移除非必要堆分配并加入堆碎片守护，实测可长期稳定运行不掉线；
- **按硬件版本拆分为两个独立目录**（默认已关闭 `P12.指示灯节能模式`，首次刷入后指示灯正常亮起，方便直观判断状态；需要熄灯可在 HA 里手动开启 P12）：
  - `esphome/standard-dual-relay/`：**常规双继电器版**（原厂双 5A 非磁保持继电器，`GPIO0` 主控 + `GPIO12` 分控电平保持 + `GPIO15` 10ms 锁存脉冲，含 `.cmpower-common-dual.yaml` 与 `cmpower-w1-dual.yaml`）；
  - `esphome/latching-single-relay/`：**磁保持单继电器改装版**（`queued` 脚本串行脉冲置位/复位，70ms 脉冲后断电零功耗，含 `.cmpower-common.yaml` 及 `cmpower-w1.yaml`、`cmpower-w2.yaml` 等多台生产配置）。

---

## 五、USB-TTL 拆机线刷教程（救砖 / 备用方案）

如果遇到原厂固件版本异常、无线中断或需要从零刷入整片 Flash，可按以下步骤拆机线刷：

1. **拆机准备**：底壳隐藏螺丝为**三角螺丝**，需准备三角螺丝刀；烧录器使用 **3.3V USB-TTL**（严禁接 5V 到 ESP8266）。
2. **接线与进烧录模式**：
   - 断电状态下连接主板上烧录焊盘的 **`3V3`、`GND`、`TX`、`RX`**（交叉接 TTL 的 `RX`/`TX`）；
   - 将 **`GPIO0` 短接到 `GND`**，再给 USB-TTL 上电（或插拔 3.3V），进入 ESP8266 串口下载模式。
3. **备份原厂 Flash（强烈建议先备份）**：
   ```bash
   esptool --chip esp8266 --port <串口> --baud 460800 read_flash 0x0 0x400000 cmpower_stock_backup.bin
   ```
4. **写入 ESPHome 整片固件**：
   - 编译目标配置生成 `firmware.factory.bin`，刷入 `0x0` 起始地址（Flash 模式必须为 **`dio`**、容量 **`4MB`**）：
   ```bash
   esptool --chip esp8266 --port <串口> --baud 460800 write_flash -fm dio -fs 4MB 0x0 firmware.factory.bin
   ```
5. 刷完断开 `GPIO0` 与 `GND` 短接，装回外壳上电即可进入 ESPHome。

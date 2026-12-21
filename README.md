# IR 控制台 · ESP32 固件（WiFi + HTTP + 红外录制 / 回放 / 定时）

本项目是一套**独立运行在 ESP32 上的红外控制固件**：板子自己连 WiFi、自己开 HTTP 服务、自己录/发红外、自己按定时任务触发，手机或电脑浏览器直接操作，不需要电脑端常驻程序。

> 目录里的 `ir-bridge.js` / `index.html` 是**上一代（出厂固件 + PC 桥接）**的遗留文件，与本固件不兼容，可以忽略或删除；出厂固件备份见 [firmware-backup/README.md](firmware-backup/README.md)。

---

## 实物与界面预览

### 硬件与接线

![开发板实物与接口标识](images/hardware-annotated.jpg)

这块板子把红外收发做在了板上，接线只有两件事：Type-C 供电 + CH340 串口。

| 编号 | 板上标识 | 说明 |
|---|---|---|
| ① | Type-C | **仅供电**；插电脑不会出现 COM 口，日志与烧录都走 CH340 |
| ② | IR_RX | 板载红外接收头，输出接 **GPIO14**，低电平有效 |
| ③ | IR_TX / D5 | 板载 940nm 红外发射管，经三极管驱动，接 **GPIO4** |
| ④ | GND / 5V / RX / TX / IO0 / GND | 6-pin 排针：`GND`、`TX`、`RX` 接 CH340；`IO0` 接地后上电进下载模式；`5V` 可与 Type-C 二选一供电 |
| ⑤ | ESP-32 | ESP32-D0WD-V3 模组 + 板载天线，4 MB Flash |

> 用通用 ESP32 开发板复刻时，接收头按 `VCC→3.3V、GND→GND、OUT→GPIO14` 接线，发射管经 NPN 三极管接 `GPIO4`；完整电路与物料清单见 [HARDWARE.md](HARDWARE.md) 第 6 节。

### 页面预览

| 录制 | 按键库 |
|---|---|
| ![录制页](images/红外录制.png) | ![按键库](images/按键库.png) |
| 填名字 → 开始录制 → 20 秒内短按一次遥控器 | 每条显示段数 / 时长 / 载波，可重放、改名、看波形、删除 |

| 定时 | 设置 |
|---|---|
| ![定时页](images/定时.png) | ![设置页](images/设置.png) |
| 多步骤按顺序执行，支持每天 / 每周指定星期 | WiFi 扫描与切换、手动校时、系统状态与重启 |

---

## 1. 功能一览

| 能力 | 说明 |
|---|---|
| WiFi 联网 | STA 连家里 2.4GHz WiFi，凭据存 NVS；连不上/未配置时自动开热点配网 |
| 配网热点 | 未配置时广播开放热点 `IR-Console-XXXX`（XXXX = MAC 末两字节），手机连上访问 `http://192.168.4.1` 填 WiFi |
| HTTP 服务 | 端口 80，单页 Web UI + REST 接口；配网模式和局域网都可访问 |
| 红外录制 | RMT 采集**原始脉宽**（mark/space），不限协议，NEC / RC5 / 空调长帧都能录 |
| 红外回放 | 按录制时的脉宽原样回放，38kHz 载波，可指定重复次数 |
| 按键库 | 最多 **16 条**记录，支持改名、删除、查看原始波形（最多 **200 段**/条） |
| 定时任务 | 最多 **8 条**，支持「每天」或「每周 + 指定星期」在 `HH:MM` 触发；每条任务由 **最多 6 个步骤** 组成，按顺序执行，每步可重复 1~10 次、间隔可调（默认 1 秒）。适合「先唤醒再发第二下」和「先开机、再切除螨模式」这类组合场景 |
| 校时 | 联网后自动 NTP（`ntp.aliyun.com`），也可在页面用手机/电脑时间手动校准 |
| 状态自检 | 页面显示 IP、RSSI、板子时间、空闲堆、运行时长、红外引脚 |
| 低功耗 | WiFi 用 modem sleep（按 3 个 DTIM 收包），空闲时 CPU 降到 40MHz 并自动进 light sleep；录制 / 发射红外期间自动屏蔽睡眠。固件常量在 `main/Kconfig.projbuild` 的 `IR_LIGHT_SLEEP` |
| 串口控制台 | 115200 串口保留 `status` / `list` / `play` / `del` / `wifi` / `cal` / `reboot` 命令 |

**关键设计**：只存原始波形、不解析协议，所以不存在「只支持 NEC」的限制；代价是记录按段数（≤200）和条数（16）受限，这是 24KB NVS 分区的上限决定。

---

## 2. 硬件信息

### 2.1 芯片与模组

```
Chip type:          ESP32-D0WD-V3 (revision v3.1)
Features:           Wi-Fi + BT，双核 + LP 核，240MHz
Flash:              4MB（Manufacturer 0x20, Device 0x4016），3.3V
Crystal frequency:  40MHz
MAC:                20:9b:a9:93:20:38
局域网地址:         192.168.31.129（DHCP，建议在路由器上按 MAC 绑定固定 IP）
```

> 更完整的开发板说明（板载接口、接线图、Wi-Fi 扫描结果、真实波形样本、复现命令）见 **[HARDWARE.md](HARDWARE.md)**。

### 2.2 串口与下载模式

| 项 | 值 |
|---|---|
| 串口芯片 | 外接 **CH340** USB-TTL 模块（板载 Type-C 仅供电，**没有**串口数据） |
| 串口号 | `COM10`（以设备管理器实际为准） |
| 应用日志波特率 | **115200** |
| 烧录波特率 | **115200**（本机实测 460800 会在写入约 85% 时断流，务必降速） |
| 下载模式 | 板子**没有** BOOT / RST 按键，必须手动：**断电 → IO0 接 GND → 上电** |
| 运行模式 | 断开 IO0 接地，重新上电 |
| esptool 参数 | 必须 `--before no-reset`；DTR/RTS 无法自动复位 |

### 2.3 引脚（已标定，存 NVS 命名空间 `ircfg`）

| 功能 | GPIO |
|---|---|
| 红外接收（HX1838 类接收头，低电平有效） | **GPIO14** |
| 红外发射（38kHz 载波驱动） | **GPIO4** |

首次开机若 NVS 里没有引脚记录，固件会自动进入标定流程（串口提示：反复按遥控器找接收脚，再用自收/肉眼确认找发射脚），结果写入 NVS。标定完成后 `boot` 流程不再打扰。

### 2.4 分区表（`partitions.csv`，4MB）

| 名称 | 类型 | 偏移 | 大小 | 用途 |
|---|---|---|---|---|
| nvs | data/nvs | 0x009000 | 24KB | WiFi、引脚、记录、定时任务 |
| phy_init | data/phy | 0x00F000 | 4KB | RF 校准 |
| factory | app | 0x010000 | 1.5MB | 本固件（当前 956,032 字节，剩 39%） |

---

## 3. 软件环境

本机实测可用的编译环境：

| 项 | 路径 / 版本 |
|---|---|
| ESP-IDF | `D:\Espressif\esp-idf-v6.1.1`（**v6.1.1**） |
| Python 虚拟环境 | `C:\Users\Administrator\.espressif\python_env\idf6.1_py3.11_env` |
| 工具链 | `xtensa-esp-elf esp-15.2.0_20251204` |
| CMake / Ninja | `C:\Users\Administrator\.espressif\tools\cmake\4.0.3`、`...\tools\ninja\1.12.1` |
| 项目目录 | `D:\WorkSpace\YD-ESP32-S3\ir-console\ir-firmware` |

> ⚠️ 本机 `D:\Espressif\esp-idf-v6.1.1\export.ps1` 目前是坏的：它会去找 `idf6.1_py3.12_env`，而机器上只有 `idf6.1_py3.11_env`。所以不能直接 `idf.py`，要按下面第 4 节手动设环境变量。
>
> 另外 **IDF 6.x 已移除内置 cJSON 组件**，因此本固件所有接口用「查询参数 + 手写 JSON」实现，不依赖任何外部组件，`idf.py build` 无需联网拉依赖。

---

## 4. 编译

```powershell
cd d:\WorkSpace\YD-ESP32-S3\ir-console\ir-firmware

$t = 'C:\Users\Administrator\.espressif\tools'
$env:IDF_PATH          = 'D:\Espressif\esp-idf-v6.1.1'
$env:ESP_IDF_VERSION   = '6.1.1'
$env:IDF_TOOLS_PATH    = 'C:\Users\Administrator\.espressif'
$env:IDF_PYTHON_ENV_PATH = 'C:\Users\Administrator\.espressif\python_env\idf6.1_py3.11_env'
$env:PATH = "$env:IDF_PYTHON_ENV_PATH\Scripts;$t\cmake\4.0.3\bin;$t\ninja\1.12.1;" +
            "$t\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin;$env:PATH"

python "$env:IDF_PATH\tools\idf.py" build
```

产物：

```
build\bootloader\bootloader.bin          烧到 0x1000
build\partition_table\partition-table.bin 烧到 0x8000
build\ir-console.bin                     烧到 0x10000
build\merged-binary.bin                  ⚠️ 不要整片写 0x0，会覆盖 NVS
```

正常结束会打印：

```
ir-console.bin binary size 0xe9680 bytes. Smallest app partition is 0x180000 bytes. 0x96980 bytes (39%) free.
Project build complete.
```

---

## 5. 烧录

### 5.1 步骤

1. **断电**（拔 Type-C / CH340 供电）
2. **IO0 接 GND**（保持接地）
3. **上电** → 芯片进入下载模式（串口无启动日志是正常的）
4. 执行下面的烧录命令
5. **拔掉 IO0 的接地线**，重新上电 → 运行新固件
6. 用 115200 串口或浏览器看输出

### 5.2 命令（115200，最稳）

```powershell
cd d:\WorkSpace\YD-ESP32-S3\ir-console\ir-firmware
$esptool = 'C:\Users\Administrator\.espressif\python_env\idf6.1_py3.11_env\Scripts\esptool.exe'

# 只更新应用（保留 NVS：WiFi、引脚、已录按键、定时任务都不丢）
& $esptool -p COM10 -b 115200 --before no-reset --after no-reset write-flash `
    --flash-mode dio --flash-freq 40m --flash-size 4MB 0x10000 build\ir-console.bin

# 首次烧录 / 换过分区表时：补上 bootloader 和分区表
& $esptool -p COM10 -b 115200 --before no-reset --after no-reset write-flash `
    --flash-mode dio --flash-freq 40m --flash-size 4MB `
    0x1000 build\bootloader\bootloader.bin `
    0x8000 build\partition_table\partition-table.bin `
    0x10000 build\ir-console.bin
```

### 5.3 串口看日志（可选）

```powershell
# 任意串口工具/监视器，波特率 115200，8N1
# 或用 python：
python -c "import serial,time;s=serial.Serial('COM10',115200,timeout=0.2);t=time.time();b=b'';\
while time.time()-t<15: b+=s.read(4096)\ns.close();print(b.decode('utf-8','replace'))"
```

### 5.4 烧录常见问题

| 现象 | 原因 | 处理 |
|---|---|---|
| `Failed to connect ... No serial data received` | 不在下载模式 | 按 5.1 重新「断电→IO0 接地→上电」；确认接地的是 GPIO0 |
| 写入到 ~85% 报 `No more data to read` | 460800 波特率断流（CH340 常见） | 改 `-b 115200` 重烧 |
| 烧完没反应、串口无输出 | 还停在下载模式 / IO0 未断开 | 拔掉 IO0 接地线，重新上电 |
| `COM10` 不存在 | CH340 未插好 / 用了纯供电线 | 换数据线，设备管理器看到 `USB-SERIAL CH340 (COM10)` 且无感叹号 |
| 编译报找不到 `idf.py` | 直接用了 `export.ps1` | 按第 4 节手动设环境变量 |

---

## 6. 首次配网

1. 上电后若 NVS 里没有 WiFi 账号，固件开热点 **`IR-Console-2038`**（无密码，开放网络，仅配网期存在）
2. 手机/电脑连该热点 → 浏览器打开 **`http://192.168.4.1`**
3. 「设置 → WiFi」填 SSID / 密码 → **保存并连接**
4. 连上后配网热点自动关闭，页面会断开，属正常现象
5. 回到家里 WiFi，用板子新 IP（`http://192.168.31.129`）打开页面

也可以用串口命令配网（注意明文密码会留在串口日志里）：

```
wifi SuperFast 你的密码
```

> 连续 3 次连不上已保存的 WiFi 时会重新开配网热点，方便改密码。

---

## 7. 页面使用

四个页签：

| 页签 | 用途 |
|---|---|
| **录制** | 填名字 → 开始录制 → 20 秒内遥控器按一下 → 自动落库（失败/超时会提示） |
| **按键库** | 每条记录显示段数、时长、载波；可「重放」「改名」「波形」（展开原始脉宽）「删除」 |
| **定时** | 步骤编辑器：每行选一个按键 + 「次数」+ 「间隔（秒）」，可加最多 6 步；再选时间、每天/每周 → 添加。列表显示 `开关电热毯×1·2s → 除螨×2` 这样的执行序列，可停用/启用、删除 |
| **设置** | WiFi 扫描与修改、手动校时、系统信息（IP/RSSI/引脚/堆/运行时长）、重启 |

录制小贴士：10~30cm 正对接收头，**短按一下**即可，不要长按（长按产生的重复帧段数太少会被当作噪声丢弃）。

---

## 8. 串口命令（115200）

| 命令 | 说明 |
|---|---|
| `status` | WiFi 状态、IP、时间、红外引脚、记录数、空闲堆 |
| `list` | 列出所有记录（槽位 / 名字 / 段数 / 毫秒） |
| `sched` | 列出定时任务及每个步骤（槽位名字 / 次数 / 间隔） |
| `play <slot>` | 回放指定槽位，例如 `play 1` |
| `del <slot>` | 删除指定槽位 |
| `wifi <ssid> <pass>` | 保存 WiFi 并立即重连 |
| `cal` | 重新跑引脚标定（见 11 节限制） |
| `reboot` | 重启 |

---

## 9. HTTP 接口

所有写操作都用**查询参数**（不是 JSON body），中文/特殊字符请做 percent-encoding（一个汉字编码后占 9 个字符）。

### 9.1 读

| 方法与路径 | 返回 |
|---|---|
| `GET /` | 单页 UI（内嵌在固件里，25KB） |
| `GET /api/status` | 见下方示例 |
| `GET /api/records` | `{"items":[{"slot":1,"name":"电视电源","segments":67,"freq":38,"ms":68,"updated":1797853719}]}` |
| `GET /api/record?slot=1` | 单条记录 + `dur` 原始脉宽数组（分块发送） |
| `GET /api/learn` | 录制状态：`idle` / `armed` / `saved` / `timeout` / `full`；`saved` 时附带 `slot`、`segments`、`ms` |
| `GET /api/schedules` | 定时任务列表，每条含 `steps` 数组（`slot` / `name` / `repeat` / `gap`） |
| `GET /api/scan` | 扫描附近 WiFi（约 2 秒） |

`/api/status` 示例：

```json
{
  "state": "online", "ssid": "SuperFast", "ip": "192.168.31.129", "rssi": -43,
  "ap": "IR-Console-2038", "time": 1797854148, "time_valid": true,
  "now": "2026-12-21 19:55:48", "heap": 191244, "uptime": 7,
  "tx_ready": true, "rx": 14, "tx": 4, "records": 2, "schedules": 0, "learn": "idle"
}
```

### 9.2 写

| 方法与路径 | 参数 | 说明 |
|---|---|---|
| `POST /api/learn` | `name` | 进入录制（20 秒窗口）；捕获后由 `GET /api/learn` 落库并返回 `saved` |
| `POST /api/play` | `slot`、`repeat`（1~10，默认 1） | 回放 |
| `POST /api/rename` | `slot`、`name` | 改名 |
| `POST /api/schedule` | `id`（-1 新建）、`days`、`hour`、`minute`、`enabled`、`steps` | 新建/修改定时任务。`steps` 格式：`槽位x次数x间隔毫秒`，多步用逗号分隔，例如 `2x2x1000,6x1x1500`；也兼容只传 `slot` 的旧写法（视为一次触发） |
| `POST /api/wifi` | `ssid`、`pass` | 保存并重连（成功入网后配网热点自动关闭） |
| `POST /api/time` | `epoch` | 用设备时间校准板子（Unix 秒） |
| `POST /api/reboot` | — | 重启（0.5 秒后执行，先回响应） |
| `DELETE /api/record?slot=N` | `slot` | 删除按键记录 |
| `DELETE /api/schedule?id=N` | `id` | 删除定时任务 |

`days` 是位图：`bit0=周日, bit1=周一 … bit6=周六`，`127` 表示每天。

示例：

```bash
curl -X POST "http://192.168.31.129/api/play?slot=1"
# 每天 19:30：先按一次（间隔 2 秒）再按两次
curl -X POST "http://192.168.31.129/api/schedule?days=127&hour=19&minute=30&enabled=1&steps=2x1x2000,6x2x1000"
curl -X DELETE "http://192.168.31.129/api/record?slot=0"
curl -X POST "http://192.168.31.129/api/time?epoch=$(date +%s)"
```

---

## 10. 数据存储（NVS）

| 命名空间 | 键 | 内容 |
|---|---|---|
| `ircfg` | `rx`、`tx` | 引脚标定结果（int8，-1 = 未定） |
| `ircfg` | `ssid`、`pass` | **旧固件**的 WiFi 凭据，仅作迁移时的一次性兜底读取 |
| `wifi` | `ssid`、`pass` | 当前 WiFi 凭据 |
| `irrec` | `mask`、`r00`~`r15` | 记录位图 + 每条一个 blob（约 445 字节） |
| `irsched` | `mask`、`s0`~`s7` | 定时任务位图 + 每条一个 blob（含最多 6 个步骤：槽位/次数/间隔，以及 `last_day` 防止同一天重复触发）。旧版单键格式（ver1）读取时自动迁移为「1 步 ×1 次」 |

NVS 分区只有 24KB，所以上限固定为 **16 条记录 × 200 段** 与 **8 条定时任务**。删除记录后槽位会被后来的记录复用。

---

## 11. 已知限制与排障

| 现象 | 原因 / 处理 |
|---|---|
| 点录制一直超时 | ① 遥控器要短按、10~30cm 正对接收头；② 先看串口有没有 `[ir] RX #n 67 段`，没有则是接收头/引脚问题；③ 运行中 `cal` 只能验证接收脚 |
| 串口报 `rmt_receive: signal_range_min_ns too big` | 接收毛刺滤波阈值超过硬件上限（约 3.18µs），本固件已固定为 1µs，旧版本升级即可 |
| 页面能开但接口报「名字不能为空」 | 旧版本 query 缓冲过小，长中文名会被截断；当前版本已放宽到 256 字节 |
| 断电重启后定时任务不触发 | 没有 RTC，重启后要等 NTP 校时或手动校时；`time_valid=false` 期间调度器直接跳过 |
| 定时任务同一天重复触发 | 不会，`last_day` 已持久化；但同一分钟内新建任务是立即生效的 |
| 定时任务只发了一次，设备没反应 | 设备待机时第一下可能只唤醒：把该步骤「次数」改成 2（间隔 1 秒），或拆成「唤醒 → 功能键」两个步骤 |
| 组合任务里第二步没生效 | 第一步到第二步的间隔就是第一步的「间隔」值，空调类设备可调到 2~3 秒再试 |
| 单步次数/间隔上限 | 次数 1~10，间隔 100~20000 ms（越界会被夹到范围内），每任务最多 6 步；执行期间同一时刻的其它任务会排队（队列 4） |
| 运行中 `cal` 找不到 TX | 标定阶段二需要用 RMT 接收通道自收，而运行中的 ir_core 已占用 RMT 接收中断，因此只能验证 RX。需要重标 TX 时：清空 NVS 中的 `ircfg` 再重启走首次标定 |
| 460800 烧录中断 | 见 5.4，固定用 115200 |
| 手机相机看不到发射管亮 | 940nm 红外 + 手机 IR-cut，看不到是正常的；用串口回环（`[ir] RX #n`）判断是否真的发射 |
| 换路由器后连不上 | 连续 3 次失败会自动开 `IR-Console-XXXX` 热点，按第 6 节重配 |
| HTTP 无鉴权 | 服务只做局域网使用，未做 token；如需暴露到公网请自行加反向代理与鉴权 |
| 记录/任务已满 | 上限 16 / 8，界面对应接口会返回错误提示，删掉不用的再录 |
| 串口输入偶尔少第一个字符 | 空闲时 CPU 在 light sleep，UART 不采样，靠 RX 脚电平唤醒 | 重新输入一次；或 menuconfig 关掉 `IR_LIGHT_SLEEP`（电流会回到 ~120mA） |
| 空闲时串口不再一直刷 `[ir] RX #n` | 只有录制窗口内和发射后 30ms 内保持唤醒，其余时间 RMT 暂停采样 | 正常现象；录制、回放自收回环都不受影响 |
| 页面打开比之前慢一两百毫秒 | WiFi 在 modem sleep 下按 DTIM 周期收包 | 低功耗的固有代价，可把 `listen_interval` 调回 1 |

---

## 12. 实测验证记录（2026-12-21）

| 项目 | 方法 | 结果 |
|---|---|---|
| 烧录 | esptool 115200 + hash 校验 | 930,640 字节，`Hash of data verified` |
| WiFi 联网 | 热点配网填 SuperFast | 入网 `192.168.31.129`，RSSI −43 dBm |
| NTP 校时 | 联网后自动 SNTP | `time_valid=true`，与真实时间一致 |
| 端口服务 | `GET /` | 200，25,620 字节，页面正常渲染 |
| 录制 | `POST /api/learn` + 遥控器按键 | 落库 `电视电源`：67 段 / 68 ms |
| 回放 | `POST /api/play` + 串口光学回环 | 发 2 次 → 恰好 2 次 67 段回环，确认实际发光 |
| 定时任务 | 设 90 秒后触发 | `[sched] 19:51 触发 #0 → 记录槽 1` + 回环帧 |
| 组合定时（多步/重复） | 2 步：槽2 ×2 → 槽6 ×1，间隔 1000 ms | 串口时序 52.95s / 54.01s / 55.08s，间隔 1.06s、1.07s，3 次全部回环 |
| 掉电保持 | 重新烧录/重启后查询 | 两条记录仍在（NVS 未被覆盖） |
| 改名 | `POST /api/rename`（中文名） | 正常 |
| 低功耗固件烧录 | esptool 115200 + hash 校验 | 956,032 字节，`Hash of data verified` |
| 电源管理启动 | 串口启动日志 | `[pm] 电源管理已开启：160/40MHz + 自动 light sleep` |
| 页面 / 接口延迟 | `GET /`、`GET /api/status` | 首页 127 ms；空闲后首包 212~359 ms（DTIM 收包造成） |
| 录制 + 回放自环 | `POST /api/learn` + `POST /api/play`（自发自收） | 落库 67 段 / 68 ms，串口 `[ir] RX #1 67 段` |
| 定时触发（新固件） | `POST /api/schedule` 单步任务 | `[sched] 20:48 触发 #2` + 回环 67 段 |
| 空闲串口输入 | 空闲 12 s 后裸发 `list`，重复 3 次 | 3/3 正常，首字符未丢 |

---

## 13. 目录结构

```
ir-console/
├─ README.md                  # 本文档（当前固件）
├─ ir-firmware/               # ★ 当前项目（ESP-IDF）
│  ├─ HARDWARE.md             # 开发板硬件说明与实测扫描记录
│  ├─ images/                 # 实物图与页面截图
│  ├─ CMakeLists.txt
│  ├─ partitions.csv          # nvs 24KB + phy_init + factory 1.5MB
│  ├─ sdkconfig / sdkconfig.defaults
│  └─ main/
│     ├─ main.c               # 启动流程、串口命令、延时重启
│     ├─ ir_core.c/.h         # RMT 原始波形采集 / 回放 / 录制状态机
│     ├─ ir_store.c/.h        # 记录 NVS 持久化（16 条 × 200 段）
│     ├─ ir_sched.c/.h        # 定时任务（每天 / 每周，15 秒轮询）
│     ├─ wifi_mgr.c/.h        # STA + 配网热点 + NTP
│     ├─ web_server.c/.h      # HTTP 路由（查询参数，零外部依赖）
│     ├─ index.html           # 单页 UI（编译时内嵌进固件）
│     ├─ ir_probe.c/.h        # 首次开机引脚标定
│     └─ Kconfig.projbuild    # menuconfig：WiFi 默认值、引脚默认值
├─ firmware-backup/           # 出厂固件整片备份（4MB）与还原说明
├─ ir-bridge.js / index.html  # 【遗留】旧 PC 桥接方案，与本固件不兼容
```

---

## 14. 重新编译后需要做的事

- 只改 `main/` 下代码或页面：按第 4、5 节编译 + 烧 `0x10000`，NVS 数据全部保留。
- 改过 `partitions.csv`：必须补烧 `0x8000` 分区表，且最好整片擦除后重配 WiFi（`esptool erase-flash` 会清掉引脚标定，需重新走首次标定）。
- 改了 `main/index.html`：无需额外构建步骤，`EMBED_TXTFILES` 会自动重新生成 C 数组。

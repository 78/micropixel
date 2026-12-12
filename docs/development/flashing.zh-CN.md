# Host 固件构建与烧录指南

本文说明如何构建和烧录 Metalio-Claw4（ESP32-P4）产品固件，以及 ESP-Mosaico、Candis（ESP32-S31）、
ESP32-S3-BOX-3、立创开发板 SZPI ESP32-S3 和 M5Stack CoreS3 固件。以下命令均在仓库根目录执行。

## 1. 准备环境

需要以下工具链：

- ESP-IDF 6.1，固定版本见 `tools/ci/firmware-sources.json`；
- WASI SDK 33，设置 `WASI_SDK_PATH` 或 `WASI_CLANG`；
- 固定 WAMR submodule 构建的 `wamrc`，输出 AOT v6；P4/S31 使用 RISC-V，S3 使用 Xtensa；
- Python 3，依赖见根目录 `requirements-dev.txt`。

初始化子模块：`git submodule update --init --recursive`。上游 WAMRC 的版本字符串不足以证明 AOT 兼容性。

内置字体的 `font_builtin_latin_*.c`、TTF/WOFF 源文件和许可证已随仓库提供。
Host 直接编译预生成的 C 文件，字体检查只用 Python，不需要 Node.js/npm，也不联网下载字体转换器。
只有更新字体输入时才需重新生成，见[内置字体构建](language-fonts.zh-CN.md#内置字体构建)。

每个新终端都必须先激活 ESP-IDF；`export.sh` 会设置 `IDF_PATH` 并切换到匹配的 Python 环境：

```sh
source /path/to/esp-idf/export.sh
export WASI_SDK_PATH=/path/to/wasi-sdk
export WAMRC=/path/to/wamrc
python3 -m pip install -r requirements-dev.txt
```

确认 ESP-IDF 主版本为 6.1：

```sh
idf.py --version
```

底层 build/flash/monitor 参数由 `tools/firmware.py` 和 `tools/firmware_profiles.json` 统一管理。日常仍使用
每块板的短 shell 入口；查看当前 profile 及其能力：

```sh
python3 tools/firmware.py list
```

## 2. 识别目标设备

使用可传输数据的 USB 线连接开发板。macOS 上先列出 USB 串口：

```sh
ls /dev/cu.usbmodem*
```

选择候选端口，再读取芯片型号和 MAC：

```sh
export P4_PORT=/dev/cu.usbmodemXXXX
python -m esptool --port "$P4_PORT" chip-id
```

统一烧录入口默认使用 `P4_BAUD=2000000`；需要为特殊 USB 链路降速时，可在根目录 `.env` 或当前环境中
覆盖该值。

只有输出 `ESP32-P4` 的端口才可用于烧录。同时连接多台设备时，必须在每次烧录前记录 MAC，
不能只根据 `/dev/cu.usbmodemXXXX` 的名称判断设备。USB 重新枚举后，同一个端口名可能指向另一台设备。

如果同一块板出现多个 CDC 端口，以 `esptool` 能识别为 ESP32-P4 的 USB Serial/JTAG 端口
为准。所有端口都无法连接时，检查数据线和供电，并按开发板的操作说明进入下载模式。

## 3. 日常增量构建和烧录 Host

修改 Host C/C++ 后使用：

```sh
bash tools/p4.sh build-host
bash tools/p4.sh flash-host "$P4_PORT"  # 只有一台 P4 时可省略端口
bash tools/p4.sh monitor "$P4_PORT"     # 持续查看串口；Ctrl+] 退出
```

`build-host` 不构建 Guest、不运行 unittest，也不执行 `fullclean`。`flash-host` 只烧录已经构建好的 Host
固件，不触发 Host 或 Guest 构建，也不写 `app_store`，所以保留已安装 App。`monitor` 使用已有 Host ELF 和固件 console
波特率，不触发构建、烧录、擦除或测试。只有确实需要丢弃 Host 构建缓存时才运行：

```sh
bash tools/p4.sh fullclean-host
```

## ESP32-S31 / ESP-Mosaico

同一 Host 镜像通过 eFuse `USER_DATA` 的前 16 位识别硬件版本（高字节 major、低字节 minor），
遵循[官方 BSP](https://github.com/esp-mosaico/esp-mosaico-bsp/blob/master/components/esp-mosaico-bsp/onboard/esp_mosaico.c)
的版本规则，在初始化板级 GPIO 前完成识别。未知或未写入的版本拒绝启动，不猜测引脚，也不写 eFuse。

| 硬件版本 | LCD RST / CLK | 板载 I²C SDA / SCL | codec 电源控制 | 状态 LED |
| --- | --- | --- | --- | --- |
| v1.0 (`0x0100`) | 42 / 44 | 0 / 1 | GPIO56 | GPIO3 |
| v1.1 / v1.2 (`0x0101` / `0x0102`) | 44 / 42 | 56 / 3 | 无独立控制 | 不注册 |

触摸、BMI270、两颗 BMM150、BQ27220 和 ES8311 共用对应版本的板载 I²C。
扩展口 SDA0/SCL1 保持保留：v1.0 与板载共用，v1.1/v1.2 是独立布线；当前未初始化扩展 I²C 总线，
也不把这两个引脚公开为 Guest GPIO。System Information 显示实际识别到的版本。

ESP-Mosaico 使用 ESP32-S31 target 和独立 build 目录。工具自动传入当前 ESP-IDF 要求的
`--preview` 参数；该参数不表示 MicroPixel 板型支持等级。

```sh
bash tools/s31.sh build-host
bash tools/s31.sh build-release  # 发布用：Host + Blocks/Snake/Tilt/Demo + 完整浏览器镜像
bash tools/s31.sh flash-host /dev/cu.usbmodemXXXX
bash tools/s31.sh monitor /dev/cu.usbmodemXXXX
bash tools/s31.sh monitor /dev/cu.usbmodemXXXX --reset  # 从应用启动开始抓日志
python3 tools/micropixel --transport usb --port /dev/cu.usbmodemXXXX screenshot --output screenshot.jpg
bash tools/s31.sh build-null
bash tools/s31.sh fullclean-mosaico  # 仅在需要重建 S31 配置时使用
```

只有一台匹配的 S31 时可以省略端口，也可用 `S31_PORT` 指定；默认 `S31_BAUD=460800`。`s31-null` 是依赖
方向编译门禁，没有 flash 或 monitor 能力。

`build-release` 生成 `build/host-esp32s31-mosaico/micropixel-full.bin`，供在线烧录页使用。完整镜像中的
App Store 固定包含 SDK Demo、Snake、Maze Evil、Blocks、Tilt、Jump Jump 和 Gravity Balls 七个集成 App；生成器从 ESP-IDF 的
`flasher_args.json` 读取 S31 的 16 MiB Flash 容量并拒绝任何越界区域。

ESP-Mosaico 板载 Type-C 连接的是 USB 2.0 HS OTG，而不是左侧模块接口引出的 USB Serial/JTAG。Host
固件在平台启动时初始化 TinyUSB CDC 控制台，因此应用启动后 Type-C 会重新枚举并可通过同一接口查看日志；
左侧 USB Serial/JTAG 仍保留为次输出。ROM 下载态与应用 TinyUSB 态使用不同 USB 描述符，macOS/Linux
设备节点可能随重枚举变化，不要把 `/dev/cu.usbmodem*` 或 `/dev/ttyACM*` 名称写死在自动化中。

MicroPixel 应用 CDC 实现 BSP 的 DTR/RTS 自动下载握手。`flash-host` 识别应用 USB 产品名后请求芯片进入
ROM，随后按同一 USB 物理位置等待 ROM 产品名并在同一个 esptool 连接中完成芯片校验和写入。这里刻意不在
写入前单独运行 `chip-id`：rev0 S31 的一次性 ROM 下载状态会被探测连接关闭时的控制线变化消耗掉。该闭环已
在 macOS 真机验证；首次烧录、应用固件损坏或应用 CDC 未启动时，仍需按板卡说明手动进入 ROM 下载模式。

当前 `esp-mosaico` 第一阶段 profile 已接入 CO5300 显示、`78/esp_lcd_touch_cst92xx` 中断触摸组件、ES8311 音频、
BMI270、双 BMM150、BQ27220 主动刷新、GPIO57 关机输出/Function Button、v1.0 状态 LED、白名单扩展 GPIO、板级 3V3
电源、共用 Runtime、BundleFS、native Wi-Fi、共享 App Hall/Status Layer 和 PPA/DMA2D
转场；RGB565/QSPI 只作为板级 presentation boundary，正常刷新和转场不使用 CPU 整图逐像素换序。
外部 128 MiB SPI NAND 作为第二个 BundleFS 承载下载的 App：NOR `app_store` 只保留系统组件和出厂 App，
`flash-apps`/`flash-all` 仍只写 NOR 镜像；NAND 首次启动若含非 BundleFS 内容（例如出厂 FAT 镜像）或
块大小不同的旧 BundleFS，会被自动格式化为 4 KiB 块的 BundleFS v3（NAND 上已安装的 App 需要
重新安装），之后通过 `micropixel app install` 安装的 App 落在 NAND，升级出厂 App 会把它迁到
NAND 并清退 NOR 上的旧副本。Catalog 损坏的 NAND 不会被自动格式化：系统设置 → Manage Apps 顶部会显示
"Extension storage is damaged"，点击并确认后格式化；期间下载的 App 回退到 NOR。NAND 探测失败只会在
日志里提示 `SPI NAND App store unavailable`，设备退化为只使用 NOR。Manage Apps 按 System /
Extension 两个存储分组列出 App 并分别显示容量。麦克风采集与模块发现仍未纳入当前范围；传感器轴向/磁校准和电源时序必须按下方
真机清单验收。

第一阶段真机验收至少包括：静置/六面翻转检查加速度方向，绕三轴转动检查陀螺仪符号，两颗磁力计分别
读取且无串址；电池供电空闲达到设定时间后，Host 停止 App 并请求整机关机，短按 POWER 应重新开机。
Power Management 显示 Auto power off，默认 5 分钟，可选 1/5/10/30 分钟或关闭；原有超时设置继续使用，
外接供电或供电状态未知时不自动关机，OTA 期间拒绝关机并重置计时。GPIO57 是开漏关机输出，
正常运行保持高阻，不注册按键中断或作为休眠唤醒源；Demo Input 页中 Function Button 产生 Confirm
down/up 且 pressed/released 状态同步；v1.0 的 Demo Devices 页选择 `Orange status LED` 后，TOGGLE 可点亮/熄灭且
退出页面恢复熄灭，v1.1/v1.2 不应列出该 LED；插拔 Type-C/VIN 时电池与外部供电状态在 2 秒级更新；逐根检查公开 GPIO 不与显示、
触摸、音频、电源和调试脚冲突。
如果 ESP-IDF preview 自身出现源码/header 不同步，应更新或重装对应 SDK，不在项目仓库中修补本机 IDF。

## ESP32-S31 / Candis

Candis 与 ESP-Mosaico 同为 ESP32-S31 target，使用独立的 `candis` profile、独立的板级
[`sdkconfig.candis.defaults`](../../firmware/espressif/sdkconfig.candis.defaults)和分区表
`partitions.s31.csv`。

```sh
bash tools/s31.sh build-host candis
bash tools/s31.sh flash-host candis /dev/cu.usbmodemXXXX
bash tools/s31.sh monitor candis /dev/cu.usbmodemXXXX
bash tools/s31.sh monitor candis /dev/cu.usbmodemXXXX --reset  # 请求复位后监听应用 CDC
python3 tools/micropixel --transport usb --port /dev/cu.usbmodemXXXX screenshot --output screenshot.jpg
bash tools/s31.sh fullclean-host candis  # 仅在需要清除 Candis 构建缓存时使用
```

`build-host`、`flash-host`、`monitor` 和 `fullclean-host` 的第一个参数是板名，省略时为 ESP-Mosaico。
默认构建目录为 `build/host-esp32s31-candis`，可用 `CANDIS_HOST_BUILD_DIR` 指定。
只有一台设备且应用 USB 产品名为 `MicroPixel Candis` 时，可以省略端口。Candis 与 ESP-Mosaico
共用 ROM 产品名 `ESP32-S31`。处于下载模式或使用通用 USB 串口时，用位置参数或 `CANDIS_PORT`
指明已确认的设备。工具在打开端口前核对应用 BIN 的板型、镜像完整性及配套 ELF 的 SHA-256。
旧版镜像通过其固件目标名和 USB 产品名识别板型。默认 `CANDIS_BAUD=460800`。
Candis 应用的 USB 串号取自六字节出厂 MAC。从旧固件升级后，按串号保存的端口路径可能变化，可在原 USB 物理位置重新选择端口。

板载 USB-C 连接的是 USB OTG，没有 UART0 下载。应用模式下，`flash-host candis` 通过 DTR/RTS
握手请求切换到 ROM 下载，并跟随同一 USB 物理位置。系统未提供位置时，工具等待应用口消失，
在枚举窗口内只接受唯一新增的 ROM 口。首次烧录或应用固件无法启动时，按住 BOOT 再给 PWRON 上电进入 ROM 下载。
如果应用串口断开后一直没有枚举 ROM 串口，重新插拔板载 USB-C 后再识别端口。
默认监视命令直接监听 CDC；需要主动复位时使用 `--reset`。应用 CDC 重新枚举前的输出可能缺失。

UART0 焊盘在启动后用作 Dock 的 I²C 总线，不能同时接串口。`monitor`、`esptool` 和
`micropixel` 本地控制共用同一个 CDC 端口，同一时刻只能有一个程序打开它。

### 首版的行为边界

- **TF 卡**：卡槽在每次 Dock 接入时读一次，App Store 的存储集只在开机时发布一次。开机时 Dock 已接好、
  卡已插好，这张卡才会成为 App Store 的存储。开机时卡槽为空，之后在 Dock 保持连接的情况下插卡不会
  重新识别；重新接上 Dock 或重启才可以。开机后才接入的 Dock 上的卡可以挂载，但不会成为 App Store 的
  存储，日志为 `card ready, but the App Store keeps the storage set published at boot`。
- **运输模式**：长按 PWRON 1.5 秒弹出电源菜单，选择运输模式后固件先清 TG28-ESP 的 `BATFET_pwroff_en`
  （REG12 bit 3）再软关机，电池与系统断开（厂商数据约 40 µA）。清这一位失败时固件照常关机，但电池仍然
  接入，关机电流是普通关机的值。日志用 `battery isolated for storage` 和
  `transport mode ends as an ordinary power-off; the battery stays connected` 区分两种结果。

## ESP32-P4 / 酷世DIY ESP32-P4C5 4.3 寸

板载 ESP32-P4 v3.x（400 MHz）、16 MiB Flash、480x800 ST7102 MIPI-DSI 屏、ST7123 触摸、ES8311 音频输出、
AXP2101 电源管理和 ESP32-C5 Wi-Fi 协处理器（SDIO Slot 1：CMD19/CLK18/D0-D3 14-17，复位 GPIO54）。
屏幕方向在编译期选择，竖屏与横屏是两个独立 profile 和 OTA target：

```sh
python3 tools/firmware.py ksdiy-p4c5 build                 # 竖屏 480x800
python3 tools/firmware.py ksdiy-p4c5-landscape build       # 横屏 800x480
python3 tools/firmware.py ksdiy-p4c5 flash-built --port /dev/cu.usbmodemXXXX
python3 tools/firmware.py ksdiy-p4c5 monitor --port /dev/cu.usbmodemXXXX
```

Windows 使用 `pwsh tools/firmware.ps1 build-host -Board ksdiy`（横屏为 `-Board ksdiy-landscape`）。

LSM6DS3/LSM6DS3TR-C 复用 SDA=7、SCL=8 的 I²C0 总线，自动探测 0x6A/0x6B；
启动时检测成功后注册内置加速度计和陀螺仪，供现有 Sensor Service 使用。
采样由共享 I²C executor 串行执行；应用停止采样时分别关闭两个传感器通道。
输出单位为 m/s² 和 rad/s。加速度计和陀螺仪统一按板载安装方向映射 X=-原Y、Y=-原X、Z=-原Z。
竖屏使用上述方向修正后的轴，横屏在此基础上映射 X=-Y、Y=X；
实际安装方向应在板上使用 SDK Demo 和 Tilt 验证。
寄存器采样率和灵敏度遵循 [ST 数据手册](https://www.st.com/resource/en/datasheet/lsm6ds3tr-c.pdf)。

ST7123 使用 GPIO23 低有效 INT：边沿触发读取，每 10 ms 检查 INT 电平以恢复漏边沿或队列满后的报告。
INT 表示报告就绪，并非手指按下状态；已排队的中断报告不能因 INT 已恢复高电平而丢弃。
无坐标报告遵循 ST7123 原驱动的松手语义；手指 ID 从同一报告的槽位读取，不能依赖已消费的触点数量。
真机需验证长按、连续拖动、多指交替，以及同时采样 IMU 时的触摸稳定性。

`app_store` 与 16 MiB S3 板相同，为 `0x800000` 起始的 8 MiB（`partitions.p4-16mb.csv`）。屏幕、背光、
AXP2101 电源轨和 ST7123 触摸由 `kevincoooool/ksdiy_p4c5_bsp` 初始化（`CONFIG_KSDIY_P4C5_LCD_RGB888`）；
ST7123 驱动为 `kevincoooool/esp_lcd_touch_st7123 ~1.0.2`（上游 1.0.2 的修复分支：多点 track ID、报告数边界、
INT 上拉），由 BSP 1.3.3 引入。竖屏直接扫描 LVGL 的两块
RGB888 帧缓冲；横屏由 LVGL 适配器每次刷新用 PPA 旋转 90 度，Guest 走合成路径，截图不可用。App Hall 使用
Cover Flow 卡片（`HallSceneLayout::cover_flow`），没有 PPA 过渡动画。

语言字体包由 Control 服务下发，默认连接 `quic.micropixel.ai:443`，无需额外配置 endpoint；
Control 服务不可达时选择语言会在 30 秒后静默失败。字体安装在
`app_store`（zh-CN 约 2 MiB）。摄像头、麦克风、按键、TF 卡和 PMIC 电源键尚未接入。

## ESP32-S3 / ESP32-S3-BOX-3、立创 SZPI、M5Stack CoreS3 与 SenseCAP Watcher

BOX-3 配置固定使用 40 MHz SPI、40 行内部 SRAM partial buffer 和双缓冲：

```sh
bash tools/s3.sh build-host box3
bash tools/s3.sh build-release box3  # Host + Blocks/Snake/Tilt/Demo + 完整浏览器镜像
bash tools/s3.sh flash-all box3 /dev/cu.usbmodemXXXX
bash tools/s3.sh monitor box3 /dev/cu.usbmodemXXXX --reset
```

`build-release` 生成 `build/host-esp32s3-box-3/micropixel.bin` 和 `micropixel-full.bin`；完整镜像包含
四个 Xtensa AOT App。`flash-all` 烧录 Host 和对应的 8 MiB `app_store` 内容。烧录入口会先确认端口连接的是
ESP32-S3，默认使用原生 USB Serial/JTAG。

立创 SZPI ESP32-S3 使用 35 行内部 SRAM 双绘制缓冲及内部 SRAM RGB565 传输缓冲，为网络与加密保留更多
内部内存。SZPI 支持在 30–40 行之间调整，其他 S3 板仍保持各自配置；Xtensa Guest 基线不变，板级显示、
触控与传感器接线由独立 profile 提供：

```sh
bash tools/s3.sh build-host szpi
bash tools/s3.sh flash-host szpi /dev/cu.usbmodemXXXX
bash tools/s3.sh monitor szpi /dev/cu.usbmodemXXXX --reset
```

M5Stack CoreS3 使用 Quad PSRAM、ILI9342C/FT6336U、AW88298 和 AXP2101/AW9523 板级组合。
显示使用 40 行内部 SRAM 双缓冲及内部 SRAM RGB565 传输缓冲，禁止直接从 PSRAM 做 SPI LCD DMA。
这是对 Quad PSRAM DMA underflow 的板级规避；SPI LCD 的错误事务回收仍需要底层驱动正确处理，
不能通过增大 LVGL 锁超时解决。远程安装验收需同时覆盖下载、安装写入、取消和断线后重新开机：

```sh
bash tools/s3.sh build-host cores3
bash tools/s3.sh flash-host cores3 /dev/cu.usbmodemXXXX
bash tools/s3.sh monitor cores3 /dev/cu.usbmodemXXXX --reset
```

Seeed Studio Wio Tracker L2（DVT）使用 ESP32-S3、16 MiB Flash 和标准 S3 的 8 MiB
`app_store`。NV3031B 面板通过 MADCTL 以 320×240 横屏显示。已安装 MicroPixel 的板可先用
`tools/micropixel --transport usb --port PORT device status` 核对板型，再按 MAC 核对烧录端口。

```sh
bash tools/s3.sh build-host wio
bash tools/s3.sh flash-host wio /dev/cu.usbmodemXXXX
bash tools/s3.sh monitor wio /dev/cu.usbmodemXXXX --reset
```

SenseCAP Watcher 是 412×412 圆形屏（SPD2010、QSPI），圆形几何由 `square_412` profile 提供：共享布局按
内接正方形收敛，顶部标题栏与下拉状态面板按圆内可用区域摆放，Host 侧不使用板级条件编译。触摸中断接在
扩展芯片 P0.5 上，Host 只能在任务中 10 ms 轮询，因此 `esp_lcd_touch_spd2010` 使用
`firmware/espressif/patched_components/` 下的本地副本，两处补丁及移除条件见该目录 README。旋钮接
GPIO41/42：单击确认、双击返回、长按关机。

后置 Grove IIC 口（J2）在电路上就是控制总线本身，不是第二条总线：扩展芯片、编解码器和该口共用
GPIO47/48。口上接 BMI270 模块即得到加速度计与陀螺仪，启动时探测一次、识别到才注册对应通道，空口只多
一次探测且不影响其它服务（倾斜操控类的 App 会自行判断有无该设备）。模块地址须为 0x69（驱动常量）；
把 SDO/SA0 拉低变成 0x68 的模块探测不到，也不会报错。

```sh
bash tools/s3.sh build-host watcher
bash tools/s3.sh build-release watcher   # Host + 七个集成 App + 完整浏览器镜像
bash tools/s3.sh flash-all watcher /dev/cu.usbmodemXXXX
bash tools/s3.sh flash-host watcher /dev/cu.usbmodemXXXX
bash tools/s3.sh monitor watcher /dev/cu.usbmodemXXXX --reset
```

Watcher 有 32 MiB Flash：`app_store` 与其它 S3 板保持相同的 `0x800000` 起始，但扩展到 24 MiB
（`partitions.s3-watcher.csv`），所以它的 App Store 镜像单独生成在
`build/esp32s3-apps-watcher/app-store.bin`，与非 Watcher 的 8 MiB 镜像不通用。
`sdkconfig.s3-watcher.defaults` 打开 ESP-IDF 实验特性、禁用 QSPI Flash 模式自动探测并启用双控制台。

圆屏真机验收至少包括：标题栏与下拉面板完全落在圆内、不被边框遮挡；旋钮滚轮选择与左右滑动落在同一张
卡片上，释放后停在卡片上；设置和更新按钮都能被选中；顶部时间在宽数字下不换行；触摸在 10 ms 轮询下
不丢按下/抬起，也不出现空帧自触发。

`build-release`、`flash-apps` 和 `flash-all` 同样接受 `szpi` 或 `cores3`；不写 `BOARD` 时保持原行为，默认
操作 BOX-3。原有带 `-szpi`、`-cores3` 后缀的命令仍是兼容别名。

新板第一次接入必须先烧一次 `app_store`（`flash-all` 或 `flash-apps BOARD PORT`）。只 `flash-host` 的
新板 `app_store` 分区是空白 flash，Host 启动会打印 `App Store catalog scan failed`，
`micropixel app list` 返回 `count=0, storeUsedBytes=0`，此时 `app install`/`run` 的 Bundle 上传会长时间
挂起而没有明确错误。BOX-3、SZPI 和 CoreS3 共享 `build/esp32s3-apps/app-store.bin`，`flash-apps` 不区分板型；
Watcher 使用 24 MiB 几何，必须用 `build/esp32s3-apps-watcher/app-store.bin`，两者不能互换。

各板固件发布使用同一 `PROJECT_VER`，逐个生成 OTA `micropixel.bin` 与浏览器完整镜像
`micropixel-full.bin`。

Remote Control 默认连接 `quic.micropixel.ai:443`，开发者编译和正式发布均无需额外配置 endpoint。
Kconfig、POSIX/Windows 入口与 `tools/firmware.py` 使用相同默认值，复用构建目录时也会更新旧的空地址。
自建服务可通过 `MICROPIXEL_REMOTE_CONTROL_HOST` 和 `MICROPIXEL_REMOTE_CONTROL_PORT` 覆盖；本地服务
使用 8443 时需显式设置端口。显式将 HOST 设为空可构建离线固件，`build-release` 还需设置
`MICROPIXEL_RELEASE_ALLOW_OFFLINE=1`。TLS 策略保持原样：默认 `MICROPIXEL_REMOTE_CONTROL_ALLOW_UNVERIFIED_TLS=y`，
跳过证书链和主机名校验，CA 默认为空；显式关闭该选项时仍需提供对应 CA。构建命令：

```sh
bash tools/p4.sh build-release
bash tools/s31.sh build-release
bash tools/s3.sh build-release box3
bash tools/s3.sh build-release szpi
bash tools/s3.sh build-release cores3
```

`tools/firmware.py` 直接驱动的 profile（例如 `m5stack-tab5`）也在构建目录生成 `sdkconfig.env.defaults`，
并就地刷新已生成的 `sdkconfig.release`，改配置后无需 `fullclean`。它只读取当前环境变量；仓库根的 `.env`
由 `tools/p4.sh`、`tools/s31.sh`、`tools/s3.sh`、`tools/tab5.sh` 这些 shell 入口加载，Windows 上由
`tools/firmware.ps1` 加载。两边的规则一致：同名环境变量优先。

发布目录由 Control 服务仓库的 `firmware-release.jsonc` 统一声明（Control API 与官网不在本仓库）。四款 S3
虽共享芯片和 Xtensa Guest 基线（Watcher 的 `app_store` 为 24 MiB 几何），但 Host 镜像不可互换；设备 OTA 使用 Board profile 的 target，在线烧录页由用户
选择具体板型并只用芯片识别做系列校验。固件镜像属于生成物，不提交到 Git；部署网站/API 时必须让配置中的五组
相对路径都可读。

Host 与 Guest App 是两个独立更新通道。只修改固件时执行上面的 `build-host` + `flash-host`；只修改 SDK Demo
时使用产品固件的 USB 本地控制通道增量安装，不进入 ROM 下载态，也不重写 Host：

```sh
python3 tools/micropixel --transport usb --port /dev/cu.usbmodemXXXX \
    app install guest/apps/sdk-demo
```

## M5Stack Tab5（ESP32-P4）

Tab5 使用通用 profile，包装入口是 `tools/tab5.sh`：

```sh
bash tools/tab5.sh build-host
bash tools/tab5.sh flash-host "$TAB5_PORT"   # 只有一台 Tab5 时可省略端口
bash tools/tab5.sh monitor "$TAB5_PORT"      # 默认带 --reset
bash tools/tab5.sh fullclean-host
```

与其他 shell 入口一致，`tools/tab5.sh` 加载仓库根的 `.env` 且同名环境变量优先，Remote Control 端点等
因此照常注入，改 `.env` 后不需要 `fullclean`。直接运行 `python3 tools/firmware.py m5stack-tab5 build`
不会读取 `.env`，需要先把这些变量导出到当前环境。

扩展排针按既有 GPIO Service 暴露：M5-Bus 的 18 根自由 GPIO
（PIN2/4/7/8/9/10/11/13/14/15/16/19/20/21/22/23/24/26）和 ExtPort1 的 G49/G50，设备名为
`M5-Bus PINn (GPIOxx)`、`ExtPort1 Gxx (GPIOxx)`。M5-Bus 的 PIN17/PIN18（G31/G32）是 Host 系统 I²C，
PIN13/PIN14/PIN24（G38/G37/G35）是 SoC strapping 脚（G37/G38 同时是 RXD0/TXD0），名称里带 `strap` 标记；
外接电路不要长期拉偏这三根，否则下次复位可能改变启动模式。PORT.A 的 G53/G54、ExtPort1 的 G0/G1、
ExtPort2 的 G31/G32 与 G20/G21/G34 保持保留：当前没有 I²C 或串口 Service，不把它们公开为 Guest GPIO。
PWM 只有两个槽（LEDC timer2/ch2、timer3/ch3），同一时刻最多两根线用 PWM；Guest 侧最多同时打开
16 个 GPIO handle。

## Seeed reTerminal D1001（ESP32-P4）

D1001 使用 profile `reterminal-d1001`，包装入口是 `tools/d1001.sh`：

```sh
bash tools/d1001.sh build-host
bash tools/d1001.sh flash-host "$D1001_PORT"   # 保留 app_store
bash tools/d1001.sh monitor "$D1001_PORT"      # 默认带 --reset
bash tools/d1001.sh build-apps
bash tools/d1001.sh flash-apps "$D1001_PORT"
bash tools/d1001.sh flash-all "$D1001_PORT"    # 新设备首次烧录
```

环境变量：`D1001_HOST_BUILD_DIR`、`D1001_SDKCONFIG`、`D1001_SDKCONFIG_DEFAULTS`、`D1001_PORT`、
`D1001_BAUD`、`D1001_GUESTS_OUTPUT_DIR`。脚本同样加载仓库根 `.env`，显式环境变量优先。

量产 D1001 固定为 ESP32-P4 v3.x、32 MiB flash，profile 直接使用 400 MHz /
PSRAM 250 MHz 和 `partitions.p4.csv`（24 MiB app_store），没有其他硬件变体需要切换。
32 MiB 布局必须保留 `CONFIG_BOOTLOADER_CACHE_32BIT_ADDR_QUAD_FLASH` 和
`CONFIG_IDF_EXPERIMENTAL_FEATURES`，否则 BundleFS 无法映射 16 MiB 以上的 app_store 数据。

C6 通过 ESP-Hosted SDIO 提供 Wi-Fi，C6 从机固件必须与
MicroPixel 的 `espressif/esp_hosted ~2` 主版本匹配；C6 串口是 UART TXD0 48 / RXD0 47、BOOT 12。

MVP 板级范围：JD9365 800×1280 竖屏、GSL3670 触控、PCA9535 电源/复位时序、绿色电源键、
App Hall/Guest 图形、USB 本地控制与 C6 Wi-Fi。音频、SD 卡、电池、RTC、IMU 仍按后续里程碑接入。
GSL3670 触控依赖外部组件 `wvirgil123/esp_lcd_touch_gsl3670`：组件包含 Silead 的
GPL-2.0-or-later 坐标校正/多指算法，以及 Seeed 以 Apache-2.0 提供的控制器固件。
组件不进入本仓库；`CONFIG_MICROPIXEL_D1001_ENABLE_GSL3670` 默认开启，启用后
D1001 固件属于包含 GPL 代码的组合作品。开发阶段 manifest 使用同级目录
`override_path`，组件发布到 ESP Component Registry 后删除该 override。
固件加载或探测失败只会关闭触控，不会阻止显示、背光和 USB 启动。

## 4. 完整烧录 Host 和五个示例 App

新设备或需要同时更新 Host 与 BundleFS 元数据时，使用：

```sh
bash tools/p4.sh flash-all "$P4_PORT"
```

该入口会：

1. 构建 Host 固件和 SDK Demo、Snake、Maze Evil、Blocks、Tilt、Jump Jump 和 Gravity Balls；
2. 生成包含七个 App 的 BundleFS 镜像；
3. 烧录 bootloader、分区表、OTA 初始数据和 Host 固件；
4. 清空并烧录 App Store，随后读回校验。

该命令不运行测试。发布前或推送前按变更范围和发布目标执行相关测试、格式检查与构建；
不要求 S31 或 S3 的任务额外构建 P4。

成功时命令末尾会输出 `System Shell P4 flashed on ... with five Apps.`。脚本不再自动抓取启动日志，
用 `bash tools/p4.sh monitor "$P4_PORT"` 确认 `System Shell ready: App Hall rendered with apps=5`；
设备复位后应在 App Hall 中看到五个 App，并可左右滑动浏览。

## 5. USB 烧录五个示例 App

Host 固件和分区表未变化时，直接清空旧 App Store 并烧录已有的五个示例 Bundle：

```sh
bash tools/p4.sh flash-apps "$P4_PORT"
```

只有一台 ESP32-P4 时可省略 `PORT`，脚本会自动探测。该命令不重新构建 Bundle；产物缺失时先运行
`bash tools/p4.sh build-apps`。它会替换 Catalog 和示例 App 数据，但不覆盖 Host 固件。

空 Catalog 只用于格式恢复，入口刻意命名为：

```sh
bash tools/p4.sh reset-app-store "$P4_PORT"
```

## 6. USB 增量安装与 App 控制

产品固件正常运行时，优先使用本地控制协议安装单个 Bundle。该路径调用 Host 的 App Store 安装事务，
不会擦除或重写整个 `app_store`：

```sh
python3 tools/micropixel --transport usb --port "$P4_PORT" app list
python3 tools/micropixel --transport usb --port "$P4_PORT" app install build/apps/sdk-demo/sdk-demo.bundle.bin
python3 tools/micropixel --transport usb --port "$P4_PORT" app start micropixel.demo
python3 tools/micropixel --transport usb --port "$P4_PORT" app stop
python3 tools/micropixel --transport usb --port "$P4_PORT" app uninstall micropixel.demo
```

`micropixel --transport usb app install guest/apps/sdk-demo` 会先按正式流程构建和打包，再通过同一协议安装；
传入现有 `.bundle.bin` 时则直接安装。`app install` 和 `run` 会在终端显示安装进度：`0–99%` 跟随已确认的
Bundle 分块，设备完成校验、BundleFS 写时复制和 Catalog 提交后显示 `100%`。安装、升级和卸载仍由
HostController 串行执行；运行中的 Guest 必须先停止。Bundle 数据使用分块确认传输，
设备重新计算 SHA-256，并在完整 Bundle/AOT/资源校验通过后提交 BundleFS Catalog。

macOS/Linux 端口通常形如 `/dev/cu.usbmodemXXXX` 或 `/dev/ttyACM0`；Windows 端口形如 `COM7`，可直接传给
`--port`。指定 `--port` 即选择 USB 本地控制，不必再写 `--transport usb`。端口自动探测同样按 ESP32 USB
Serial/JTAG 的 VID/PID 工作。当前实现已在 macOS 真机验证；
Windows 使用 pyserial 的 COM 端口后端，代码路径受支持，但尚未完成项目真机验证。

该协议依赖正在运行的 Host 固件，不适用于下载模式或 bootloader。monitor、esptool 和本地控制共享板卡的
USB CDC 端口，不能同时占用。截图统一使用 `micropixel --transport usb screenshot`，各板使用相同的
JPEG framing。USB 截图与 Remote Control 截图走同一条路径：每块板的 presentation `CaptureScreenJpeg()`，
所以两者不会出现内容不一致。Claw4 上当 Direct Surface 或系统转场持有 dummy draw 时，LVGL 绘制缓冲不再是
屏幕内容，截图改为读取正在显示的 DPI framebuffer，因此也能抓 Guest 全屏软渲染的画面；LVGL 持有面板时
读取 LVGL 绘制缓冲。Mosaico 上 Direct Surface 独占扫描时，presenter 把正在显示的 front buffer 拷贝成
一帧后编码，Scene 直接输出读正在扫描的 App Surface，其余情况读 displayed shadow。S3 板型始终读
displayed shadow。

## 7. Conformance 配置与串口调试

需要专用 conformance Host 时，仍通过统一入口显式叠加配置：

```sh
P4_SDKCONFIG_DEFAULTS="$PWD/firmware/espressif/sdkconfig.defaults;$PWD/firmware/espressif/sdkconfig.p4.defaults;$PWD/firmware/espressif/sdkconfig.p4-conformance.defaults" \
    bash tools/p4.sh build-host
bash tools/p4.sh flash-host "$P4_PORT"
```

这不会隐式清空 App Store。只有测试明确要求空 BundleFS 时才执行：

```sh
bash tools/p4.sh reset-app-store "$P4_PORT"
```

查看持续串口日志：

```sh
bash tools/p4.sh monitor "$P4_PORT"
```

监视器占用串口时，其他烧录或抓取命令无法同时使用该端口。退出监视器后再烧录。

## 8. 验收与常见问题

完整烧录后至少检查：

- 终端中 Host 固件和 BundleFS 元数据均报告写入校验成功；
- monitor 中出现 `System Shell ready: App Hall rendered with apps=8`；
- App Hall 中可左右滑动浏览并启动五个示例 App；
- 状态栏中的亮度和音量控制生效。

常见失败：

- `IDF_PATH is not set`：当前终端尚未 `source` ESP-IDF 6.1 的 `export.sh`；
- `Serial port not found`：设备重新枚举后端口名已变，重新执行 `ls /dev/cu.usbmodem*`；
- `No serial data received`：选错 CDC 端口、USB 线不支持数据，或设备未进入可下载状态；
- 多台设备串口名重用：再次运行 `esptool chip-id`，以 MAC 而不是端口名确认目标。
- `micropixel app install`/`run` 卡在上传、`app list` 为 `count=0, storeUsedBytes=0`、启动日志有
  `App Store catalog scan failed`：该设备的 `app_store` 从未烧录。先执行对应板型的 `flash-apps`
  （P4 `bash tools/p4.sh flash-apps PORT`，S3 `bash tools/s3.sh flash-apps BOARD PORT`），再增量安装。
- 新增的 `CONFIG_MICROPIXEL_*` Kconfig 符号在已有构建目录里不生效（对应代码被整体编译掉、日志消失）：
  `build/host-<target>/sdkconfig.release` 是已物化的生成物，改 `Kconfig.projbuild` 后 ESP-IDF 6.1 不一定
  重新生成它。用 `rg CONFIG_MICROPIXEL_XXX build/host-<target>/sdkconfig.release` 确认；缺失时删除该
  `sdkconfig.release` 让下次 `build-host` 重新生成，或对该 build dir 执行一次 `idf.py reconfigure`。
- macOS 没有 `timeout` 命令；给 `micropixel run` 限时请用 `--no-follow` 加随后的 `logs -n N`，不要依赖
  `timeout`。
- ESP-MOSAICO `0.2.4` 或更早版本的 OTA 在 99% 报 `ESP_ERR_OTA_VALIDATE_FAILED`：这些固件早于多板型
  release target，更新检查会落到兼容旧 P4 的默认目录并下载 P4 镜像。先用 `bash tools/s31.sh flash-host`
  进行一次保留 NVS 与 `app_store` 的 USB Host 更新；`0.3.0` 及以后版本会显式请求 `esp-mosaico`，后续可
  正常 OTA。不要把服务器默认 target 改成 S31，否则会让同版本的旧 P4 设备下载错误镜像。

## 9. App 切换时的堆损坏诊断固件

需要定位越界写或退出阶段的堆损坏时，可在独立配置文件上叠加诊断配置：

```sh
export P4_SDKCONFIG="$PWD/build/host-esp32p4/sdkconfig.heap-debug"
export P4_SDKCONFIG_DEFAULTS="$PWD/firmware/espressif/sdkconfig.defaults;$PWD/firmware/espressif/sdkconfig.p4.defaults;$PWD/firmware/espressif/sdkconfig.heap-debug.defaults"
bash tools/p4.sh build-host
bash tools/p4.sh flash-host "$P4_PORT"
bash tools/p4.sh monitor "$P4_PORT"
```

该配置开启 Light heap poisoning 和 `MICROPIXEL_HEAP_CHECKPOINTS`。Host 在 Guest 服务调用前后、
PNG 解码和资源销毁边界检查堆；发现损坏会输出 `MICROPIXEL HEAP CORRUPTION: stage=...`，
随后输出堆完整性错误并停止。分配器也可能先检测到 canary 损坏并直接触发断言；应保留首次错误前后的日志。
检查点标记的是发现损坏的位置，异步任务可能在两个检查点之间写坏内存，不能直接视为写坏位置。

全堆检查影响帧率和调度，只用于故障复现。恢复正常固件时取消以上两个环境变量，重新执行
`build-host` 和 `flash-host`。诊断版和正常版共用 build 目录，烧录前必须构建需要的版本；
`flash-host` 保留现有 App Store。

诊断检查现在先输出 `HEAP CHECK begin: <阶段>`，成功后输出同阶段的 `HEAP CHECK ok`。
若检查器自身因块头损坏而崩溃，最后一个没有对应 `ok` 的 `begin` 即为检查阶段。
这些串口输出会增加诊断版延迟。大厅渲染、转场截图、启动封面保留和快照释放均设有边界检查。
可用 `P4_HOST_BUILD_DIR` 指定独立诊断构建目录，避免正常构建覆盖 ELF；分析 panic 时必须使用
与设备启动日志中 ELF SHA256 匹配的 ELF。

## 10. Windows 原生构建

Windows 无需 WSL 即可完成 Host 固件的构建、烧录和监视，也可以构建 Guest 应用（游戏）Bundle
并拼接含 App 的 app_store 镜像。

### 10.1 环境

- 用 ESP-IDF Installation Manager 安装 ESP-IDF 6.1 及对应工具链；本仓库钉住的提交见
  `tools/ci/firmware-sources.json`，EIM 安装的是 `v6.1` 发行标签，两者提交号不同。
- Host 固件构建不需要 WASI SDK 和 WAMRC；构建 Guest 应用 Bundle 需要，见 10.4。
- 入口脚本会设置 `PYTHONUTF8=1`，避免工作区、用户目录或设备标识含非 ASCII 字符时的编码问题。

入口脚本 `tools/firmware.ps1` 自动准备 ESP-IDF：优先复用当前已激活的环境，否则读取 EIM 的
`eim_idf.json`（按 `MICROPIXEL_IDF_TOOLS_PATH`、`IDF_TOOLS_PATH`、`C:\Espressif\tools`、
`%USERPROFILE%\.espressif` 的顺序查找）中选中的版本。默认校验主次版本为 6.1；显式传入 `-IdfPath`
或 `-IdfActivationScript` 时只告警，不阻断。

### 10.2 常用命令

```powershell
pwsh tools/firmware.ps1 build-host                       # ESP32-P4，默认板型
pwsh tools/firmware.ps1 build-host -Board box3           # ESP32-S3-BOX-3
pwsh tools/firmware.ps1 build-host -Board szpi           # 立创 SZPI
pwsh tools/firmware.ps1 build-host -Board cores3         # M5Stack CoreS3
pwsh tools/firmware.ps1 build-host -Board s31            # ESP-Mosaico
pwsh tools/firmware.ps1 build-null -Board p4             # 无硬件编译门禁
pwsh tools/firmware.ps1 flash-host -Board p4 -Port COM7
pwsh tools/firmware.ps1 monitor -Board p4 -Port COM7 -Reset
pwsh tools/firmware.ps1 fullclean-host
pwsh tools/firmware.ps1 port -Board p4                   # 打印解析到的串口
pwsh tools/firmware.ps1 list
```

Guest 应用（游戏）Bundle：

```powershell
. .\tools\guest-toolchain.ps1
python tools/micropixel package guest/apps/snake --aot-target xtensa --output-dir build/package/snake
python tools/micropixel package guest/apps/tilt --aot-target xtensa --output-dir build/package/tilt
```

`-Port` 省略时按 pyserial 枚举端口并用 `esptool` 校验芯片；Windows 端口形如 `COM7`。
`flash-host` 只烧录已构建的 Host，不写 `app_store`。首次构建会先执行 CMake configure 并可能拉取
managed components，编译开始前有数分钟无输出属正常。

### 10.3 与 shell 入口的差异

- 生成的默认值文件写入构建目录：P4/S31 为 `sdkconfig.env.defaults`，S3 为 `sdkconfig.remote.defaults`。
  内容与 `tools/p4.sh`、`tools/s31.sh`、`tools/s3.sh` 一致，`.env` 的加载规则也一致（同名环境变量优先）。
- Remote Control 配置在构建前由各入口刷新到已生成的 `sdkconfig.release`，Windows 也通过
  `tools/firmware.py` 完成此步骤，无需 fullclean。shell 入口还会就地删除 LVGL 9.6 已废弃的符号
  （`CONFIG_LV_MEM_SIZE_KILOBYTES`、`CONFIG_LV_MEM_POOL_EXPAND_SIZE_KILOBYTES`、
  `CONFIG_LV_ASSERT_HANDLER_INCLUDE`），因为它们的非默认值会触发 `#warning` 并被 `-Werror=cpp`
  变成构建失败；Windows 入口不做删除，因此复用旧的构建目录时请先 `fullclean-host`。
- `build-release` 不在 Windows 上提供：它是 POSIX 入口，一次完成 Host、7 个示例 App、app_store 与整机
  镜像。Windows 上请分步执行 10.4 的 Guest 构建，再用 `tools/build_app_store_image.py` 和
  `tools/build_full_firmware_image.py` 拼接；WSL 中仍可用 `bash tools/p4.sh build-release`。

### 10.4 Guest 应用构建

Windows 上可以完整构建 Guest 应用 Bundle，不需要 WSL：

```powershell
. .\tools\guest-toolchain.ps1
python tools/micropixel package guest/apps/snake --aot-target xtensa --output-dir build/package/snake
```

`tools/guest-toolchain.ps1` 从仓库根 `.env` 读取三个变量（当前 shell 已有的同名变量优先），
校验路径可执行后写入当前进程环境，供 `tools/micropixel` 使用：

| 变量 | 内容 | 用于 |
|---|---|---|
| `WASI_SDK_PATH` | WASI SDK 33，提供 `bin/clang++.exe` | C++23 → wasm |
| `XTENSA_WAMRC` | Xtensa 版 `wamrc.exe` | ESP32-S3（box3、szpi、cores3） |
| `WAMRC` | RISC-V 版 `wamrc.exe` | ESP32-P4、ESP32-S31 |

`--aot-target` 必须与目标板一致（`xtensa` 或 `riscv32-ilp32f`）。Bundle 的 AOT 目标掩码由
`tools/micropixel` 写入，固件会独立校验，因此目标不匹配会在设备上被拒绝而不是静默出错。
工具链产物按官方清单的 SHA-256 校验；`wamrc --version` 本身不能证明 AOT 兼容性。

拼接含 App 的整机镜像：

```powershell
python tools/build_app_store_image.py --app-store-size 0x0800000 --output build/app-store.bin `
    build/windows/xtensa/packages/snake/snake.bundle.bin
python tools/build_full_firmware_image.py --build-dir build/host-esp32s3-szpi `
    --app-store-image build/app-store.bin --output build/micropixel-szpi-with-apps.bin
```

`app_store` 可用容量由分区尺寸推导：S3 的 8 MiB 分区为 `(8 MiB - 64 KiB) / 64 KiB = 127` 个
64 KiB 数据块，即 7.94 MiB；Bundle 体积必须是 64 KiB 的整数倍。

验收使用 `python tools/windows/verify_build.py --target xtensa`：它编译真实 App 与 conformance
用例、校验 Bundle 与 AOT 契约、断言目标掩码，并确认第二次调用复用既有 Bundle。
该脚本按 `build/windows/wasi.tar.gz` 缓存 WASI SDK；复用已校验的归档可避免重新下载。

### 10.5 Windows 上尚未验证的部分

- 烧录与监视路径按 Windows `COM` 端口实现（`tools/firmware.py` 在 `os.name == "nt"` 时接受 `COM<n>`），
  但尚未在本仓库真机上完成验证。
- `tools/tests/test_firmware_host.sh`、`tools/check_firmware_style.sh` 与
  `tools/tests/test_firmware.py` 依赖 POSIX（`bash`、`fcntl`、`clang++`），Windows 上不能运行，
  请在 WSL 中执行。Windows 入口本身已验证可完成 Host 构建。

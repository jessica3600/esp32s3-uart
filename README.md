# ESP32-S3 UART Bridge

把 ESP32-S3 变成 USB 转 TTL 串口适配器，同时用 Wi-Fi 网页查看日志、操作串口控制台、检查 HEX 字节和数字波形。电脑走 **原生 USB CDC**，目标板走 **UART1：RX GPIO17 / TX GPIO18**；默认 **1500000、8N1、无流控**。

已在 ESP32-S3 N16R8 与 Firefly-RK3399 上验证双向通信：能完整接收测试文本，也能发送回车并收到串口登录提示。Firefly 使用的是 **独立的小三针调试口**，这次接到大排针的其他 UART 时没有收到控制台数据。

USB 始终双向透传；网页默认只读，主动启用后也能输入。Wi-Fi 需要 2.4 GHz 网络，网页没有登录或访问密钥，同一网络中能访问设备的人也能启用串口输入。Wi-Fi 密码通过 COM 单独配置，不写进源码。

[接线](#接线) · [编译与刷入](#编译与刷入) · [连接-wi-fi-并打开网页](#连接-wi-fi-并打开网页) · [打开串口](#打开串口) · [网页工作台](#网页工作台) · [排障](#排障) · [验证与限制](#验证与限制)

## 接线

实测 ESP32-S3 开发板有两个接口：标着 **COM** 的 USB 转串口接口用于刷写和诊断，标着 **USB** 的原生 USB 接口用于桥接。Firefly 的 Type-C 不参与这条串口连接。

| ESP32 排针 | Firefly-RK3399 小三针调试口 | 方向 |
| --- | --- | --- |
| **GPIO17（RX）** | **TX** | Firefly → 电脑 |
| **GPIO18（TX）** | **RX** | 电脑 → Firefly |
| **GND** | **GND** | 共地 |

两块板各自供电，**不要连接 VCC、3.3V 或 5V 电源脚**。GND 必须连接，作为两端信号的共同参考。

这个固件用于 3.3V TTL 串口；1.8V 目标需要合适的电平转换，RS-232 也需要专用收发器。实测 Firefly 系统的 UART2C IO 域供电配置为 3.0V，未用万用表测量。

ESP32 排针上直接写着 RX/TX 的脚通常是 GPIO44/43，与 COM 芯片共用 UART0。这里使用独立的 GPIO17/18。`N16R8` 只表示存储容量，不能单独确定开发板的引脚和 RGB 灯接线。

接其他目标板时，GPIO17 接目标的**输出**、GPIO18 接目标的**输入**，并核对实际调试 UART；不要仅凭大排针上的 RX/TX 标签判断控制台位置。

## 编译与刷入

本机验证环境为 **Arduino CLI 1.2.2 / Espressif Arduino ESP32 core 3.3.7**，开发板是 ESP32-S3，16 MB Flash、8 MB OPI PSRAM。其他芯片和存储配置未实测。以下命令使用 Bash / Zsh 语法。

### 1. 准备源码和工具链

先安装 [Arduino CLI 1.2.2](https://github.com/arduino/arduino-cli/releases/tag/v1.2.2)，然后获取源码及 ESP32 core：

```bash
git clone https://github.com/XiNian-dada/esp32s3-uart-bridge.git
cd esp32s3-uart-bridge

arduino-cli core update-index \
  --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core install esp32:esp32@3.3.7 \
  --additional-urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

源码在 [ESP32UARTBridge.ino](ESP32UARTBridge/ESP32UARTBridge.ino)。GPIO、默认波特率、缓冲大小和 RGB 灯引脚都在文件开头的常量中；实测 RGB 灯为 GPIO48。

### 2. 本地编译

```bash
BRIDGE_FQBN='esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=custom,CDCOnBoot=default,USBMode=default'

python3 tools/embed_web.py
arduino-cli compile --fqbn "$BRIDGE_FQBN" \
  --jobs 2 --warnings all --build-path "$PWD/build" ESP32UARTBridge
```

成功后会显示程序大小，固件保存在 `build/`。`USBMode=default` 选择 USB OTG，`CDCOnBoot=default` 关闭 SDK 自动 CDC：这个程序自己创建 CDC 接口，选择其他组合会触发编译错误。

网页资源由 Python 3 标准库嵌入 Flash，包括本地的 xterm.js 5.5.0；运行时不需要 CDN。修改 `web/` 后应重新生成资源并编译。生成的 `WebAssets.h` 不纳入 Git。

随源码提供的 [partitions.csv](ESP32UARTBridge/partitions.csv) 使用 **2 MiB 应用分区**，没有 OTA 或文件系统分区。刷入会替换 ESP32 的程序和分区布局。由 v1 升级时，应用范围扩展到 `0x20FFFF`、崩溃记录移到 `0x210000`；要回退原固件，应事先备份至少 **`0x0` 起的 `0x220000` 字节**，并保管好可能包含 NVS 凭据的备份。

### 3. 通过 COM 接口刷入

先断开目标板串口线，把电脑接到 ESP32 的 **COM** 接口。用 `arduino-cli board list` 找到它的端口，并替换下方变量：

```bash
arduino-cli board list
BRIDGE_UPLOAD_PORT='/dev/cu.YOUR_COM_PORT'

arduino-cli upload --fqbn "$BRIDGE_FQBN" \
  --port "$BRIDGE_UPLOAD_PORT" --build-path "$PWD/build" \
  --upload-property upload.speed=115200 ESP32UARTBridge
```

这里选择 115200 作为刷写速率，与目标 UART 的 1500000 无关。若无法进入下载模式，可按住 ESP32 的 BOOT，短按 RESET 后松开 BOOT，再执行刷写。

刷入后可先保持电脑连接 **COM**，完成下面的 Wi-Fi 配置，再移到 **USB** 接口。按接线表连接目标板；原生 USB 应枚举为 **ESP32-S3 UART Bridge**，VID/PID 为 **303a:1001**。

## 连接 Wi-Fi 并打开网页

准备能访问同一局域网的电脑，以及 2.4 GHz Wi-Fi 的名称和密码。SSID 的大小写、空格和下划线必须完全匹配。电脑接 ESP32 的 **COM**，关闭占用这个端口的串口终端，然后运行：

```bash
python3 -m venv .venv
. .venv/bin/activate
python -m pip install pyserial
python tools/configure_wifi.py /dev/cu.YOUR_COM_PORT
```

脚本交互询问 SSID 和密码，密码输入隐藏，不写配置文件或打印原始诊断日志。成功后显示 `Connected: http://设备IP/`；在浏览器打开这个地址，看到“设备在线”和 PSRAM 缓存即连接成功。IP 由路由器分配，可能变化；从 COM 发送 `net-status` 可以查询。

配置保存在 ESP32 的 NVS，之后上电自动连接。电脑可以移到 **USB** 使用串口终端，网页监控仍然运行；Wi-Fi 不可用时 USB 桥接继续工作。这个版本支持带密码的普通 Wi-Fi，不提供开放网络或企业认证的配置界面。

## 打开串口

选择原生 USB 新出现的串口，设置 **1500000、8 数据位、1 停止位、无校验，关闭 RTS/CTS 和 XON/XOFF**。端口名由电脑分配，不能继续选 COM 接口的那个端口。

1500000 是 Firefly 文档默认值，应以目标当前运行参数为准；本次 v2 验证时目标为 115200，USB 终端也使用 115200。波特率调整只在本次 ESP32 运行期间生效，重启恢复默认；USB 终端重新打开时可再次设置，网页用户则在“目标波特率”填写并应用匹配值。

如果尚未安装 pyserial，可按上一节创建环境。查看端口：

```bash
python -m serial.tools.list_ports
```

将下面的端口换成上一步列出的原生 USB 端口：

```bash
python -m serial.tools.miniterm /dev/cu.YOUR_USB_PORT 1500000 --raw --eol CR
```

按回车，已启动且启用串口登录的目标应显示 `login:`；**Ctrl+]** 退出。可以直接连接正在运行的 Firefly，无需重启，但此前的启动日志不会重新发送。读取新的启动日志时，要在目标启动前打开终端。

USB CDC 会把终端请求的波特率传给 UART1。源码接受 **1200–3000000、8N1** 的设置，其中 **1500000 已实测**。USB 的物理传输速度不随这个数字改变。程序关闭了 USB DTR/RTS 自动重启功能；终端开关不会通过这些控制信号重置 ESP32，也没有连接目标板 RESET。

## 网页工作台

![ESP32-S3 网页工作台，显示 Firefly 串口的实际 RX 数字波形](docs/web-console.png)

实机截图：115200、RX GPIO17、4× 缩放；图中是一次登录提示的电平脉冲。

| 想做什么 | 操作与行为 |
| --- | --- |
| 看 Linux 控制台 | “终端”显示 UTF-8 和 ANSI 控制序列；启用网页输入后，点击终端输入。目标提供串口登录时可操作 shell，网页本身不创建 Linux TTY |
| 检查原始字节 | “HEX”显示最近 4096 字节的偏移、十六进制和 ASCII；终端显示不会改变原始日志 |
| 看流量与错误 | 实时 RX/TX B/s、累计字节、USB 待发量、错误和最近约 60 次速率记录 |
| 暂停后补看 | “暂停显示”只停浏览器显示，ESP32 继续采集；“读取设备历史”从仍保留的最早位置回放，“从现在开始”跳到当前末尾 |
| 保存接收日志 | 下载原始 `.bin` 或包含字节范围及浏览器接收时间的 `.json`；仅包含当前页面保留的目标输出，不包含单独的 TX 日志 |
| 调整波特率 | 启用网页输入后应用 1200–3000000；仅改变 ESP32 UART，目标板须自行匹配。USB 终端后续设置也能覆盖它 |
| 观察线路 | “数字波形”选择 RX17 或 TX18，点击“采集一次”；可缩放、平移和下载原始脉冲 JSON |

USB 和网页分别读取同一份 **6 MiB PSRAM 环形历史**，互不消耗对方的读取位置。没有 USB 会话时仍保留目标输出，稍后连接会收到保留的历史；需要只看新数据时，从 COM 发送 `tail`。网页输入只允许一个页面持有，离线约 10 秒后释放；**USB 收发在网页输入启用期间也始终有效**，两端同时输入可能交错。

波形使用 **RMT RX + DMA 被动采集现有引脚**，不是按字节重绘的理想 UART。波特率 ≥115200 时，持续时间刻度为 **25 ns**，低速为 **1 μs**；刻度不代表经过校准的测量精度。每次最多 256 个符号（每符号最多两段电平），等待活动最多 250 ms，空闲结束阈值为 `max(500 μs, 12 位时间)`。RX/TX 分别采集，不能测量电压、模拟边沿或两路之间的同步时序；无活动时显示初始空闲电平。

## 排障

| 症状 | 先检查 |
| --- | --- |
| Firefly 完全没有输出 | 使用独立小三针调试口；确认 GND、GPIO17→TX、GPIO18→RX。此次大排针上的其他 UART 没有输出当前 `ttyS2` 控制台 |
| 能看日志，不能输入 | GPIO18 是否接到目标输入，终端是否关闭硬件和软件流控 |
| 输出乱码 | 两端波特率与 8N1 是否一致，目标电平是否兼容，接线是否短且牢固 |
| 找不到桥接设备 | 电脑是否接到 ESP32 的 USB 口，数据线是否支持数据，编译是否采用上面的 USB 选项 |
| 网页打不开 | COM 发 `net-status` 查询 IP；检查 2.4 GHz、精确 SSID、密码以及访客网络或客户端隔离 |
| 网页能看但不能输入 | 主动勾选网页输入，点击终端；其他页面持有输入时等其关闭或离线释放 |
| 波形是一条直线 | 采集窗口内可能没有活动；选择正确 RX/TX。采集按钮不会主动向目标发送测试数据 |
| LED 为红色 | 从 COM 维护口读 `status`，检查 UART、USB 溢出和 USB 历史遗漏 |

GPIO48 的 RGB 状态灯：**蓝色呼吸**为等待网络，**青色**为网络就绪，**绿色呼吸**为 USB / 网页在线，**紫色**表示接收，**琥珀色**表示发送。每次收发保持 **300 ms**，同时收发时每 **100 ms** 交替显示紫色与琥珀色；波形采集期间为亮青蓝色。**红色闪烁**表示累计出现数据错误、USB 溢出或 USB 历史遗漏。Break 单独计数，不会独自触发红灯。`/api/status` 的 `led_mode` 和 `led_rgb` 可查看当前输出状态。

### 从 COM 口查看状态

COM 口固定为 **115200**。这里的命令与诊断文本不会混入目标板控制台：

| 命令 | 行为 |
| --- | --- |
| `status` / `net-status` | 显示波特率、GPIO、字节与错误计数、历史容量、PSRAM、Wi-Fi 状态和 IP；不输出 Wi-Fi 密码 |
| `baud 1500000` | 设置目标 UART 波特率；后续 USB 终端的设置可以覆盖它 |
| `selftest` | 暂停转发，隔离 GPIO18 外部输出，做 65536 字节内部 UART 回环后恢复 |
| `tail` | 将 USB 读取位置移到当前末尾，跳过 USB 未读历史 |
| `net-set SSID_HEX PASSWORD_HEX` | 保存网络并连接；推荐用配置脚本，HEX 编码不提供加密保护 |

`selftest` 会丢弃当时待转发的数据，适合接入目标板前测试。预期输出包含 `SELFTEST PASS`。外部回环需先断开目标板的两根信号线，再短接 ESP32 GPIO17/18；不要向运行中的目标发送回环测试数据。

## 验证与限制

实测 ESP32-S3 revision v0.2 / N16R8，电脑为 macOS，目标为 Firefly-RK3399。控制台为 **UART2C / ttyS2、8N1、无流控**；首次桥接验证时为 **1500000**，本次 v2 验证时只读查询显示为 **115200**，因此只调整了 ESP32。目标的运行中配置可能与文档默认值不同，不应仅凭型号固定速率。

| 验证 | 结果 |
| --- | --- |
| 本地编译与首次刷入 | 编译成功；启动程序、分区表和应用的 Flash 写入哈希均校验通过 |
| UART 内部回环 | 65536 字节全部匹配，449 ms；测试结束 UART 错误与 USB 丢弃计数为 0 |
| 完整 USB→UART→USB 外部回环 | 1024 和 65536 字节均逐字节匹配；65536 字节耗时 1.166 s |
| Firefly→电脑 | 小三针口的一行测试文本完整收到，无乱码 |
| 电脑→Firefly→电脑 | 发送一次回车，Firefly RX 计数增加 1；收到全部 25 字节登录提示 |
| v2 本地编译与刷入 | 当前 LED 更新版应用 1,350,499 字节；启动程序、分区表和应用的写入哈希全部校验通过 |
| 环形历史测试 | AddressSanitizer / UndefinedBehaviorSanitizer 下，40,000 次读取匹配独立字节流预期，覆盖回绕、覆盖和独立读取位置 |
| Wi-Fi 与网页 | 实机连接 2.4 GHz 网络，6 MiB PSRAM 分配成功；无密钥直接打开页面 |
| 网页输入期间 USB 双向透传 | 在 115200 下，USB 和网页各发送一次回车，都收到 25 字节登录提示；USB 与网页字节完全一致，UART 错误与 USB 溢出为 0 |
| RMT 数字波形 | 实机 RX17 捕获 155 段、TX18 捕获 5 段回车及响应电平；另一次波形位宽约 8.675 μs，与只读查询的 115200 一致 |
| RGB 输出状态 | 实机状态接口观察到在线绿灯 25 个不同亮度值（16–63）、TX `[96,40,0]` 与 RX `[48,0,96]`；测试标记完整收到，UART 错误与 USB 溢出为 0 |
| 页面与配置工具 | 浏览器检查终端、HEX、波形缩放及桌面/手机布局；原始日志、时间记录与波形三种下载均生成有效文件；Wi-Fi CLI 通过伪终端验证编码和成功提示 |

请求 1500000 时，ESP32 UART 分频器给出的实际速率是 **1502347**，偏差约 **+0.16%**。以上回环证明数据完整性，**没有验证持续满速吞吐**，也没有实测整个 1200–3000000 范围或其他电脑系统。工具链安装步骤未在全新环境复测。

1500000、8N1 的有效满速约为 **150000 字节/秒**。UART RX 为 64 KiB，TX 为 8 KiB，USB RX 为 16 KiB；两方向各保留 1 KiB 待发块，遇到短写继续转发剩余数据。UART / USB 转发位于 core1，网络与界面服务位于 core0；历史锁仅用于有界内存复制，网络发送在锁外完成。

6 MiB 历史在这个理论满速下约保留 **42 秒**，超出容量会覆盖最早内容，并报告落后读者遗漏的字节。网页本地接收日志最多 8 MiB 或 512 个接收块，先达到者触发滚动覆盖；HEX 和终端有各自的显示上限。缓存只在 RAM 中，重启丢失。PSRAM 分配失败时退回 64 KiB 内部 RAM，容量会显示在页面。

没有 RTS/CTS，仍可能因调度、链路阻塞或长期不读取而丢失数据；不保证持续满速、无限日志或全部 ANSI 应用兼容。没有 OTA、目标电源控制、模拟示波器或目标复位功能。xterm.js 的 MIT 许可与署名保留在 [vendor 目录](web/vendor/LICENSE.xterm)。

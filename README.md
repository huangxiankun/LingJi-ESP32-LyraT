# LingJi-ESP32-LyraT · ESP32 录音设备接入聆记私有化

本工程为 ESP32-LyraT v4.3 提供录音固件。把现有录音设备的模拟线路输出接入开发板的 AUX-IN，按 REC 录制线下会议，停录后自动向聆记私有化创建会议、上传 WAV 并触发转写。一次复现的通过条件是：**SD 卡上的录音可播放，串口日志里有这场会议的编号 `nid`，指定账号中能查到对应的转写。**

```text
录音设备 ── 模拟线路输出 ──► AUX-IN / ES8388 LINE2
                                     │ I²S
                                     ▼
                              ESP32 → WAV → SD 卡
                                     │ 停录后，2.4 GHz Wi-Fi
                                     ├─ 聆记业务接口：鉴权、建会、获取上传地址
                                     ├─ 对象存储：PUT 音频或分片
                                     └─ 聆记业务接口：通知转写、按 nid 查询结果
```

## 1. 准备硬件和服务

| 项目 | 复现基线 |
| --- | --- |
| 开发板 | ESP32-LyraT v4.3，带 ES8388、AUX-IN、SD 卡槽、REC / MODE 键。通用 ESP32 开发板需要另行适配采集电路和板级引脚。 |
| 输入与存储 | 一路模拟线路输出、与两端接口和电平匹配的音频线、一张可读写的 FAT32 microSD 卡。按 16 kHz、16 bit、双声道 PCM 估算，每小时约 230.4 MB。 |
| 烧录连接 | 可传输数据的 USB 线，连接板上 USB-UART；按板卡电源要求供电。串口监视器 115200 baud。 |
| 网络 | 设备可连接的 2.4 GHz Wi-Fi。从设备网段应能访问聆记业务地址，以及该服务返回的对象存储地址。两者的域名或端口可能不同。 |
| 聆记私有化 | 已部署兼容 `ai-note-data` 的服务、有效 AK/SK、可使用转写服务的归属账号，以及与部署匹配的 TLS 信任证书。服务端和模型需单独准备。 |

先关小录音设备的输出，接入标有 **AUX IN** 的插孔，插入 SD 卡再上电。不要将功放的扬声器输出接入板卡。当前板级映射为 REC = GPIO36、MODE = GPIO39、绿灯 = GPIO22（低电平点亮）；SD 使用 1-bit 模式，挂载点为 `/sdcard`。

## 2. 固定工具链

| 组件 | 已构建版本 |
| --- | --- |
| ESP-IDF | `v5.5.6`，提交 `880a203ae603d08a94d06aa01e0d6761958e5e9e` |
| ESP-ADF | `v2.7`，提交 `9cf556de500019bb79f3bb84c821fda37668c052`，另加下面的 LCD 编译补丁 |
| ADF 子模块 | `esp-adf-libs` = `f1b8cdbf9986402fbd9a743704eb699a3521900a`，`esp-sr` = `394aae67b578cf45ed13dad9c2e0c428f5d599f0` |
| IDF 受管组件 | `esp-dsp 1.4.12`、`jsmn 1.2.0`、`nghttp 1.69.0`，见 [dependencies.lock](dependencies.lock) |

以下为 macOS / Linux 的 Bash 或 Zsh 命令。先安装系统编译依赖，打开终端进入含本文件、顶层 `CMakeLists.txt` 和 `main/` 的源码目录。以下变量在同一终端内使用。已有对应 SDK 时可跳过下载，激活现有 IDF 环境，并将 `ADF_PATH` 指向 v2.7。[ESP-IDF 安装说明](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32/get-started/linux-macos-setup.html) · [ESP-ADF v2.7 源码](https://github.com/espressif/esp-adf/tree/v2.7)

```bash
PROJECT_DIR="$PWD"
SDK_ROOT="$HOME/esp/lingji-sdk"
mkdir -p "$SDK_ROOT"
git clone --branch v5.5.6 --recursive https://github.com/espressif/esp-idf.git "$SDK_ROOT/esp-idf"
git clone --branch v2.7 https://github.com/espressif/esp-adf.git "$SDK_ROOT/esp-adf"
export ADF_PATH="$SDK_ROOT/esp-adf"
git -C "$ADF_PATH" submodule update --init --recursive components/esp-adf-libs components/esp-sr

"$SDK_ROOT/esp-idf/install.sh" esp32
. "$SDK_ROOT/esp-idf/export.sh"
idf.py --version
git -C "$ADF_PATH" submodule status components/esp-adf-libs components/esp-sr
```

**在全新 ADF v2.7 副本上执行一次：**

```bash
PATCH_FILE="$PROJECT_DIR/docs/patches/esp-adf-v2.7-idf5.5.6-lcd.patch"
git -C "$ADF_PATH" apply --check "$PATCH_FILE" && git -C "$ADF_PATH" apply "$PATCH_FILE"
```

ADF 的外设组件在本项目中也会编译 LCD 源文件。[这份单行补丁](docs/patches/esp-adf-v2.7-idf5.5.6-lcd.patch)匹配已构建环境中的总线句柄转换。若复用已有 ADF，运行 `git -C "$ADF_PATH" apply --reverse --check "$PATCH_FILE"`，成功表示该修改已存在。工程根 CMake 还对旧 ADF 的两类类型转换诊断做了兼容设置。这里使用独立的 IDF 5.5.6；不要再激活 ADF 内置的另一套 IDF。

## 3. 配置、构建与烧录

在源码根目录执行以下命令，固件将生成在 `build/LingJi-ESP32-LyraT.bin`。

```bash
cd "$PROJECT_DIR"
idf.py menuconfig
idf.py build
idf.py size
```

在「会议录音转写设备配置」中保持 `AINOTE_ENABLE_UPLOAD=y`，设备默认自动上传录音，网页可切换开启或关闭。关闭时新录音仍登记为待传任务，重新开启后补传。Wi-Fi、服务地址、AK/SK 和归属账号默认留空，首次上电后通过设备配网页填写。tokenC 在运行时获取。

使用 HTTPS 上传前，请在本地创建 `main/ainote_cert_local.h`，用 C 字符串常量 `static const char AINOTE_SERVER_CERT_PEM[]` 保存部署方提供的受信任 PEM 证书（包含起止行和换行），然后重新构建。该头文件、设备配置和构建产物已加入 Git 忽略清单。

| 关键配置 | 对照值 |
| --- | --- |
| Target / 板型 | `esp32` / `CONFIG_ESP_LYRAT_V4_3_BOARD=y` |
| Flash | DIO、40 MHz、4 MB |
| 分区 | [partitions.csv](partitions.csv)，factory 起始 `0x10000`，大小 `0x200000` |
| FreeRTOS / FATFS | 1000 Hz tick，启用向后兼容；长文件名使用堆，最大 255 字符 |
| 用户标识类型 | `CONFIG_AINOTE_USER_TYPE` 应与现场账号类型一致。可在配网页选择手机号、用户名、邮箱、登录账号或来源用户 ID，并填写对应标识值。 |

默认启用 `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`，TLS 收发缓冲按需分配和释放，为无 PSRAM 的板子保留网络收发内存。已有 `sdkconfig` 的工程需在 `menuconfig` 中核对「Component config → mbedTLS → Using dynamic TX/RX buffer」已开启；默认配置不会覆盖已有选择。

配置细节见 [sdkconfig.defaults](sdkconfig.defaults) 和 [main/Kconfig.projbuild](main/Kconfig.projbuild)。构建结束应能找到以下文件：

```text
build/
├── bootloader/bootloader.bin
├── partition_table/partition-table.bin
├── LingJi-ESP32-LyraT.bin
└── flash_args
```

插入 USB-UART 后，用实际串口替换下面的示例值。macOS 通常是 `/dev/cu.*`，Linux 通常是 `/dev/ttyUSB*` 或 `/dev/ttyACM*`。

```bash
PORT=/dev/ttyUSB0
idf.py -p "$PORT" flash monitor
```

`flash` 会写入 bootloader、分区表和应用。若一直停在连接阶段，确认 USB 口和数据线，按住 BOOT、短按 RESET 后松开 BOOT，再重试。退出串口监视器用 `Ctrl+]`。原有 NVS 配置在常规烧录后可以继续生效。

## 4. 首次配网

1. 上电后，首次未配置 Wi-Fi 时会启动配网热点。已配置的设备即使暂时连不上 Wi-Fi，也会进入录音待机。可在待机时短按 **MODE** 进入，再按一次退出热点并恢复已保存的网络。以当前 [按键实现](main/main.c) 为准，旧版页面底部可能显示不同的按键提示。
2. 手机连接 `MeetingRec-XXXX`，浏览器打开 `http://192.168.4.1`。填写会议室 Wi-Fi、服务根地址（例如 `https://lingji.example.internal`，不要追加 `/ai-note-data`）、AK/SK、归属用户。模板编码可留空。
3. 选择是否在转写成功后删除本地录音，保存，等待设备重启。网页写入 NVS；已有值优先于编译默认值。用户类型可选择 mobile、username、email、login 或 srcId，归属账号提示随类型更新。
4. 检查串口。预期可见 `录音参数: 16000 Hz / 16 bit / 2 声道` 和 `就绪: 按 REC 键开始/结束 (录音到 SD)`。若 SD 挂载失败，先断电检查卡并重启。隔离网络还应检查校时：当前固件连接 Wi-Fi 后向 `ntp.aliyun.com` 请求时间，超时后录音文件的日期可能不准。

**部署边界。** 配置热点开放，业务和对象存储请求均配置 PEM 信任材料，但跳过主机名匹配。正式部署前需收紧配置入口、确认凭证保管方式，并为业务和存储域名配置匹配的证书校验。

## 5. 跑通一场会议

按 **REC** 开始，说出一段便于核对的会议内容，再按 **REC** 停止。绿灯常亮表示写卡已开始，待机时快闪表示正在处理后台上传任务，配置模式双短闪，录音故障三短闪。文件位于 `/sdcard/rec_YYYYMMDD_HHMMSS.wav`。待机熄灯本身不能说明转写成功；还需核对串口结果和归属账号。

| 测试 | 预期证据 |
| --- | --- |
| 本地采集 | 录约 60 秒。日志包含“开始写入录音”“录音结束”；回听卡上原声，有可辨认的发言。 |
| 简单上传 | 配置聆记服务并重启，录约 60 秒。文件约 3.84 MB，日志包含“简单上传完成”，随后出现“上传完成，已通知转写”，最终出现 `status=3` 及 `nid`。指定用户能核对文字和原声。 |
| 分片上传 | 录约 120 秒，约 7.68 MB，应出现 2 个分片及“分片合并完成”。以实际文件字节数决定上传路径；5 MiB 对应约 82 秒。 |
| 典型时长 | 录约 60 分钟，约 230.4 MB、44 片。记录文件名、字节数、`nid`、停录时间和重新待机时间，并核对会议开头与末尾。 |

以下命令可在电脑上检查从卡中复制的 WAV（将路径换成实际文件）：

```bash
python3 - /path/to/rec_YYYYMMDD_HHMMSS.wav <<'PY'
import sys
import wave

with wave.open(sys.argv[1], "rb") as wav:
    rate, channels, width = wav.getframerate(), wav.getnchannels(), wav.getsampwidth()
    print(f"{rate} Hz, {channels} channels, {width * 8} bit")
    print(f"duration: {wav.getnframes() / rate:.2f} s")
    assert (rate, channels, width) == (16000, 2, 2)
PY
```

## 6. 接口契约

业务端点前缀为 `{base_url}/ai-note-data`。预签名 URL 由服务返回，设备从当前 Wi-Fi 直接访问它。接口路径常量见 [ainote_api.h](main/ainote_api.h)，请求体、HTTP 头、ETag 处理与状态码见 [ainote_api.c](main/ainote_api.c)。

| 顺序 | 固件行为 | 联调时保留的标识 |
| --- | --- | --- |
| 1 | `POST /client/auth/getTokenC`，Basic 鉴权，表单带 `userType`、`userValue`。获取 tokenC，缓存 240 秒。 | 业务返回码；不要在交付记录中保存令牌。 |
| 2 | `POST /v4/client/aiNote/create/v2` 创建会议。取得 `nid` 和 `aoneId`；当前兼容分支可从 tokenC 的 id 字段取得后者。 | `nid` |
| 3a | 文件小于 5 MiB，调用 `storage/getUrl` 后 PUT 整个 WAV。 | 文件 MD5、上传 ETag |
| 3b | 文件达到 5 MiB，走 `storage/multipart/initiate → batchUrls → 分片 PUT → uploaded → complete`。每次申请当前片的 URL，编号从 1 开始；按序提交 ETag 列表。 | `uploadId`、片数、ETag |
| 4 | `aiNote/statusNotify/v2` 通知服务启动转写，`aiNote/detail/v2` 按 `nid` 轮询；两者均在 `/v4/client/` 下。 | `status=3` 为完成，4 或 5 为失败 |

表中 `storage/…` 路径也位于 `/v4/client/` 下。签名使用 `MD5(aoneId + nid + fileMd5 + fileSize + duration + fileType)`，按固件顺序无分隔符拼接，生成小写十六进制。文件大小用字节、时长用秒、音频类型值为 1。PUT 使用 `Content-Type: audio/wav`、`x-amz-meta-file-md5`、`x-amz-meta-duration`。业务响应体中的字符串 `"code":"200"` 与 HTTP 状态码均需核对。

## 7. 按最后成功的阶段排查

| 现象 | 首先检查 |
| --- | --- |
| CMake 指向旧工程，或编译报 LCD 类型错误 | 使用新的 `-B` 目录，检查 `idf.py --version`、`ADF_PATH`、子模块提交和补丁状态。 |
| 能开机，REC 三短闪或 WAV 很小 | 查看挂载结果、余量和写卡日志。启动失败或写入进度停滞约 5 秒会进入故障状态；确认 LINE2 接收到可用音频。 |
| 文件可回听，却没有会议记录 | 检查运行时上传开关、服务根地址、AK/SK、归属值与标识类型，先定位鉴权或建会返回码。 |
| 已有 nid，文件上传失败 | 区分获取 URL、对象存储 PUT 和合并三个阶段。核对存储域名的 DNS、路由、证书、PUT 元数据与 ETag；文件仍保留在 SD 卡。 |
| 上传成功，设备持续快闪 | 按 nid 核对通知结果及 detail 状态。后台任务定期查询，断网期间仍可开始下一场录音。 |

**断网与恢复。** 录音保存为 WAV。文件名遇到同名会追加序号。停录后会在 SD 卡上登记同名的 `.wav.job` 文件，后台依次建会、上传、通知和查询。网络恢复或设备重启后，从最后确认并写入卡的阶段继续。当前按处理阶段保存进度，分片上传中断后会重新初始化并重传该文件。转写结束后移除任务文件，保留 WAV。旧固件录音不会自动加入上传队列。配网网页提供转写成功后删除本地 WAV 的选项，默认关闭。转写失败时保留 WAV。服务器已建会但设备尚未收到响应或写入进度时，重试仍可能产生重复会议。

## 源码索引与验证范围

- [main/main.c](main/main.c) — 硬件初始化、状态机、录音与停录后的会话入口。
- [main/web_config.c](main/web_config.c)、[main/app_config.c](main/app_config.c)、[main/wifi_sta.c](main/wifi_sta.c) — 配置热点、NVS 和 Wi-Fi。
- [main/ainote_api.c](main/ainote_api.c)、[main/mini_json.c](main/mini_json.c) — 服务鉴权、上传与轮询。

已在 ESP-IDF 5.5.6 与 ADF v2.7 环境完成构建，并在 ESP32-LyraT 兼容板验证一份 31,481,900 字节、492 秒的 WAV：七个分片上传、合并和转写通知完成，服务端返回 `status=3`，文件大小与时长核对一致。已核对补丁可应用于 ADF v2.7 原文件。


按键上传控制：SET 暂停当前传输和整个待传队列，录音文件与已保存的处理阶段保留。PLAY 开始或恢复处理待传队列，自动上传关闭时也可使用。手动启动会处理待传任务直至队列清空或再次按 SET。暂停状态在重启后按自动上传设置恢复。MODE 进入配置模式时会先中断传输、等待任务释放网络资源，再开启热点；再次按 MODE 退出配置模式。PLAY 和 SET 使用 LyraT v4.3 的触摸通道，开机校准期间请勿按住这两个键。连接建立阶段最多等待约 30 秒的单次连接超时，已连接的传输会通过关闭套接字方向中断。

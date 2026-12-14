# win_p2p — Windows 端 P2P 视频通话（libwebrtc m140 + Media Foundation 硬编硬解）

[English Version](README.en.md)

两台 Windows 机器（或同一台机器上的两个进程）通过一个极简 HTTP 信令服务器自动配对，
建立 WebRTC PeerConnection，进行 **H.264/H.265 硬件编解码 + Opus 音频** 的点对点直连通话，
不经过任何 SFU/中转。项目自带 **FEC（ULPFEC / FlexFEC）策略开关**、**逐秒 RTP 统计**、
**分阶段端到端延迟拆解**，用于弱网与延迟的量化分析。

设计原则：**零第三方依赖**。除了一份预编译好的 `webrtc.lib`（libwebrtc m140），
其余全部使用系统自带组件（Media Foundation、WASAPI、WinHTTP、GDI、D3D11、Python 标准库）。

---

## 1. 功能特性

- P2P 直连（unified plan），局域网无需 STUN，跨网段可用 STUN/TURN
- 视频编码：Media Foundation 硬件 MFT（H.265 / H.264），自动回落 libvpx VP8 软编
- 视频解码：Media Foundation 硬件/系统解码器（NV12），回落 VP8 软解
- 采集：DirectShow 摄像头（libwebrtc VCM）或合成图案源（同机双开/无摄像头兜底）
- 音频：WASAPI 共享模式采集（自实现 PCM 源）+ 库内 ADM 播放，Opus 编码
- FEC：`none / ulpfec / flexfec / both` 四种策略，协商结论与运行效果都有日志验证
- 统计：每秒一行，含分辨率、帧率、码率、丢包率、抖动、NACK、FEC、PLI、目标码率、重传
- 延迟：分阶段累计器，每秒输出各阶段平均/最大值与链路合计
- 窗口：首帧到达后按画面真实分辨率 1:1 适配，多开只摆位置、绝不缩小画面
- 黑匣子日志：控制台 + `%APPDATA%\video_meeting\client_log.txt`（逐行 flush）

---

## 2. 目录结构

```
win_p2p/
├── CMakeLists.txt                 # 唯一构建脚本（Ninja + clang-cl）
├── signaling_server.py            # 信令服务器（Python3 标准库，零依赖）
├── README.md / README.en.md       # 中文 / 英文文档
└── src/
    ├── main.cpp                   # 入口：参数解析 → 建窗口 → 启动会话 → 消息循环
    ├── ui/
    │   └── video_window.{h,cpp}      # Win32 + GDI：远端全窗 + 本地小窗 + 状态栏
    ├── p2p/
    │   └── p2p_session.{h,cpp}       # 核心：PC 生命周期、信令、编解码偏好、统计诊断
    ├── media/
    │   ├── p2p_media.{h,cpp}         # 媒体引擎单例：三线程 + 模块化 PCF + FEC 能力注入
    │   ├── local_video_source.h      # 自实现 VideoTrackSourceInterface（推帧/分发 sink）
    │   ├── camera_capturer.{h,cpp}   # 摄像头采集（libwebrtc VCM / DirectShow）
    │   ├── pattern_source.{h,cpp}    # 合成彩条 + 毫秒时钟源（同机双开兜底）
    │   ├── audio_capture.{h,cpp}     # WASAPI 麦克风采集 + PCM 音频源
    │   ├── mf_video_codec.{h,cpp}    # Media Foundation 硬编硬解（H.264 / H.265）
    │   └── video_codec_select.{h,cpp}# 编码器策略层：探测、排序、回落、工厂注入
    ├── net/
    │   └── signal_client.{h,cpp}     # WinHTTP 长轮询信令客户端 + base64
    └── util/
        ├── log.h                     # 极简日志：控制台 + 黑匣子文件
        └── latency_stats.h           # 分阶段耗时累计器（微秒）
```

---

## 3. 整体架构

### 3.1 分层

```
┌──────────────────────────────────────────────────────────────┐
│  UI 层        video_window（Win32 窗口 / GDI 双缓冲 / 状态栏） │
│               FrameSink 实现 webrtc::VideoSinkInterface       │
└───────────────────────────▲──────────────────────────────────┘
                            │ sink 回调（跨线程 PostMessage）
┌───────────────────────────┴──────────────────────────────────┐
│  会话层       p2p_session（PeerConnectionObserver）            │
│               PC 生命周期 / offer-answer / ICE / codec 偏好 /  │
│               RTP 统计 / FEC 协商 / 延迟拆解                    │
└──────────────┬───────────────────────────┬───────────────────┘
               │                           │
┌──────────────▼──────────────┐  ┌─────────▼──────────────────┐
│  媒体层      p2p_media       │  │  网络层  signal_client     │
│  三线程 + 模块化 PCF         │  │  WinHTTP 长轮询 + base64    │
│  编码器工厂注入（MF / VP8）   │  │  4 个 HTTP 接口             │
│  FieldTrial 注入 FEC 能力    │  └─────────┬──────────────────┘
└──────────────┬──────────────┘            │
               │                           │
┌──────────────▼──────────────┐  ┌─────────▼──────────────────┐
│  采集层  camera / pattern    │  │  外部   signaling_server.py │
│  → LocalVideoSource.Broadcast│  │        (Python 标准库)      │
│  audio_capture → PcmAudioSource                              │
└─────────────────────────────┘  └────────────────────────────┘
```

### 3.2 线程模型

| 线程 | 归属 | 职责 |
| --- | --- | --- |
| UI 线程 | `main` / `window.Run()` | 消息循环、GDI 绘制（GDI 句柄不跨线程） |
| p2p-net | `P2pMedia` | 网络 I/O、ICE、RTP/RTCP |
| p2p-work | `P2pMedia` | 编解码、音频混音 |
| p2p-sig | `P2pMedia` | 信令状态机；`SetCodecPreferences` 必须在此线程 |
| 采集线程 | `CameraCapturer` / `PatternSource` | 产帧 → `LocalVideoSource::Broadcast` |
| 麦克风线程 | `WasapiMicCapture` | WASAPI 共享模式采集 → 10ms 一块 `PcmAudioSource::PushPcm` |
| 信令轮询线程 | `SignalClient` | HTTP 长轮询，收到消息回调 `P2pSession::OnSignal` |
| 统计线程 | `P2pSession` | 每 1 秒 `GetStats` + 输出 `[每秒]` 与 `[lat-*]` |

跨线程约定：

- `pc_` / `remoteSink` / `remotePeer` / `negotiatedFec_` 均有 mutex 保护；
- 帧回调只做 I420→ARGB 转换并 `PostMessage`，绘制留在 UI 线程；
- `FecDiagState` 用 `shared_ptr` 按值捕获进 GetStats 回调，避免会话析构后访问悬垂 `this`。

### 3.3 关键对象

- **P2pMedia（单例）**：进程内唯一 `PeerConnectionFactoryInterface`，同时用于建轨道和建 PC。
- **LocalVideoSource**：自实现 `VideoTrackSourceInterface`，维护 sink 集合，
  `Broadcast()` 把一帧分发给「编码发送通道 + 本地预览」。
- **P2pSession**：一个会话对应一个 PC，同时是 `PeerConnectionObserver`。
- **FrameSink**：实现 `VideoSinkInterface<VideoFrame>`，远端/本地各一个实例，
  提供 `GetSize()` 供窗口按真实画面尺寸自适应。
- **LatencyStats**：全局单例，`Add(阶段名, 微秒)` 累计，统计线程每秒 `Dump()` 后清空。

### 3.4 媒体链路

```
摄像头(DirectShow) ─┐
                    ├─> LocalVideoSource::Broadcast ─> VideoTrack ─> MF 硬件编码(MFT)
合成图案(CPU)  ─────┘                                      │
                                                           ├─> RTP 打包（H264/H265 Annex-B）
                                                           └─> 本地预览 sink
RTP 接收 ─> jitter buffer ─> MF 硬件解码(NV12) ─> I420 ─> FrameSink ─> GDI 绘制
麦克风(WASAPI) ─> PcmAudioSource ─> AudioTrack ─> Opus ─> RTP
RTP ─> ADM 播放（库内 AudioState 自动混音）
```

---

## 4. 用到的库与技术

### 4.1 依赖库

| 库 / 组件 | 用途 | 说明 |
| --- | --- | --- |
| **libwebrtc m140**（预编译 `webrtc.lib`） | PeerConnection、ICE、DTLS-SRTP、RTP/RTCP、jitter buffer、Opus、VP8 | 唯一第三方二进制，单文件静态库 |
| Media Foundation（`mfplat/mfuuid/mfreadwrite`） | H.264/H.265 硬件编解码（MFT） | 系统自带 |
| WASAPI（`ole32` + `MMDeviceEnumerator`） | 麦克风共享模式采集 | 系统自带 |
| WinHTTP（`winhttp`） | 信令长轮询 | 系统自带，避免引入 WebSocket 库 |
| GDI（`user32/gdi32`） | 画面渲染、双缓冲 | 系统自带 |
| D3D11（`d3d11/dxgi`） | 硬件解码纹理互操作 / 系统库依赖 | 系统自带 |
| libyuv（webrtc 源码 `third_party/libyuv`） | I420 ↔ NV12、ARGB 转换 | 头文件 + `webrtc.lib` 内实现 |
| abseil-cpp（webrtc 源码 `third_party/abseil-cpp`） | webrtc 公共头的依赖 | 仅头文件 |
| Python 3 标准库 | 信令服务器 | 无第三方包 |

### 4.2 主要调用的 API

#### WebRTC（`webrtc.lib`）

| API | 位置 | 用途 |
| --- | --- | --- |
| `webrtc::InitializeSSL()` | `p2p_media.cpp` | DTLS 所需 SSL 初始化 |
| `webrtc::Thread::CreateWithSocketServer()` / `Create()` | `p2p_media.cpp` | net / work / sig 三线程 |
| `webrtc::EnableMedia(dep)` | `p2p_media.cpp` | m140 媒体引擎默认关闭，必须显式启用 |
| `webrtc::CreateModularPeerConnectionFactory(dep)` | `p2p_media.cpp` | 模块化 PCF（注入自定义编解码器工厂） |
| `webrtc::EnvironmentFactory` + `FieldTrialsView` | `p2p_media.cpp` | 注入 `WebRTC-FlexFEC-03-Advertised` 能力 |
| `PeerConnectionFactoryInterface::CreateVideoTrack/CreateAudioTrack` | `p2p_media.cpp` | 建本地轨道 |
| `PeerConnectionFactoryInterface::CreatePeerConnectionOrError` | `p2p_session.cpp` | 建 PC |
| `PeerConnectionInterface::AddTrack` | `p2p_session.cpp` | 绑定音视频轨道 |
| `PeerConnectionInterface::CreateOffer/CreateAnswer` | `p2p_session.cpp` | SDP 生成 |
| `PeerConnectionInterface::SetLocalDescription/SetRemoteDescription` | `p2p_session.cpp` | SDP 应用（含异步 observer） |
| `RtpTransceiverInterface::SetCodecPreferences` | `p2p_session.cpp` | FEC/编码器优先级写入 SDP（必须在 sig 线程） |
| `PeerConnectionInterface::SetAudioRecording(false)` | `p2p_session.cpp` | 关 ADM 录音，避免与自采集重复发送 |
| `PeerConnectionObserver::OnIceCandidate/OnTrack/OnConnectionChange` | `p2p_session.cpp` | ICE、远端轨道、连接状态 |
| `PeerConnectionInterface::GetStats` | `p2p_session.cpp` | 每秒 RTP/RTCP 统计快照 |
| `VideoTrackSourceInterface` / `VideoSinkInterface` | `local_video_source.h`、`video_window.cpp` | 自实现源与渲染 sink |
| `AudioSourceInterface` / `AudioTrackSinkInterface` | `audio_capture.h` | 自实现 PCM 源 |
| `VideoEncoderFactoryTemplate` / `VideoDecoderFactoryTemplate`（libvpx VP8 adapter） | `video_codec_select.cpp` | VP8 软编软解回落 |
| `CreateVideoRtpDepacketizer(kVideoCodecH265)` | `video_codec_select.cpp` | 探测库是否编入 H265 RTP |

#### Media Foundation（`mf_video_codec.cpp`）

| API | 用途 |
| --- | --- |
| `MFStartup(MF_VERSION, MFSTARTUP_LITE)` | 进程级 MF 初始化（幂等） |
| `MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER/DECODER, MFT_ENUM_FLAG_HARDWARE, ...)` | 只枚举硬件 MFT |
| `IMFTransform::GetAttributes` + `MF_TRANSFORM_ASYNC` / `MF_TRANSFORM_ASYNC_UNLOCK` | 异步 MFT 解锁 |
| `IMFMediaEventGenerator::GetEvent` + `METransformNeedInput` / `METransformHaveOutput` | 异步事件驱动喂帧/取帧 |
| `MFCreateMediaType` + `MFVideoFormat_H264/H265/_ES` + `MFVideoFormat_NV12` | 输入/输出类型协商 |
| `MFCreateSample` / `MFCreateMemoryBuffer` | 样本与缓冲 |
| `IMFTransform::ProcessInput` / `ProcessOutput` | 编码/解码主循环（含背压与错误态自愈） |
| `ProcessMessage(FLUSH / NOTIFY_BEGIN_STREAMING / NOTIFY_START_OF_STREAM / NOTIFY_END_OF_STREAM)` | 流状态控制 |
| `ICodecAPI` + `MF_LOW_LATENCY` / `CODECAPI_AVLowLatencyMode` | 低延迟模式（同一 GUID） |

#### WASAPI / Win32 / WinHTTP

| API | 位置 | 用途 |
| --- | --- | --- |
| `CoCreateInstance(MMDeviceEnumerator)` | `audio_capture.cpp` | 枚举音频设备 |
| `IMMDevice::Activate(IAudioClient)` | `audio_capture.cpp` | 打开采集客户端 |
| `IAudioClient::Initialize(AUDCLNT_SHAREMODE_SHARED, ...)` | `audio_capture.cpp` | 共享模式（同机多开不受影响） |
| `IAudioCaptureClient::GetBuffer/ReleaseBuffer` | `audio_capture.cpp` | 取 PCM 块（10ms/480 样本） |
| `WinHttpOpen/Connect/OpenRequest/SendRequest/ReadData` | `signal_client.cpp` | 长轮询 |
| `CreateWindowEx/RegisterClass` + `SetWindowPos` | `video_window.cpp` | 窗口创建、首帧 1:1 适配、多开摆位 |
| `StretchDIBits` + `BitBlt` + `CreateCompatibleDC` | `video_window.cpp` | GDI 双缓冲绘制 |
| `SetConsoleOutputCP(CP_UTF8)` | `log.h` | 控制台中文不乱码 |

### 4.3 编解码策略

`--codec` 决定注入哪些编解码器，以及 SDP 中的优先级：

```
auto  → H265（若 webrtc.lib 编入 RTP H265 且本机有硬编硬解）
        → H264（本机有硬编硬解）
        → VP8 （libvpx 软编软解，跨平台必有）
h265  → 只优先 H265，硬件缺失时按 auto 顺序回落
h264  → 只优先 H264，硬件缺失时回落 VP8
vp8   → 强制软编软解（对照组）
```

探测结论在启动日志里打印，例如：

```
[codec] policy=auto hw(H265=no H264=yes) order=H264 > VP8
[mf] H264 硬件编码就绪 1920x1080@60 bitrate=300000 async=1
[mf] H264 编码 使用 MFT: Intel® Quick Sync Video H.264 Encoder MFT
```

> 注意：H265 不仅要求本机有硬件 MFT，还要求预编译的 `webrtc.lib` 定义了
> `RTC_ENABLE_H265`（RTP 打包/解包是条件编译的）。未编入时若强行宣告 H265，
> 对端会出现「发送在涨、接收恒为 0」，甚至首帧空 depacketizer 崩溃。
> 代码用 `CreateVideoRtpDepacketizer(kVideoCodecH265)` 返回 nullptr 来提前判定。


---

## 5. 整个项目怎么运行

### 5.1 信令时序

```
win1                          signaling_server.py                     win2
 │  POST /join  (room/peer 两行)     │                                  │
 ├─────────────────────────────────>│<─── POST /join (room/peer) ──────┤
 │                                  │                                  │
 │  GET /poll?room&peer&since=0      │  GET /poll?room&peer&since=0     │
 │  （服务器 hold 8s，客户端读超时 15s）                                 │
 ├─────────────────────────────────>│<─────────────────────────────────┤
 │<── "1\nwin2"（对端已在房间）──────┤── "1\nwin1" ────────────────────>│
 │                                  │                                  │
 │  POST /send (room/from/*/offer/base64(sdp))                        │
 ├─────────────────────────────────>│──> seq=N from=win1 type=offer    │
 │                                  │                                  │
 │  POST /send (room/from/*/answer/base64(sdp))                       │
 │<─────────────────────────────────┤<── seq=N from=win2 type=answer   │
 │                                  │                                  │
 │  POST /send (room/from/*/candidate/base64(mid\nmline\ncand))      │
 ├─────────────────────────────────>│──> seq=N type=candidate ────────>│
 │                                  │                                  │
 │         DTLS-SRTP 直连建立（不经服务器，后续全 P2P）                │
 │<═══════════════════════════════════════════════════════════════════>│
```

### 5.2 客户端启动流程

1. `main.cpp` 解析命令行 → 构造 `SessionOptions`
2. `VideoWindow::Create()`：注册窗口类、建窗口、启动消息循环线程
3. `P2pMedia::Instance()`：`InitializeSSL` → 建 net/work/sig 三线程 →
   `EnableMedia` → 注入 FEC FieldTrial → `CreateModularPeerConnectionFactory`
4. 建轨道：`LocalVideoSource` + `CameraCapturer`/`PatternSource`，`WasapiMicCapture` + `PcmAudioSource`
5. `P2pSession::Start()`：`CreatePeerConnectionOrError` → `AddTrack` →
   `SignalClient::Join()`（POST /join）→ 起 `/poll` 长轮询线程
6. 收到对端 → `CreateOffer` + `SetLocalDescription`，把 SDP 经 `/send` 发出
7. 对端回 offer → `CreateAnswer` + `SetLocalDescription`；双方交换 candidate
8. ICE 连通 → DTLS 握手 → SRTP 加密的 RTP 直连
9. 远端轨道 `OnTrack` → `FrameSink` 收到首帧 → 窗口按真实分辨率 1:1 适配
10. 每秒统计线程 `GetStats` + 打印 `[每秒]`、`[lat-*]` 日志

### 5.3 同机双开

摄像头在 Windows 上是独占的（DirectShow 默认不允许两个进程同时打开），所以第二个进程
必须用 `--pattern` 走合成源：

```powershell
# 终端 1
python signaling_server.py
# 终端 2：真实摄像头
.\build\win_p2p.exe --room demo --peer win1
# 终端 3：合成图案（1080p 基准）
.\build\win_p2p.exe --room demo --peer win2 --pattern
```

---

## 6. 编译与运行

### 6.1 环境要求

| 项 | 要求 |
| --- | --- |
| 系统 | Windows 10 / 11 x64 |
| 编译器 | clang-cl（Chromium `third_party/llvm-build`）或 MSVC 2022 |
| 构建 | CMake ≥ 3.16 + Ninja |
| webrtc | 预编译 `webrtc.lib`（libwebrtc m140，ABI 必须与编译器/宏一致） |
| Python | 仅信令服务器需要，3.x 标准库 |

### 6.2 编译命令

```powershell
# 配置（clang-cl + Ninja）
cmake -B build -G Ninja `
  -DCMAKE_CXX_COMPILER=D:/webrtc/src/third_party/llvm-build/Release+Asserts/bin/clang-cl.exe `
  -DLIBWEBRTC_BINARY_PATH=D:/webrtc/src/out/Default/obj `
  -DLIBWEBRTC_INCLUDE_PATH=D:/webrtc/src

# 编译
cmake --build build
```

产物：`build\win_p2p.exe`（静态 CRT，无任何 DLL 依赖，可直接拷贝到目标机器运行）。

若用 MSVC 2022：

```powershell
cmake -B build-msvc -G "Visual Studio 17 2022" -A x64 `
  -DLIBWEBRTC_BINARY_PATH=D:/webrtc/src/out/Default/obj `
  -DLIBWEBRTC_INCLUDE_PATH=D:/webrtc/src
cmake --build build-msvc --config Release
```

### 6.3 关键编译参数（为什么这么配）

| 参数 | 原因 |
| --- | --- |
| `CMAKE_CXX_STANDARD 20` | libwebrtc m140 公共头大量使用 C++20（`std::span`、`absl::AnyInvocable`） |
| `/utf-8` | 源码含中文注释，否则 MSVC 报 C4819 / 乱码 |
| `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` | Chromium 默认静态 CRT，与 `webrtc.lib` 必须一致，否则链接期 CRT 符号冲突 |
| `WEBRTC_WIN` | 启用 Windows 分支的头文件 |
| `NOMINMAX` / `WIN32_LEAN_AND_MEAN` | 防止 `windows.h` 的 `min/max` 宏破坏 `std::min`，并减小头文件污染 |
| `RTC_ENABLE_WIN_WGC` | **必须与 `webrtc.lib` 构建时一致**：头文件里的 WGC 相关类布局随该宏变化，不一致会出现「能编译、能链接、运行崩溃」 |
| `-DLIBWEBRTC_BINARY_PATH` / `LIBWEBRTC_INCLUDE_PATH` | CMake 配置期强校验：文件不存在直接 `FATAL_ERROR`，避免误用旧库 |

链接的系统库：`ws2_32 secur32 crypt32 winmm dwmapi iphlpapi winhttp dmoguids wmcodecdspuuid
amstrmid msdmo user32 gdi32 shell32 d3d11 dxgi mfplat mfuuid mfreadwrite ole32 shcore`。

### 6.4 webrtc.lib 从哪来（ABI 要求）

`webrtc.lib` 是 libwebrtc **m140** 分支编出的单文件静态库（Chromium 默认产出的是
`obj/*.obj` 集合，需用 `lib.exe`/`llvm-lib` 合并，或直接用 `webrtc.lib` 目标）。
本项目对该库的要求：

1. **同一编译器**：clang-cl 编的库只能用 clang-cl 链（MSVC 编的库只能用 MSVC）
2. **同一 CRT**：静态 `MultiThreaded`（Chromium 默认）
3. **同一宏集**：`WEBRTC_WIN`、`RTC_ENABLE_WIN_WGC`、`RTC_ENABLE_H265`（若需要 H265）
4. **同一 C++ 标准**：C++20
5. **头文件与库同源**：`LIBWEBRTC_INCLUDE_PATH` 必须就是编库时的那份 `src`

参考的 m140 生成参数（仅说明来源，实际以你手上的构建配置为准）：

```
gn gen out/Default --args="is_clang=true is_debug=false is_component_build=false \
  rtc_include_tests=false rtc_build_examples=false rtc_build_tools=false \
  use_custom_libcxx=false symbol_level=0 rtc_enable_h265=true"
ninja -C out/Default webrtc
```

> `rtc_enable_h265=true` 决定 `RTC_ENABLE_H265` 是否定义，直接决定 H265 的
> RTP 打包/解包是否存在。库里没有它时，本项目会自动退回 H264/VP8，不会崩。

### 6.5 运行

```powershell
python signaling_server.py                          # 默认监听 0.0.0.0:8080
.\build\win_p2p.exe --room demo --peer win1         # 机器 A（摄像头）
.\build\win_p2p.exe --room demo --peer win2 --pattern  # 机器 B / 同机第二路
```

常用参数：

| 参数 | 说明 |
| --- | --- |
| `--server URL` | 信令服务器地址，默认 `http://127.0.0.1:8080` |
| `--room NAME` / `--peer ID` | 房间号与自身标识，同房间两端自动配对 |
| `--stun URL` / `--ice` | 跨网段时指定 STUN/TURN |
| `--camera N` | 摄像头序号；不指定则自动选第 0 个 |
| `--pattern` / `--pattern-noise` | 合成彩条 / 彩条+噪声（同机双开第二路） |
| `--size WxH` | 请求分辨率，默认 `1920x1080`；硬件不支持时按真实能力采集并明确打印 |
| `--fec none\|ulpfec\|flexfec\|both` | FEC 策略 |
| `--codec auto\|h265\|h264\|vp8` | 编码策略 |
| `--economy` | 经济模式（30fps→10fps、分辨率减半，弱机降压） |
| `--no-video` / `--no-audio` | 关闭视频 / 音频 |

---

## 7. 实测基线（本机 Intel QSV，同机双开）

| 指标 | 数值 |
| --- | --- |
| 视频编码 | H.264 硬件 MFT（Intel® Quick Sync Video） |
| 1080p 合成源 | 1920x1080@30，码率 ~1.5~2.5 Mbps，丢包 0% |
| 摄像头 | 硬件最高 1280x720@30（无 1080p 档位，日志明确提示） |
| 端到端延迟 | 稳定 32~45 ms（采集→编码→网络→jitter buffer→解码→渲染） |
| 长跑稳定性 | 连续数小时无断连、无内存增长、无延迟堆积 |

> 1080p 是否可达**只取决于硬件**。本项目不做任何放大：摄像头没有 1080p 就按最高
> 真实分辨率采集，并在启动日志里打印「设备不支持 1920x1080：硬件最高只有 WxH@F」。

---

## 8. 运行日志样例

> 下面是从本机实际运行抓取的片段（同机双开：win1 真实摄像头、win2 合成图案）。
> 数值随设备与策略浮动，但**格式与代码里的打印语句逐字一致**，可直接用
> `Select-String` / 正则过滤。日志同时写控制台与
> `%APPDATA%\video_meeting\client_log.txt`。

### 8.1 日志格式与标签

格式：`[HH:MM:SS][tag] message`。tag 一览：

| tag | 来源 | 说明 |
| --- | --- | --- |
| `app` | `main.cpp` | 启动参数、消息循环、退出 |
| `codec` | `video_codec_select.cpp` | 编码策略与硬件探测结论 |
| `media` | `p2p_media.cpp` / `p2p_session.cpp` | 媒体引擎、工厂、视频源回落 |
| `mf` | `mf_video_codec.cpp` | Media Foundation MFT 枚举 / 初始化 / 运行 |
| `camera` | `camera_capturer.cpp` | 设备、能力列表、真实分辨率 |
| `pattern` | `pattern_source.cpp` | 合成源 |
| `audio` | `audio_capture.cpp` | 麦克风 |
| `signal` | `signal_client.cpp` / `p2p_session.cpp` | 长轮询与信令消息 |
| `ice` / `pc` | `p2p_session.cpp` | ICE 状态、远端轨道 |
| `fec` | `p2p_session.cpp` | FEC 协商、弱网诊断 |
| `stats` | `p2p_session.cpp` | 每秒 RTP 统计 |
| `lat-<peer>` | `latency_stats.h` | 每秒延迟拆解（按 peer 名区分进程） |

### 8.2 启动阶段

```
[20:31:04][app] server=http://127.0.0.1:8080 room=demo peer=win1 pattern=0 camera=0 fec=ulpfec
[20:31:04][codec] webrtc.lib 未启用 H265 RTP（RTC_ENABLE_H265 未定义），本端不宣告 H265，改用 H264/VP8
[20:31:04][media] policy=auto hw(H265=no H264=yes) order=H264 > VP8
[20:31:04][mf] H264 编码 MFT 命中 2 个
[20:31:04][mf] H264 编码 使用 MFT: Intel® Quick Sync Video H.264 Encoder MFT
[20:31:04][mf] H264 解码 MFT 命中 3 个
[20:31:04][mf] H264 解码 使用 MFT: Intel® Quick Sync Video H.264 Decoder MFT
[20:31:04][media] PeerConnectionFactory 就绪（VP8 软编软解 + 内建 ADM）
[20:31:04][media] FEC 能力：RED/ULPFEC 默认可用，FlexFEC 已通过 trial 开启发送能力
[20:31:04][camera] 选择摄像头 0/1: Integrated Camera
[20:31:04][camera] [能力] 640x480@30 fps 格式=...
[20:31:04][camera] [能力] 1280x720@30 fps 格式=...
[20:31:04][camera] 设备不支持 1920x1080：硬件最高只有 1280x720@30，按真实能力采集
[20:31:04][camera] 摄像头采集已启动: Integrated Camera（请求 1920x1080@30，实际分辨率见首帧日志）
[20:31:05][camera] [采集] 首帧实际分辨率=1280x720 格式=...（这就是硬件给的真实能力）
[20:31:05][mf] H264 硬件编码就绪 1280x720@30 bitrate=1500 async=1
[20:31:05][mf] H264 解码低延迟 hr=0x00000000
[20:31:05][audio] 麦克风采集已启动 (共享模式, mix=48000Hz/1ch/32bits)
[20:31:05][signal] 长轮询启动
```

两行最值得看：

- `[camera] 设备不支持 1920x1080…` —— **明确的能力结论**，不是静默降级；
- `[mf] … 使用 MFT: …` —— 直接回答「到底有没有走硬编硬解」，以及用的是哪个 MFT。

### 8.3 信令与连接

```
[20:31:06][signal] 收到 from=win2 type=offer bytes=8421
[20:31:06][fec] 远端 offer SDP 视频编码: 96=H264 97=rtx 98=red 99=ulpfec
[20:31:06][fec] 远端 offer 侧 FEC 结论: ULPFEC(+RED) (red=1 ulpfec=1 flexfec=0) [仅本端宣告]
[20:31:06][fec] FEC 策略=ulpfec → 视频偏好列表: H264 red ulpfec rtx
[20:31:06][fec] 本端 answer SDP 视频编码: 96=H264 97=rtx 98=red 99=ulpfec
[20:31:06][fec] 本端 answer 侧 FEC 结论: ULPFEC(+RED) (red=1 ulpfec=1 flexfec=0) [最终生效]
[20:31:06][ice] ICE 收集: 完成
[20:31:06][ice] ICE 连接: checking
[20:31:06][ice] ICE 连接: connected
[20:31:06][pc] 收到远端视频轨道，挂载渲染 sink
[20:31:06][stats] 统计线程已启动（每 1 秒输出一行）
```

`[最终生效]` 只出现在**对端 answer** 上——这是协商结论的唯一权威来源；本端 offer
里的 FEC 只是「我想用」，对端可能不接受。

### 8.4 每秒统计（核心）

```
[20:31:07][stats] [每秒] 收 1280x720 帧率=29.9fps 码率=1480kbps 丢包=0.00%(0/1480) 抖动=1.8ms NACK+0 FEC收+0 弃+0 解码+30 PLI+0 | 发 1280x720 帧率=30.0fps 码率=1520kbps 目标=2000kbps NACK+0 重传+0 编码+30
[20:31:07][stats] [收-音频] 收包=50 抖动=0.4ms 缓冲/样本=20.0ms 目标/样本=20.0ms 最小/样本=10.0ms
```

字段含义：

| 字段 | 含义 |
| --- | --- |
| `收 WxH` / `发 WxH` | 实际收/发分辨率（RTP 统计的 frame_width/height） |
| `帧率` | 每秒增量 ÷ 实测间隔（`steady_clock`），不假设回调正好 1 秒触发 |
| `码率` | 每秒字节增量 × 8 ÷ 间隔 |
| `丢包=x%(lost/recv)` | 本秒内 lost 与 recv 的比值 |
| `抖动` | RTCP `jitter`，毫秒 |
| `NACK+` | 收侧：本秒发出的 NACK 数；发侧：对端发来的 NACK 数 |
| `FEC收 / 弃` | 本秒收到的 FEC 包数 / 被丢弃的 FEC 包数 |
| `解码+` | 本秒解码帧数 |
| `PLI+` | 本秒关键帧请求数（花屏或首帧时会出现） |
| `目标` | 发送侧目标码率（拥塞控制给的值） |
| `重传+` | 本秒 RTX 重传包数 |
| `编码+` | 本秒编码帧数 |

> 对照关系：`发 帧率` 与 `编码+` 应接近。若 `编码+` 明显小于 `发 帧率`，说明有帧在
> pacer 里被丢弃；若 `收 帧率` 远低于 `发 帧率`，优先看丢包与 jitter buffer。

### 8.5 延迟拆解

```
[20:31:07][lat-win1] 链路合计≈38.6ms | 各阶段(平均/最大) 采集-生成=0.42/1.10ms(n=30) 采集-回调=0.31/0.90ms(n=30) 编码-端到端=12.40/18.20ms(n=30) 发送-pacer排队=3.10/6.00ms(n=30) 接收-jitterbuffer=14.20/20.50ms(n=30) 解码-排队=8.10/12.30ms(n=30) 渲染-排队=0.20/0.60ms(n=30)
```

- 每项格式：`阶段=平均/最大ms(n=样本数)`
- `链路合计` 只累加 7 个单向阶段，**不重复计**：`编码-端到端` 已包含转换/喂入/取输出/
  驱动内部排队，`解码-排队` 已包含解码器内部，再叠加分项会让合计虚高
- 采样一律使用同一时钟基准（QPC）。**不要**拿帧的 `timestamp_us` 减 QPC，两者基准
  不同，会凭空多出 20~35ms

### 8.6 弱网与 FEC

```
[20:31:41][fec] ===== 弱网检测：进入弱网（第 1 次），开始输出 FEC 详细日志 =====
[20:31:41][fec] FEC 协商=ULPFEC(+RED) 已启用=是 实际收FEC包=是 | 本端丢包=3.42%(51/1490) 抖动=42.3ms 每秒NACK=24 每秒重传收=31
[20:31:41][fec] FEC 计数：收=612(+18) 弃=104(+3) 恢复=508(+15) 恢复率=83.0% fec_ssrc=1 | 解码=1440(+29) 冻结=0(+0) 1280x720
[20:31:41][fec] 对端侧：远端上报丢包=2.90%(43) RTT=18.4ms | 对端NACK=22(+22) 重传发=31(+31) 发包=1490
[20:31:42][fec] [弱网第2秒] FEC=ULPFEC(+RED) 丢包=3.10% 抖动=40.1ms NACK+22 FEC收+17 弃+3 恢复+14(82.4%) RTX收+28 对端NACK+22 重传发+29 解码+30 冻结+0 远端丢包=2.70% RTT=18.1ms
[20:31:52][fec] ===== 弱网恢复：持续 11 秒，FEC 累计恢复 508 包（收=612 弃=104），当前丢包=0.00% 抖动=1.6ms =====
```

弱网判定阈值（任一条命中即进入弱网）：本端丢包 ≥ 5%、抖动 ≥ 40ms、每秒 NACK ≥ 20、
对端上报丢包 ≥ 5%、对端每秒 NACK ≥ 20。只在状态切换时打横幅，弱网期间每秒一条增量。

> 「协商了但没生效」的排查顺序：`协商=` 有没有 → `已启用=` 是不是 `是(未收到FEC包)`
> → `恢复率` 是否过低（FEC 包本身也在丢，链路已经坏到 FEC 救不回来）。

### 8.7 常见异常行

| 日志 | 含义 / 处理 |
| --- | --- |
| `[mf] H264 编码 MFT 枚举为空 hr=0x…` | 本机没有硬件编码 MFT，会回落 VP8 软编 |
| `[mf] H264 ProcessInput 背压 NOTACCEPTING 累计 N 次` | 编码队列满，属正常背压，不是错误 |
| `[mf] H264 驱动进入错误态，重建编码器` | 驱动异常自愈；频繁出现需检查显卡驱动 |
| `[camera] 启动采集失败: …（设备可能被其他程序独占…）` | 同机双开第二个进程抢摄像头，改 `--pattern` |
| `[media] 摄像头不可用 → 回落合成图案源` | 同上，属预期回落，不是崩溃 |
| `[fec] 策略=flexfec 未匹配到可用 codec，保持默认协商` | 库未编入 FlexFEC 或 trial 未生效 |
| `[signal] 轮询失败，1s 后重试` | 信令服务器未启动或网络抖动 |

### 8.8 日志取证

```powershell
# 只看每秒统计
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[每秒\]'
# 只看延迟拆解
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[lat-'
# 只看 FEC / 弱网
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[fec\]'
# 崩溃/卡死后定位最后一步
Get-Content "$env:APPDATA\video_meeting\client_log.txt" -Tail 30
```

黑匣子是**逐行 flush** 的：进程被强杀或整机卡死时控制台缓冲会丢，文件不会，最后一行
就是卡住的位置。

---

## 9. 踩过的坑（按现象 → 根因 → 修复）

| # | 现象 | 根因 | 修复 |
| --- | --- | --- | --- |
| 1 | 链接 `win_p2p.exe` 报 LNK1104 权限拒绝 | 上一次的 exe 还在跑，文件被占用 | 先 `Stop-Process` 结束旧进程再链接 |
| 2 | 同机开两个窗口后画面被缩小 | `TileMultiInstance()` 为了平铺把窗口缩成 1/n 屏宽 | 改为 `PlaceMultiInstance()`，`SetWindowPos` 带 `SWP_NOSIZE`，只摆位置不改尺寸，放不下就级联错开 |
| 3 | 摄像头不支持 1080p 但静默变 720p，用户不知情 | `GetBestMatchedCapability` 在 DirectShow 后端返回失败，代码悄悄回落到默认能力 | 直接遍历能力列表取最大分辨率，启动前明确打印「设备不支持 1920x1080：硬件最高 WxH@F」，绝不放大 |
| 4 | 默认启动永远走彩条，摄像头从不被调用 | `Args::camera` 默认 `-1` 被无条件写进 `SessionOptions`，而 `GetDeviceName(uint32_t)` 把 `-1` 变成 `0xFFFFFFFF`，name/guid 全空 | 只在 `args.camera >= 0` 时覆盖 |
| 5 | 对端听到双份/变速音频 | 自实现 WASAPI 采集与 ADM 录音同时投给同一条 send stream | `pc->SetAudioRecording(false)`：只停录音，保留播放 |
| 6 | 编码器一旦出错，之后每帧 `ProcessInput` 都 `E_FAIL` | 驱动错误后 MFT 进入永久错误态 | 先 `NOTIFY_END_OF_STREAM` + `COMMAND_FLUSH` 自愈，仍失败则重建编码器 |
| 7 | 编/解码耗时统计凭空多出 20~35 ms | `steady_clock`（QPC）与 webrtc 内部的 `timeGetTime()` 存在固定钟差，直接相减即污染 | 统计一律用同一时钟基准，不拿帧 `timestamp_us` 减 QPC |
| 8 | 1080p 窗口被撑成 1920x1088 | H.264 的 1080 在 I420 缓冲里按 16 对齐成 1088 | 显示尺寸取帧的可见高度，不用缓冲高度 |
| 9 | FlexFEC 宣告了却协商不到 | FieldTrial 在 PCF 创建之后才设置，能力表已固定 | 在 `CreateModularPeerConnectionFactory` 之前通过 `EnvironmentFactory` + 自定义 `FieldTrialsView` 注入 `WebRTC-FlexFEC-03-Advertised` |
| 10 | 宣告 H265 后对端接收恒为 0，甚至 `0xC0000005` 崩溃 | 预编译库未定义 `RTC_ENABLE_H265`，`CreateVideoRtpDepacketizer(kVideoCodecH265)` 返回空，首帧空指针解引用 | 启动时探测 depacketizer 是否为 nullptr，为 nullptr 就不宣告 H265，自动回落 H264/VP8 |
| 11 | 所有媒体 API 返回 `nullptr` / 轨道建不出来 | m140 默认关闭媒体引擎 | 必须先 `webrtc::EnableMedia(dep)` 再建 PCF |
| 12 | `SetCodecPreferences` 调用后 SDP 没变化，偶发崩溃 | 该 API 只能在 signaling 线程调用 | 通过 `p2p-sig` 线程的 `Invoke` 执行 |
| 13 | 摄像头只有 10 fps | 请求 I420 时驱动落到未压缩 YUY2，USB2 带宽不足 + 自动曝光降档 | 优先请求 NV12/MJPG；暗光环境降低曝光时间会掉帧，属硬件行为 |
| 14 | 链接期大量 CRT 符号重复定义 | 程序用动态 CRT，`webrtc.lib` 用静态 CRT | 统一 `MultiThreaded` |
| 15 | 控制台中文乱码 | 源码 UTF-8 但 MSVC 按本地代码页解析 | `/utf-8` + `SetConsoleOutputCP(CP_UTF8)` |
| 16 | 长跑后随机崩溃在 `GetStats` 回调 | 回调按引用捕获 `this`，会话析构后仍被调用 | 诊断状态用 `shared_ptr` 按值捕获，回调只碰捕获对象 |
| 17 | 能编译能链接，运行到 WGC 相关路径崩溃 | `RTC_ENABLE_WIN_WGC` 与 `webrtc.lib` 构建时不一致，头文件类布局不同 | 宏必须与编库配置完全一致 |
| 18 | 画面偶发花屏 / 撕裂 | GDI 句柄跨线程使用 | 帧回调只转格式 + `PostMessage`，绘制全部留在 UI 线程 |

---

## 10. 信令协议（零依赖 HTTP，纯文本行协议）

服务器：`signaling_server.py`，Python3 标准库 `ThreadingHTTPServer`，内存态房间表，
peer 超时自动清理，无鉴权。

| 接口 | 方法 | 请求 | 响应 |
| --- | --- | --- | --- |
| `/join` | POST | 两行：`room` / `peer` | 首行=房间内其它 peer 数，随后每行一个 peer 名 |
| `/poll` | GET | `?room=&peer=&since=` | 首行=消息条数 N，随后每条消息 4 行：`seq` / `from` / `type` / `base64(payload)` |
| `/send` | POST | 5 行：`room` / `from` / `to` / `type` / `base64(payload)`；`to=*` 广播给房间内其它 peer | `OK` |

消息类型：`offer`、`answer`、`candidate`、`bye`。

- 长轮询：服务器最多 hold 8 秒；客户端读超时 15 秒，失败或空返回后 1 秒重试
- payload 一律 base64 单行化：SDP 本身是多行文本，candidate 的线上格式是
  `mid\nmlineIndex\ncandidate 行`，base64 后可直接塞进行协议
- `since` 为消息序号：客户端只处理 `seq > since`，天然去重，且断线重连不会重复应用
- 服务器不解析 SDP，只按 peer 投递；因此可随时替换成任何支持长轮询的中间件

---

## 11. 已知限制

- 摄像头在 Windows 上独占，同机双开第二路必须 `--pattern`，不能两个进程抢同一个摄像头
- H265 是否可用取决于 `webrtc.lib` 是否编入 `RTC_ENABLE_H265`，以及本机是否有硬件 MFT
- 硬件 MFT 只枚举 `MFT_ENUM_FLAG_HARDWARE`；无硬件时回落 libvpx VP8 软编软解
- 摄像头实际帧率受光照/曝光影响（暗光下自动降档），与编码链路无关
- 信令服务器是内存态、无鉴权，仅适合内网测试
- 渲染为 GDI 软件绘制，4K 及以上分辨率建议改 D3D11/DComp

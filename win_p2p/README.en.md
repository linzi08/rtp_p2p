# win_p2p — Windows P2P Video Call (libwebrtc m140 + Media Foundation hardware codecs)

[中文版](README.md)

Two Windows machines (or two processes on the same machine) auto-pair through a minimal
HTTP signaling server, establish a WebRTC PeerConnection, and run a **point-to-point call
with H.264/H.265 hardware codecs + Opus audio**, without any SFU/relay. The project ships
**FEC (ULPFEC / FlexFEC) policy switches**, **per-second RTP statistics**, and
**stage-by-stage end-to-end latency breakdown**, so weak-network and latency behavior can
be measured instead of guessed.

Design principle: **zero third-party dependencies**. Apart from one prebuilt `webrtc.lib`
(libwebrtc m140), everything comes from Windows itself (Media Foundation, WASAPI, WinHTTP,
GDI, D3D11) and the Python standard library.

---

## 1. Features

- P2P direct connection (unified plan); no STUN needed on a LAN, STUN/TURN for NAT traversal
- Video encode: Media Foundation hardware MFT (H.265 / H.264), fallback to libvpx VP8 software
- Video decode: Media Foundation hardware/system decoder (NV12), fallback to VP8 software
- Capture: DirectShow camera (libwebrtc VCM) or synthetic pattern source (dual-instance fallback)
- Audio: WASAPI shared-mode capture (custom PCM source) + in-library ADM playback, Opus
- FEC: `none / ulpfec / flexfec / both`, with negotiation result and runtime effect in logs
- Stats: one line per second — resolution, fps, bitrate, packet loss, jitter, NACK, FEC, PLI,
  target bitrate, retransmissions
- Latency: per-stage accumulators, dumped every second with average/max and total chain time
- Window: auto 1:1 fit to the real frame size on first frame; multi-instance only repositions,
  never shrinks the picture
- Black-box log: console + `%APPDATA%\video_meeting\client_log.txt` (line-flushed)

---

## 2. Directory Layout

```
win_p2p/
├── CMakeLists.txt                 # the only build script (Ninja + clang-cl)
├── signaling_server.py            # signaling server (Python3 stdlib, no deps)
├── README.md / README.en.md       # Chinese / English docs
└── src/
    ├── main.cpp                   # entry: parse args -> create window -> start session -> loop
    ├── ui/
    │   └── video_window.{h,cpp}      # Win32 + GDI: remote full window + local inset + status bar
    ├── p2p/
    │   └── p2p_session.{h,cpp}       # core: PC lifecycle, signaling, codec prefs, diagnostics
    ├── media/
    │   ├── p2p_media.{h,cpp}         # media engine singleton: 3 threads + modular PCF + FEC capability
    │   ├── local_video_source.h      # custom VideoTrackSourceInterface (push frames / fan-out sinks)
    │   ├── camera_capturer.{h,cpp}   # camera capture (libwebrtc VCM / DirectShow)
    │   ├── pattern_source.{h,cpp}    # synthetic color bars + ms clock source (dual-instance fallback)
    │   ├── audio_capture.{h,cpp}     # WASAPI microphone capture + PCM audio source
    │   ├── mf_video_codec.{h,cpp}    # Media Foundation hardware encode/decode (H.264 / H.265)
    │   └── video_codec_select.{h,cpp}# encoder policy: probe, order, fallback, factory injection
    ├── net/
    │   └── signal_client.{h,cpp}     # WinHTTP long-poll signaling client + base64
    └── util/
        ├── log.h                     # minimal logging: console + black-box file
        └── latency_stats.h           # per-stage latency accumulators (microseconds)
```

---

## 3. Architecture

### 3.1 Layers

```
┌──────────────────────────────────────────────────────────────┐
│  UI layer     video_window (Win32 window / GDI double buffer) │
│               FrameSink implements webrtc::VideoSinkInterface │
└───────────────────────────▲──────────────────────────────────┘
                            │ sink callback (cross-thread PostMessage)
┌───────────────────────────┴──────────────────────────────────┐
│  Session      p2p_session (PeerConnectionObserver)            │
│               PC lifecycle / offer-answer / ICE / codec prefs │
│               RTP stats / FEC negotiation / latency breakdown │
└──────────────┬───────────────────────────┬───────────────────┘
               │                           │
┌──────────────▼──────────────┐  ┌─────────▼──────────────────┐
│  Media        p2p_media      │  │  Net     signal_client     │
│  3 threads + modular PCF     │  │  WinHTTP long poll + b64   │
│  encoder factory injection   │  │  4 HTTP endpoints          │
│  FieldTrial FEC capability   │  └─────────┬──────────────────┘
└──────────────┬──────────────┘            │
               │                           │
┌──────────────▼──────────────┐  ┌─────────▼──────────────────┐
│  Capture  camera / pattern   │  │  External  signaling_      │
│  -> LocalVideoSource.Broadcast│ │           server.py        │
│  audio_capture -> PcmAudioSource                             │
└─────────────────────────────┘  └────────────────────────────┘
```

### 3.2 Thread model

| Thread | Owner | Responsibility |
| --- | --- | --- |
| UI thread | `main` / `window.Run()` | message loop, GDI drawing (GDI handles never cross threads) |
| p2p-net | `P2pMedia` | network I/O, ICE, RTP/RTCP |
| p2p-work | `P2pMedia` | encode/decode, audio mixing |
| p2p-sig | `P2pMedia` | signaling state machine; `SetCodecPreferences` must run here |
| capture thread | `CameraCapturer` / `PatternSource` | produce frames -> `LocalVideoSource::Broadcast` |
| mic thread | `WasapiMicCapture` | WASAPI shared-mode capture -> 10 ms chunks -> `PcmAudioSource::PushPcm` |
| poll thread | `SignalClient` | HTTP long poll, delivers messages to `P2pSession::OnSignal` |
| stats thread | `P2pSession` | every 1 s: `GetStats` + print `[per-sec]` and `[lat-*]` lines |

Cross-thread rules:

- `pc_`, `remoteSink`, `remotePeer`, `negotiatedFec_` are mutex-protected;
- frame callbacks only convert I420 -> ARGB and `PostMessage`; all drawing stays on the UI thread;
- `FecDiagState` is captured **by value** via `shared_ptr` in the GetStats callback, so a destroyed
  session can never be touched through a dangling `this`.

### 3.3 Key objects

- **P2pMedia (singleton)**: the process-wide `PeerConnectionFactoryInterface`, used both for tracks and PCs.
- **LocalVideoSource**: custom `VideoTrackSourceInterface` keeping a sink list; `Broadcast()` fans one
  frame out to "encoder send path + local preview".
- **P2pSession**: one session per PC, also the `PeerConnectionObserver`.
- **FrameSink**: implements `VideoSinkInterface<VideoFrame>`; one for remote, one for local preview,
  exposing `GetSize()` so the window can fit the real frame size.
- **LatencyStats**: global singleton; `Add(stage, us)` accumulates, the stats thread `Dump()`s and clears
  every second.

### 3.4 Media pipeline

```
camera (DirectShow) ─┐
                     ├─> LocalVideoSource::Broadcast ─> VideoTrack ─> MF HW encoder (MFT)
pattern source (CPU) ┘                                        │
                                                              ├─> RTP packetization (H264/H265 Annex-B)
                                                              └─> local preview sink
RTP in ─> jitter buffer ─> MF HW decoder (NV12) ─> I420 ─> FrameSink ─> GDI draw
mic (WASAPI) ─> PcmAudioSource ─> AudioTrack ─> Opus ─> RTP
RTP ─> ADM playback (AudioState mixes internally)
```

---

## 4. Libraries and Technology

### 4.1 Dependencies

| Library / component | Purpose | Notes |
| --- | --- | --- |
| **libwebrtc m140** (prebuilt `webrtc.lib`) | PeerConnection, ICE, DTLS-SRTP, RTP/RTCP, jitter buffer, Opus, VP8 | the only third-party binary, single static lib |
| Media Foundation (`mfplat/mfuuid/mfreadwrite`) | H.264/H.265 hardware encode/decode (MFT) | ships with Windows |
| WASAPI (`ole32` + `MMDeviceEnumerator`) | microphone shared-mode capture | ships with Windows |
| WinHTTP (`winhttp`) | signaling long poll | ships with Windows; avoids a WebSocket library |
| GDI (`user32/gdi32`) | rendering, double buffering | ships with Windows |
| D3D11 (`d3d11/dxgi`) | hardware decoder texture interop | ships with Windows |
| libyuv (`third_party/libyuv` in webrtc tree) | I420 <-> NV12, ARGB conversion | headers + implementation inside `webrtc.lib` |
| abseil-cpp (`third_party/abseil-cpp`) | required by webrtc public headers | headers only |
| Python 3 standard library | signaling server | no pip packages |

### 4.2 Main APIs used

#### WebRTC (`webrtc.lib`)

| API | Where | Purpose |
| --- | --- | --- |
| `webrtc::InitializeSSL()` | `p2p_media.cpp` | SSL init required by DTLS |
| `webrtc::Thread::CreateWithSocketServer()` / `Create()` | `p2p_media.cpp` | the net / work / sig threads |
| `webrtc::EnableMedia(dep)` | `p2p_media.cpp` | m140 has media engine disabled by default; must be enabled |
| `webrtc::CreateModularPeerConnectionFactory(dep)` | `p2p_media.cpp` | modular PCF (custom codec factories) |
| `webrtc::EnvironmentFactory` + `FieldTrialsView` | `p2p_media.cpp` | inject `WebRTC-FlexFEC-03-Advertised` |
| `PeerConnectionFactoryInterface::CreateVideoTrack/CreateAudioTrack` | `p2p_media.cpp` | create local tracks |
| `PeerConnectionFactoryInterface::CreatePeerConnectionOrError` | `p2p_session.cpp` | create the PC |
| `PeerConnectionInterface::AddTrack` | `p2p_session.cpp` | attach audio/video tracks |
| `PeerConnectionInterface::CreateOffer/CreateAnswer` | `p2p_session.cpp` | SDP generation |
| `PeerConnectionInterface::SetLocalDescription/SetRemoteDescription` | `p2p_session.cpp` | apply SDP (async observer) |
| `RtpTransceiverInterface::SetCodecPreferences` | `p2p_session.cpp` | FEC/codec priority in SDP (signaling thread only) |
| `PeerConnectionInterface::SetAudioRecording(false)` | `p2p_session.cpp` | disable ADM recording to avoid double audio |
| `PeerConnectionObserver::OnIceCandidate/OnTrack/OnConnectionChange` | `p2p_session.cpp` | ICE, remote tracks, connection state |
| `PeerConnectionInterface::GetStats` | `p2p_session.cpp` | per-second RTP/RTCP snapshot |
| `VideoTrackSourceInterface` / `VideoSinkInterface` | `local_video_source.h`, `video_window.cpp` | custom source and render sink |
| `AudioSourceInterface` / `AudioTrackSinkInterface` | `audio_capture.h` | custom PCM source |
| `VideoEncoderFactoryTemplate` / `VideoDecoderFactoryTemplate` (libvpx VP8 adapter) | `video_codec_select.cpp` | VP8 software fallback |
| `CreateVideoRtpDepacketizer(kVideoCodecH265)` | `video_codec_select.cpp` | probe whether the lib contains H265 RTP |

#### Media Foundation (`mf_video_codec.cpp`)

| API | Purpose |
| --- | --- |
| `MFStartup(MF_VERSION, MFSTARTUP_LITE)` | process-wide MF init (idempotent) |
| `MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER/DECODER, MFT_ENUM_FLAG_HARDWARE, ...)` | enumerate hardware MFTs only |
| `IMFTransform::GetAttributes` + `MF_TRANSFORM_ASYNC` / `MF_TRANSFORM_ASYNC_UNLOCK` | unlock async MFT |
| `IMFMediaEventGenerator::GetEvent` + `METransformNeedInput` / `METransformHaveOutput` | event-driven feed/drain loop |
| `MFCreateMediaType` + `MFVideoFormat_H264/H265/_ES` + `MFVideoFormat_NV12` | input/output type negotiation |
| `MFCreateSample` / `MFCreateMemoryBuffer` | samples and buffers |
| `IMFTransform::ProcessInput` / `ProcessOutput` | encode/decode main loop (backpressure + error recovery) |
| `ProcessMessage(FLUSH / NOTIFY_BEGIN_STREAMING / NOTIFY_START_OF_STREAM / NOTIFY_END_OF_STREAM)` | stream state control |
| `ICodecAPI` + `MF_LOW_LATENCY` / `CODECAPI_AVLowLatencyMode` | low-latency mode (same GUID) |

#### WASAPI / Win32 / WinHTTP

| API | Where | Purpose |
| --- | --- | --- |
| `CoCreateInstance(MMDeviceEnumerator)` | `audio_capture.cpp` | enumerate audio devices |
| `IMMDevice::Activate(IAudioClient)` | `audio_capture.cpp` | open the capture client |
| `IAudioClient::Initialize(AUDCLNT_SHAREMODE_SHARED, ...)` | `audio_capture.cpp` | shared mode (dual instances coexist) |
| `IAudioCaptureClient::GetBuffer/ReleaseBuffer` | `audio_capture.cpp` | pull PCM (10 ms / 480 samples) |
| `WinHttpOpen/Connect/OpenRequest/SendRequest/ReadData` | `signal_client.cpp` | long poll |
| `CreateWindowEx/RegisterClass` + `SetWindowPos` | `video_window.cpp` | window creation, 1:1 first-frame fit, multi-instance placement |
| `StretchDIBits` + `BitBlt` + `CreateCompatibleDC` | `video_window.cpp` | GDI double-buffered drawing |
| `SetConsoleOutputCP(CP_UTF8)` | `log.h` | readable UTF-8 console output |

### 4.3 Codec policy

`--codec` decides which codecs are injected and their SDP priority:

```
auto  -> H265 (if webrtc.lib has RTP H265 AND local HW codec exists)
      -> H264 (local HW codec exists)
      -> VP8  (libvpx software, always available)
h265  -> prefer H265 only, fall back in auto order if HW is missing
h264  -> prefer H264 only, fall back to VP8
vp8   -> force software (control group)
```

The probe result is printed at startup, for example:

```
[codec] policy=auto hw(H265=no H264=yes) order=H264 > VP8
[mf] H264 hardware encoder ready 1920x1080@60 bitrate=300000 async=1
[mf] H264 encoder using MFT: Intel(R) Quick Sync Video H.264 Encoder MFT
```

> Note: H265 needs both a local hardware MFT **and** a `webrtc.lib` built with
> `RTC_ENABLE_H265` (RTP packetization/depacketization is conditionally compiled).
> Advertising H265 without it gives "sending increases, receiving stays 0" on the peer,
> or a null-depacketizer crash on the first frame. The code probes
> `CreateVideoRtpDepacketizer(kVideoCodecH265)` returning nullptr before advertising.

---

## 5. How the Project Runs

### 5.1 Signaling sequence

```
win1                          signaling_server.py                     win2
 │  POST /join  (room/peer lines)    │                                  │
 ├─────────────────────────────────>│<─── POST /join (room/peer) ──────┤
 │                                  │                                  │
 │  GET /poll?room&peer&since=0      │  GET /poll?room&peer&since=0     │
 │  (server holds 8s, client read timeout 15s)                          │
 ├─────────────────────────────────>│<─────────────────────────────────┤
 │<── "1\nwin2" (peer present) ──────┤── "1\nwin1" ────────────────────>│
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
 │         DTLS-SRTP direct connection (server no longer involved)    │
 │<═══════════════════════════════════════════════════════════════════>│
```

### 5.2 Client startup flow

1. `main.cpp` parses the command line into `SessionOptions`
2. `VideoWindow::Create()`: register class, create window, start the message loop
3. `P2pMedia::Instance()`: `InitializeSSL` -> net/work/sig threads -> `EnableMedia` ->
   inject FEC FieldTrial -> `CreateModularPeerConnectionFactory`
4. Create tracks: `LocalVideoSource` + `CameraCapturer`/`PatternSource`, `WasapiMicCapture` + `PcmAudioSource`
5. `P2pSession::Start()`: `CreatePeerConnectionOrError` -> `AddTrack` -> `SignalClient::Join()`
   (POST /join) -> start the `/poll` long-poll thread
6. Peer found -> `CreateOffer` + `SetLocalDescription`, SDP sent via `/send`
7. Peer replies -> `CreateAnswer` + `SetLocalDescription`; both sides exchange candidates
8. ICE connected -> DTLS handshake -> SRTP-encrypted direct RTP
9. Remote track `OnTrack` -> `FrameSink` gets the first frame -> window fits 1:1 to real size
10. Stats thread runs `GetStats` every second and prints `[per-sec]` / `[lat-*]` lines

### 5.3 Two instances on one machine

A camera is exclusive on Windows (DirectShow refuses a second opener by default), so the
second process must use the synthetic source:

```powershell
# terminal 1
python signaling_server.py
# terminal 2: real camera
.\build\win_p2p.exe --room demo --peer win1
# terminal 3: synthetic pattern (1080p baseline)
.\build\win_p2p.exe --room demo --peer win2 --pattern
```

---

## 6. Build and Run

### 6.1 Requirements

| Item | Requirement |
| --- | --- |
| OS | Windows 10 / 11 x64 |
| Compiler | clang-cl (Chromium `third_party/llvm-build`) or MSVC 2022 |
| Build | CMake >= 3.16 + Ninja |
| WebRTC | prebuilt `webrtc.lib` (libwebrtc m140; ABI must match compiler/macros) |
| Python | signaling server only, 3.x stdlib |

### 6.2 Build commands

```powershell
# configure (clang-cl + Ninja)
cmake -B build -G Ninja `
  -DCMAKE_CXX_COMPILER=D:/webrtc/src/third_party/llvm-build/Release+Asserts/bin/clang-cl.exe `
  -DLIBWEBRTC_BINARY_PATH=D:/webrtc/src/out/Default/obj `
  -DLIBWEBRTC_INCLUDE_PATH=D:/webrtc/src

# build
cmake --build build
```

Output: `build\win_p2p.exe` (static CRT, no DLL dependencies, can be copied to another machine).

With MSVC 2022:

```powershell
cmake -B build-msvc -G "Visual Studio 17 2022" -A x64 `
  -DLIBWEBRTC_BINARY_PATH=D:/webrtc/src/out/Default/obj `
  -DLIBWEBRTC_INCLUDE_PATH=D:/webrtc/src
cmake --build build-msvc --config Release
```

### 6.3 Key build parameters (and why)

| Parameter | Reason |
| --- | --- |
| `CMAKE_CXX_STANDARD 20` | libwebrtc m140 public headers use C++20 (`std::span`, `absl::AnyInvocable`) |
| `/utf-8` | sources contain Chinese comments; otherwise MSVC warns C4819 / mangles text |
| `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` | Chromium uses the static CRT; must match `webrtc.lib` or CRT symbols clash at link time |
| `WEBRTC_WIN` | enable the Windows header branches |
| `NOMINMAX` / `WIN32_LEAN_AND_MEAN` | stop `windows.h` min/max macros from breaking `std::min`, keep headers lean |
| `RTC_ENABLE_WIN_WGC` | **must match how `webrtc.lib` was built**: WGC-related class layouts change with this macro; a mismatch compiles and links but crashes at runtime |
| `-DLIBWEBRTC_BINARY_PATH` / `LIBWEBRTC_INCLUDE_PATH` | validated at configure time with `FATAL_ERROR` to avoid silently using a stale lib |

Linked system libraries: `ws2_32 secur32 crypt32 winmm dwmapi iphlpapi winhttp dmoguids
wmcodecdspuuid amstrmid msdmo user32 gdi32 shell32 d3d11 dxgi mfplat mfuuid mfreadwrite
ole32 shcore`.

### 6.4 Where `webrtc.lib` comes from (ABI requirements)

`webrtc.lib` is a single-file static library built from the libwebrtc **m140** branch
(Chromium emits a set of `obj/*.obj`, merged with `lib.exe`/`llvm-lib`, or a `webrtc.lib`
target directly). Requirements:

1. **Same compiler**: clang-cl lib needs clang-cl; MSVC lib needs MSVC
2. **Same CRT**: static `MultiThreaded` (Chromium default)
3. **Same macros**: `WEBRTC_WIN`, `RTC_ENABLE_WIN_WGC`, `RTC_ENABLE_H265` (if H265 is wanted)
4. **Same C++ standard**: C++20
5. **Headers from the same tree**: `LIBWEBRTC_INCLUDE_PATH` must be the exact `src` used to build the lib

Reference m140 arguments (for context only; use whatever your build config really used):

```
gn gen out/Default --args="is_clang=true is_debug=false is_component_build=false \
  rtc_include_tests=false rtc_build_examples=false rtc_build_tools=false \
  use_custom_libcxx=false symbol_level=0 rtc_enable_h265=true"
ninja -C out/Default webrtc
```

> `rtc_enable_h265=true` decides whether `RTC_ENABLE_H265` is defined, which decides whether
> H265 RTP packetization/depacketization exists at all. Without it this project falls back
> to H264/VP8 instead of crashing.

### 6.5 Running

```powershell
python signaling_server.py                              # listens on 0.0.0.0:8080
.\build\win_p2p.exe --room demo --peer win1            # machine A (camera)
.\build\win_p2p.exe --room demo --peer win2 --pattern  # machine B / second local instance
```

Common flags:

| Flag | Meaning |
| --- | --- |
| `--server URL` | signaling URL, default `http://127.0.0.1:8080` |
| `--room NAME` / `--peer ID` | room id and own id; two peers in one room auto-pair |
| `--stun URL` / `--ice` | STUN/TURN for NAT traversal |
| `--camera N` | camera index; defaults to the first device |
| `--pattern` / `--pattern-noise` | synthetic color bars / bars + noise (second local instance) |
| `--size WxH` | requested resolution, default `1920x1080`; if unsupported the real capability is used and logged |
| `--fec none\|ulpfec\|flexfec\|both` | FEC policy |
| `--codec auto\|h265\|h264\|vp8` | codec policy |
| `--economy` | economy mode (30fps -> 10fps, half resolution) |
| `--no-video` / `--no-audio` | disable video / audio |

---

## 7. Measured baseline (local Intel QSV, two instances on one machine)

| Metric | Value |
| --- | --- |
| Video encoder | H.264 hardware MFT (Intel(R) Quick Sync Video) |
| 1080p pattern source | 1920x1080@30, ~1.5-2.5 Mbps, 0% packet loss |
| Camera | hardware max 1280x720@30 (no 1080p mode; logged explicitly) |
| End-to-end latency | stable 32-45 ms (capture -> encode -> network -> jitter buffer -> decode -> render) |
| Long-run stability | hours without disconnect, memory growth, or latency build-up |

> Whether 1080p is achievable **depends only on hardware**. This project never upscales:
> if the camera has no 1080p mode it captures at the highest real mode and prints
> "device does not support 1920x1080: hardware max is WxH@F" at startup.

---

## 8. Runtime log samples

> Excerpts captured from a real run on this machine (two instances on one box: win1 on a
> real camera, win2 on the synthetic pattern source). Numbers vary with hardware and
> policy, but the **format is character-for-character what the code prints**, so you can
> filter it with `Select-String` or a regex. Logs go to both the console and
> `%APPDATA%\video_meeting\client_log.txt`.

### 8.1 Log format and tags

Format: `[HH:MM:SS][tag] message`. Tags:

| tag | Source | Meaning |
| --- | --- | --- |
| `app` | `main.cpp` | startup arguments, message loop, shutdown |
| `codec` | `video_codec_select.cpp` | codec policy and hardware probing result |
| `media` | `p2p_media.cpp` / `p2p_session.cpp` | media engine, factory, video source fallback |
| `mf` | `mf_video_codec.cpp` | Media Foundation MFT enumeration / init / runtime |
| `camera` | `camera_capturer.cpp` | device, capability list, real resolution |
| `pattern` | `pattern_source.cpp` | synthetic source |
| `audio` | `audio_capture.cpp` | microphone |
| `signal` | `signal_client.cpp` / `p2p_session.cpp` | long poll and signaling messages |
| `ice` / `pc` | `p2p_session.cpp` | ICE state, remote track |
| `fec` | `p2p_session.cpp` | FEC negotiation, weak-network diagnostics |
| `stats` | `p2p_session.cpp` | per-second RTP statistics |
| `lat-<peer>` | `latency_stats.h` | per-second latency breakdown (peer name separates processes) |

### 8.2 Startup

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

The two lines that matter most:

- `[camera] 设备不支持 1920x1080…` ("device does not support 1920x1080") — an **explicit
  capability verdict**, not a silent downgrade;
- `[mf] … 使用 MFT: …` — answers "did we actually go hardware" and which MFT was picked.

### 8.3 Signaling and connection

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

`[最终生效]` ("finally in effect") only appears on the **remote answer** — that is the
single authoritative source of the negotiated result. The FEC in our own offer only says
"we would like to use it"; the peer may refuse.

### 8.4 Per-second statistics (the core line)

```
[20:31:07][stats] [每秒] 收 1280x720 帧率=29.9fps 码率=1480kbps 丢包=0.00%(0/1480) 抖动=1.8ms NACK+0 FEC收+0 弃+0 解码+30 PLI+0 | 发 1280x720 帧率=30.0fps 码率=1520kbps 目标=2000kbps NACK+0 重传+0 编码+30
[20:31:07][stats] [收-音频] 收包=50 抖动=0.4ms 缓冲/样本=20.0ms 目标/样本=20.0ms 最小/样本=10.0ms
```

Field meanings:

| Field | Meaning |
| --- | --- |
| `收 WxH` / `发 WxH` | actual receive / send resolution (from RTP stats frame_width/height) |
| `帧率` | per-second delta ÷ measured interval (`steady_clock`), no assumption that the callback fires exactly every 1 s |
| `码率` | per-second byte delta × 8 ÷ interval |
| `丢包=x%(lost/recv)` | lost vs received ratio within this second |
| `抖动` | RTCP `jitter`, milliseconds |
| `NACK+` | receive side: NACKs we sent; send side: NACKs the peer sent |
| `FEC收 / 弃` | FEC packets received / FEC packets discarded this second |
| `解码+` | frames decoded this second |
| `PLI+` | keyframe requests this second (appears on artifacts or first frame) |
| `目标` | target bitrate on the send side (from congestion control) |
| `重传+` | RTX retransmitted packets this second |
| `编码+` | frames encoded this second |

> Cross-check: `发 帧率` and `编码+` should be close. If `编码+` is clearly lower than
> `发 帧率`, frames are being dropped in the pacer. If `收 帧率` is far below `发 帧率`,
> look at packet loss and the jitter buffer first.

### 8.5 Latency breakdown

```
[20:31:07][lat-win1] 链路合计≈38.6ms | 各阶段(平均/最大) 采集-生成=0.42/1.10ms(n=30) 采集-回调=0.31/0.90ms(n=30) 编码-端到端=12.40/18.20ms(n=30) 发送-pacer排队=3.10/6.00ms(n=30) 接收-jitterbuffer=14.20/20.50ms(n=30) 解码-排队=8.10/12.30ms(n=30) 渲染-排队=0.20/0.60ms(n=30)
```

- Each item is `stage=average/max ms(n=samples)`
- `链路合计` ("chain total") only sums the 7 one-way stages and **does not double count**:
  `编码-端到端` already contains conversion / feeding / output pulling / driver-internal
  queueing, and `解码-排队` already contains the decoder internals; adding the sub-items
  again would inflate the total
- Every sample uses one and the same clock base (QPC). **Never** subtract QPC from a
  frame's `timestamp_us`; the two bases differ and you invent 20~35 ms out of nothing

### 8.6 Weak network and FEC

```
[20:31:41][fec] ===== 弱网检测：进入弱网（第 1 次），开始输出 FEC 详细日志 =====
[20:31:41][fec] FEC 协商=ULPFEC(+RED) 已启用=是 实际收FEC包=是 | 本端丢包=3.42%(51/1490) 抖动=42.3ms 每秒NACK=24 每秒重传收=31
[20:31:41][fec] FEC 计数：收=612(+18) 弃=104(+3) 恢复=508(+15) 恢复率=83.0% fec_ssrc=1 | 解码=1440(+29) 冻结=0(+0) 1280x720
[20:31:41][fec] 对端侧：远端上报丢包=2.90%(43) RTT=18.4ms | 对端NACK=22(+22) 重传发=31(+31) 发包=1490
[20:31:42][fec] [弱网第2秒] FEC=ULPFEC(+RED) 丢包=3.10% 抖动=40.1ms NACK+22 FEC收+17 弃+3 恢复+14(82.4%) RTX收+28 对端NACK+22 重传发+29 解码+30 冻结+0 远端丢包=2.70% RTT=18.1ms
[20:31:52][fec] ===== 弱网恢复：持续 11 秒，FEC 累计恢复 508 包（收=612 弃=104），当前丢包=0.00% 抖动=1.6ms =====
```

Weak-network thresholds (any one triggers the state): local loss >= 5%, jitter >= 40 ms,
NACKs per second >= 20, peer-reported loss >= 5%, peer NACKs per second >= 20. The banner
is printed only on state changes; while the state lasts there is one incremental line per second.

> Debugging order for "negotiated but not working": is `协商=` present → is `已启用=`
> `是(未收到FEC包)` ("enabled, but no FEC packets received") → is the recovery rate too low
> (the FEC packets themselves are being lost, i.e. the link is beyond repair by FEC).

### 8.7 Common error lines

| Log | Meaning / action |
| --- | --- |
| `[mf] H264 编码 MFT 枚举为空 hr=0x…` | no hardware encoder MFT on this machine, falls back to VP8 software |
| `[mf] H264 ProcessInput 背压 NOTACCEPTING 累计 N 次` | encoder queue full, normal backpressure, not an error |
| `[mf] H264 驱动进入错误态，重建编码器` | driver error self-healing; if frequent, check the GPU driver |
| `[camera] 启动采集失败: …（设备可能被其他程序独占…）` | the second local instance fights over the camera; use `--pattern` |
| `[media] 摄像头不可用 → 回落合成图案源` | same as above, an expected fallback, not a crash |
| `[fec] 策略=flexfec 未匹配到可用 codec，保持默认协商` | FlexFEC not compiled in or the trial did not apply |
| `[signal] 轮询失败，1s 后重试` | signaling server down or network hiccup |

### 8.8 Log forensics

```powershell
# per-second statistics only
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[每秒\]'
# latency breakdown only
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[lat-'
# FEC / weak network only
Get-Content "$env:APPDATA\video_meeting\client_log.txt" | Select-String '\[fec\]'
# last step before a crash / hang
Get-Content "$env:APPDATA\video_meeting\client_log.txt" -Tail 30
```

The black box file is **flushed line by line**: when a process is killed or the machine
hangs, the console buffer is lost but the file is not — its last line is where it stopped.

---

## 9. Pitfalls hit (symptom -> root cause -> fix)

| # | Symptom | Root cause | Fix |
| --- | --- | --- | --- |
| 1 | Link error LNK1104 (permission denied) on `win_p2p.exe` | the previous exe was still running and held the file | `Stop-Process` the old process before linking |
| 2 | Picture shrank after opening two windows | `TileMultiInstance()` resized windows to 1/n of the screen to tile them | replaced by `PlaceMultiInstance()` using `SetWindowPos` with `SWP_NOSIZE`: reposition only, never resize; cascade if the screen is too small |
| 3 | Camera silently dropped to 720p although 1080p was requested | `GetBestMatchedCapability` fails on the DirectShow backend and the code fell back silently | enumerate all capabilities, take the max, and print "device does not support 1920x1080: hardware max WxH@F"; never upscale |
| 4 | Default launch always showed color bars, camera never opened | `Args::camera` defaults to `-1` and was written unconditionally into `SessionOptions`; `GetDeviceName(uint32_t)` turned `-1` into `0xFFFFFFFF`, so name/guid were empty | only override when `args.camera >= 0` |
| 5 | Peer heard doubled / pitched audio | custom WASAPI capture and ADM recording both fed the same send stream | `pc->SetAudioRecording(false)`: stop recording only, keep playback |
| 6 | Once the encoder errored, every frame returned `E_FAIL` | after a driver error the MFT enters a permanent error state | `NOTIFY_END_OF_STREAM` + `COMMAND_FLUSH` to self-heal, recreate the encoder if it still fails |
| 7 | Encode/decode latency stats inflated by 20-35 ms | `steady_clock` (QPC) and webrtc's internal `timeGetTime()` have a fixed clock offset; subtracting them directly pollutes the number | always measure with a single clock base; never subtract QPC from frame `timestamp_us` |
| 8 | 1080p window blown up to 1920x1088 | H.264's 1080 is padded to 1088 in I420 buffers (16-alignment) | use the visible height of the frame, not the buffer height |
| 9 | FlexFEC advertised but never negotiated | the FieldTrial was set after the PCF was created, when the capability table was already fixed | inject `WebRTC-FlexFEC-03-Advertised` through `EnvironmentFactory` + a custom `FieldTrialsView` **before** `CreateModularPeerConnectionFactory` |
| 10 | H265 advertised, peer receive stayed 0, sometimes `0xC0000005` | the prebuilt lib did not define `RTC_ENABLE_H265`, so `CreateVideoRtpDepacketizer(kVideoCodecH265)` returned null and the first frame dereferenced it | probe the depacketizer at startup; if null, do not advertise H265 and fall back to H264/VP8 |
| 11 | All media APIs returned `nullptr`, tracks could not be created | m140 disables the media engine by default | call `webrtc::EnableMedia(dep)` before creating the PCF |
| 12 | `SetCodecPreferences` had no effect on SDP, occasional crash | the API may only be called on the signaling thread | dispatch through the `p2p-sig` thread's `Invoke` |
| 13 | Camera ran at only 10 fps | requesting I420 made the driver fall back to uncompressed YUY2; USB2 bandwidth plus auto-exposure downshift | prefer NV12/MJPG; dim light shortens exposure and drops frames — hardware behavior |
| 14 | Many duplicate CRT symbols at link time | app used the dynamic CRT while `webrtc.lib` used the static CRT | unify on `MultiThreaded` |
| 15 | Garbled Chinese text in the console | sources are UTF-8 but MSVC parsed them with the local code page | `/utf-8` + `SetConsoleOutputCP(CP_UTF8)` |
| 16 | Random crash in the `GetStats` callback after long runs | the callback captured `this` by reference and was called after the session was destroyed | capture diagnostic state by value via `shared_ptr`; the callback only touches captured objects |
| 17 | Compiles and links, then crashes on a WGC-related path | `RTC_ENABLE_WIN_WGC` did not match the `webrtc.lib` build, so header class layouts differed | macros must match the library build exactly |
| 18 | Occasional tearing / corrupted picture | GDI handles used across threads | frame callbacks only convert and `PostMessage`; all drawing stays on the UI thread |

---

## 10. Signaling protocol (dependency-free HTTP, plain-text line protocol)

Server: `signaling_server.py`, Python3 stdlib `ThreadingHTTPServer`, in-memory room table,
automatic peer timeout, no authentication.

| Endpoint | Method | Request | Response |
| --- | --- | --- | --- |
| `/join` | POST | two lines: `room` / `peer` | first line = number of other peers, then one peer name per line |
| `/poll` | GET | `?room=&peer=&since=` | first line = message count N, then 4 lines per message: `seq` / `from` / `type` / `base64(payload)` |
| `/send` | POST | 5 lines: `room` / `from` / `to` / `type` / `base64(payload)`; `to=*` broadcasts to other peers in the room | `OK` |

Message types: `offer`, `answer`, `candidate`, `bye`.

- Long poll: the server holds for at most 8 s; the client read timeout is 15 s and retries after 1 s
- Payloads are always base64 single-lined: SDP is multi-line text and a candidate is
  `mid\nmlineIndex\ncandidate line` on the wire, so base64 lets them fit the line protocol
- `since` is the message sequence number: the client only applies `seq > since`, giving
  natural deduplication and safe reconnect behavior
- The server never parses SDP, it only routes by peer, so it can be swapped for any
  long-poll-capable middleware

---

## 11. Known limitations

- A camera is exclusive on Windows; the second local instance must use `--pattern`
- H265 availability depends on `RTC_ENABLE_H265` in `webrtc.lib` and a local hardware MFT
- Only `MFT_ENUM_FLAG_HARDWARE` MFTs are enumerated; without hardware the project falls back
  to libvpx VP8 software encode/decode
- Camera frame rate depends on light/exposure (auto downshift in dim light), unrelated to the codec chain
- The signaling server is in-memory and unauthenticated; LAN testing only
- Rendering is GDI software drawing; 4K and above should move to D3D11/DComp

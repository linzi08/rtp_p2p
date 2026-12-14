// =============================================================================
// Media Foundation 硬件编解码器（H.264 / H.265）
//
// 定位：本文件只负责"一种 codec 的一种实现"，不做任何策略选择。
//   选谁、谁优先、失败了怎么回落，全部在 video_codec_select.h 里。
//
// 拆开的原因：
//   - MF 的实现细节（MFT 枚举、NV12、Annex-B、异步事件）容易出错，把它关在
//     一个可替换的壳里，出问题只影响这一条实现，不影响整条链路；
//   - 选择层可以脱离 MF 单独测试（Probe 返回 false 就等于"没有这个 provider"）。
//
// 两个必须知道的 MF 概念：
//   1) MFT（Media Foundation Transform）就是编解码器插件。硬件 MFT 由显卡驱动
//      注册，必须用 MFTEnumEx + MFT_ENUM_FLAG_HARDWARE 才能只枚举到硬编硬解。
//   2) 硬件 MFT 分同步和异步两种。NVIDIA NVENC 的 MFT 是同步的；Intel QSV 的
//      MFT 是异步的（必须先 MF_TRANSFORM_ASYNC_UNLOCK，再走
//      IMFMediaEventGenerator 的 METransformNeedInput / METransformHaveOutput
//      事件驱动）。两条路径本文件都实现，运行时按 MF_TRANSFORM_ASYNC 自动分派。
//
// 颜色格式：MFT 只吃 NV12（半平面 YUV），WebRTC 给的是 I420（三平面），
//   所以进编码器前 I420->NV12，出解码器后 NV12->I420。
//
// 码流格式：编码输出用 *_ES（Elementary Stream，即 Annex-B，带 00 00 00 01
//   起始码）。WebRTC 的 H264/H265 RTP 打包器就吃 Annex-B，SPS/PPS 会随关键帧
//   一起打包，不需要单独往 CodecSpecificInfo 里塞。
// =============================================================================
#pragma once

#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <api/video_codecs/video_decoder.h>
#include <api/video_codecs/video_encoder.h>

#include <memory>

namespace vm::media {

enum class MfCodecKind {
    kH264,
    kH265,
};

// "H264" / "H265"，用于日志和 SDP 名字（与 webrtc 的 codec 名字一致）
const char* MfCodecName(MfCodecKind kind);

// 探测本机是否注册了对应方向的 MFT。
// 只做"枚举 + 激活"，不做完整初始化（初始化要分辨率和码率，探测阶段没有）。
// 返回 true 只代表"驱动里有这个东西"，真正能不能跑由 InitEncode 决定；
// InitEncode 失败时选择层会回落到下一个 provider。
//
// 编码：只认硬件 MFT（MFT_ENUM_FLAG_HARDWARE）。Windows 没有内置的 H.264/HEVC
//   软编 MFT，所以编码能力等于硬件能力。
// 解码：硬件优先，硬件没有时回落系统内置软解 MFT。实测多数显卡的解码走
//   DXVA/D3D11VA，根本不注册解码 MFT（本机只枚举到 MJPEG 硬解），
//   若坚持"必须硬解"会导致 H.264/H.265 完全不可用。
bool MfProbeHardwareEncoder(MfCodecKind kind);
bool MfProbeDecoder(MfCodecKind kind);

// 创建实例。硬件 MFT 不可用时返回 nullptr（调用方负责回落）。
std::unique_ptr<webrtc::VideoEncoder> MfCreateEncoder(MfCodecKind kind);
std::unique_ptr<webrtc::VideoDecoder> MfCreateDecoder(MfCodecKind kind);

// 进程级 MF 初始化（幂等）。P2pMedia::Init 里调一次即可。
// 内部保证 MFStartup 只成功调用一次；不做 MFShutdown，因为 WebRTC 自己也可能
// 用到 MF，提前关掉会影响其它模块。
void MfEnsureStarted();

}  // namespace vm::media
// =============================================================================
// P2P 媒体引擎：PeerConnectionFactory + 本地轨道工厂
//
// 与 video_meeting 的 media_engine 区别：
//   - 去掉了 mediasoupclient 硬编解码注入（P2P 直连不需要 SFU 补丁）
//   - 保留同样的构建方式：CreateModularPeerConnectionFactory + EnableMedia
//     （m140 媒体引擎默认关闭，必须显式 EnableMedia，否则没有编解码器/ADM）
//   - 该 PCF 同时用于"创建轨道"和"创建 PeerConnection"，是 P2P 直连的唯一工厂
//
// FEC 说明（webrtc m140）：
//   RED / ULPFEC 是视频引擎默认能力，任何 PCF 都会在 SDP 里宣告；
//   FlexFEC 只有在 field trial "WebRTC-FlexFEC-03-Advertised/Enabled" 打开时
//   才作为「发送」能力宣告（见 media/engine/webrtc_video_engine.cc 的
//   GetDefaultSupportedFormats）。所以这里注入自定义 FieldTrialsView。
//   能力列表在 PCF 创建时就固定，必须在这一层注入；放在
//   PeerConnectionDependencies::trials 只影响 PC 层，改不了视频引擎能力。
//
// 远端音频播放：EnableMedia 内部会创建 ADM（Windows 音频设备模块），
// 收到远端音频轨后由库内 AudioState 自动混音播放，应用层不需要写播放代码。
// =============================================================================
#pragma once

#include <api/media_stream_interface.h>
#include <api/peer_connection_interface.h>
#include <rtc_base/thread.h>

#include <memory>
#include <string>

#include "local_video_source.h"
#include "video_codec_select.h"

namespace vm::media {

class P2pMedia {
public:
    static P2pMedia& Instance();

    // 进程一次：InitializeSSL + 三线程 + 模块化 PCF（EnableMedia 启用媒体引擎）
    bool Init(CodecPolicy codecPolicy = CodecPolicy::kAuto);
    void Shutdown();

    webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory() const {
        return pcf_;
    }

    // signaling 线程：SetCodecPreferences 必须在 signaling 线程调用，
    // 上层用 Invoke 切过去（见 P2pSession::ApplyCodecPreferences）
    webrtc::Thread* signalingThread() const { return signalingThread_.get(); }

    // m140 签名：CreateVideoTrack(源, label) / CreateAudioTrack(label, 源)
    webrtc::scoped_refptr<webrtc::VideoTrackInterface> CreateVideoTrack(
        webrtc::scoped_refptr<LocalVideoSource> source, const std::string& id);
    // ADM 录音版的音频源（走硬件采集 + AudioProcessing，带 AEC/NS/AGC）。
    // 当前 P2pSession 不用它：本地采集走 media/audio_capture.h 的自实现源，
    // 且 pc->SetAudioRecording(false) 关掉了 ADM 录音。需要回声消除时可切回来。
    webrtc::scoped_refptr<webrtc::AudioSourceInterface> CreateAudioSource();
    webrtc::scoped_refptr<webrtc::AudioTrackInterface> CreateAudioTrack(
        webrtc::scoped_refptr<webrtc::AudioSourceInterface> source, const std::string& id);

private:
    P2pMedia() = default;

    std::unique_ptr<webrtc::Thread> networkThread_;
    std::unique_ptr<webrtc::Thread> workerThread_;
    std::unique_ptr<webrtc::Thread> signalingThread_;
    webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> pcf_;
};

}  // namespace vm::media
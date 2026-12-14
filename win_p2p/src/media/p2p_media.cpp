#include "p2p_media.h"

#include "mf_video_codec.h"
#include "../util/log.h"

#include <api/audio_codecs/builtin_audio_decoder_factory.h>
#include <api/audio_codecs/builtin_audio_encoder_factory.h>
#include <api/create_modular_peer_connection_factory.h>
#include <api/enable_media.h>
#include <api/environment/environment_factory.h>
#include <api/field_trials_view.h>
#include <api/video_codecs/video_decoder_factory_template.h>
#include <api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h>
#include <api/video_codecs/video_encoder_factory_template.h>
#include <api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h>
#include <absl/strings/string_view.h>
#include <rtc_base/ssl_adapter.h>

namespace vm::media {

static const char* TAG = "media";

namespace {

// 最小 FieldTrialsView 实现。
// 预编译 webrtc.lib 只导出了 FieldTrialsView 的接口（虚函数），没有导出
// FieldTrials 这个具体类的构造函数，所以这里自己实现 Lookup。
//
// 只开一个开关：WebRTC-FlexFEC-03-Advertised。
// m140 的 media/engine/webrtc_video_engine.cc 里，FlexFEC 只有在
//   is_decoder_factory || trials.IsEnabled("WebRTC-FlexFEC-03-Advertised")
// 时才进入支持格式列表；收方向始终支持，发方向必须靠这个 trial。
//
// Lookup 返回值约定：返回 "Enabled" 视为开启（IsEnabled 只认这个字符串），
// 返回空字符串表示"该开关未设置"，其余 trial 一律走默认值，不影响其它特性。
class FlexFecFieldTrials : public webrtc::FieldTrialsView {
public:
    std::string Lookup(absl::string_view key) const override {
        if (key == "WebRTC-FlexFEC-03-Advertised") {
            return "Enabled";
        }
        return std::string();
    }
};

}  // namespace

P2pMedia& P2pMedia::Instance() {
    static P2pMedia inst;
    return inst;
}

bool P2pMedia::Init(CodecPolicy codecPolicy) {
    static bool inited = false;
    if (inited) return true;
    inited = true;

    // webrtc 全局初始化（幂等）
    webrtc::InitializeSSL();

    networkThread_   = webrtc::Thread::CreateWithSocketServer();
    workerThread_    = webrtc::Thread::Create();
    signalingThread_ = webrtc::Thread::Create();
    networkThread_->SetName("p2p-net", nullptr);
    workerThread_->SetName("p2p-work", nullptr);
    signalingThread_->SetName("p2p-sig", nullptr);
    networkThread_->Start();
    workerThread_->Start();
    signalingThread_->Start();

    webrtc::PeerConnectionFactoryDependencies dep;
    dep.network_thread        = networkThread_.get();
    dep.worker_thread         = workerThread_.get();
    dep.signaling_thread      = signalingThread_.get();
    dep.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
    dep.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
    // 视频编解码器必须显式注入：EnableMedia 只装配媒体引擎，不会给视频工厂兜底；
    // 缺了这两个工厂，视频 m-line 协商不出任何 payload type，
    // 表现就是"ICE 已连接但两端都看不到画面"。
    // 注入哪个工厂由 codecPolicy 决定（见 video_codec_select.h）：
    //   auto → H265 硬编硬解 > H264 硬编硬解 > VP8 软编软解；
    //   工厂的 GetSupportedFormats() 顺序就是 SDP 里的 codec 优先级。
    // 硬件探测依赖 MF 运行时，必须先 MFStartup 再枚举 MFT。
    MfEnsureStarted();
    dep.video_encoder_factory = CreateEncoderFactory(codecPolicy);
    dep.video_decoder_factory = CreateDecoderFactory(codecPolicy);
    LOGT(TAG, "%s", DescribeCodecPlan(codecPolicy).c_str());

    // FEC 能力注入（必须在 CreateModularPeerConnectionFactory 之前设置 env）：
    //   RED / ULPFEC —— 视频引擎默认就有，无需 trial；
    //   FlexFEC      —— 需要上面的 trial 才出现在发送能力列表里。
    // 实际用哪种由 P2pSession::ApplyCodecPreferences() 通过 SetCodecPreferences
    // 控制，最终以 SDP offer/answer 交换结果为准。
    //
    // 为什么必须在创建工厂前设置：codec 能力表是在工厂初始化时按 env 里的
    // field trial 计算出来的；工厂建完再改 trial 不会重建能力表，FlexFEC
    // 就永远匹配不到（ApplyCodecPreferences 里会打印"未匹配到可用 codec"）。
    // 启动链路：P2pSession::Start() → P2pMedia::Init()（本函数）→ 建工厂；
    // 工厂建好后才 CreatePeerConnection 与 SetCodecPreferences。
    webrtc::EnvironmentFactory envFactory;
    envFactory.Set(std::make_unique<const FlexFecFieldTrials>());
    dep.env = envFactory.Create();

    webrtc::EnableMedia(dep);

    pcf_ = webrtc::CreateModularPeerConnectionFactory(std::move(dep));
    if (!pcf_) {
        LOGT(TAG, "PeerConnectionFactory 创建失败");
        return false;
    }
    LOGT(TAG, "PeerConnectionFactory 就绪（VP8 软编软解 + 内建 ADM）");
    LOGT(TAG, "FEC 能力：RED/ULPFEC 默认可用，FlexFEC 已通过 trial 开启发送能力");
    return true;
}

webrtc::scoped_refptr<webrtc::VideoTrackInterface> P2pMedia::CreateVideoTrack(
    webrtc::scoped_refptr<LocalVideoSource> source, const std::string& id) {
    return pcf_->CreateVideoTrack(source, id);
}

webrtc::scoped_refptr<webrtc::AudioSourceInterface> P2pMedia::CreateAudioSource() {
    return pcf_->CreateAudioSource(webrtc::AudioOptions());
}

webrtc::scoped_refptr<webrtc::AudioTrackInterface> P2pMedia::CreateAudioTrack(
    webrtc::scoped_refptr<webrtc::AudioSourceInterface> source, const std::string& id) {
    return pcf_->CreateAudioTrack(id, source.get());
}

void P2pMedia::Shutdown() {
    LOGT(TAG, "媒体引擎关闭...");
    pcf_ = nullptr;
    if (signalingThread_) signalingThread_->Stop();
    if (workerThread_) workerThread_->Stop();
    if (networkThread_) networkThread_->Stop();
    signalingThread_.reset();
    workerThread_.reset();
    networkThread_.reset();
    LOGT(TAG, "媒体引擎已关闭");
}

}  // namespace vm::media
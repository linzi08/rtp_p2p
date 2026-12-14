// =============================================================================
// P2P 会话：把「信令 + 媒体 + PeerConnection」三者粘在一起
//
// 角色协商（不需要额外信令消息，靠 /join 返回的 existingPeers 决定）：
//   - 后加入者（existingPeers 非空）→ 主动 CreateOffer
//   - 先加入者（existingPeers 为空）→ 收到 offer 后 CreateAnswer
//   这和浏览器里"后进入房间的人拨号"的常见约定一致，两端规则统一即可。
//
// 连接过程：
//   1. 双方都加房间，后加入者拿到对端 peerId
//   2. offer/answer 走信令交换 SDP（unified plan，默认 VP8 + Opus，跨 Android/浏览器）
//   3. ICE candidate 逐条交换（candidate 以 "mid\nmline\nsdp" 编码后 base64）
//   4. 直连成功后 OnConnectionChange 回调 kConnected，媒体走 DTLS-SRTP 直通
//
// FEC（ULPFEC / FlexFEC）：
//   两条路都要走通，缺一不可：
//   (a) 能力：FlexFEC 发送能力靠 PCF 里的 field trial（见 p2p_media.cpp）；
//   (b) 选择：SetCodecPreferences 指定本地优先的 FEC 类型，写进 SDP，
//       对端 answer 里出现什么就是最终协商结果（LogNegotiatedCodec 打印）。
//   对端不支持时自动回落（例如 Android 侧没开 trial → answer 里没有 flexfec）。
// =============================================================================
#pragma once

#include <api/media_stream_interface.h>
#include <api/peer_connection_interface.h>
#include <api/video/video_sink_interface.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../media/audio_capture.h"
#include "../media/local_video_source.h"

namespace vm::media {
class CameraCapturer;
class PatternSource;
}  // namespace vm::media

namespace vm::net {
class SignalClient;
struct SignalMsg;
}  // namespace vm::net

namespace vm::p2p {

struct SessionOptions {
    std::string              server = "http://127.0.0.1:8080";
    std::string              room = "demo";
    std::string              peer = "win";
    std::vector<std::string> iceServers;       // 例如 stun:stun.l.google.com:19302
    bool                     enableVideo = true;
    bool                     enableAudio = true;
    int                      cameraIndex = 0;   // <0 表示自动（有设备取 0）
    bool                     forcePattern = false;  // 无摄像头/同机多开时用图案源
    // 图案源加噪声：彩条太平坦、编码器几乎不花时间，测不出真实编码延迟；
    // 同机双开时第二个进程拿不到摄像头，用"彩条+噪声"近似实拍复杂度。
    bool                     patternNoise = false;
    // 经济模式：采集侧 30fps→10fps、分辨率减半。弱机同机双开（两路 1080p
    // 软编）时 CPU 必然打满，用它验证"延迟是算力不够造成的"而不是链路问题。
    bool                     economy = false;
    // 请求分辨率（--size）。摄像头按此请求驱动，驱动不支持则取最接近档位；
    // 图案源直接按此尺寸生成；窗口按收到的画面分辨率 1:1 显示。
    int                      width  = 1920;
    int                      height = 1080;
    // ------------------------------------------------------------------
    // FEC 策略（本仓库 FEC 的唯一"策略入口"，其余位置都是执行/验证）
    //
    // 取值与效果（只影响"本端宣告的发送能力"，不保证对端一定接受）：
    //   none     → 不把任何 FEC codec 放进 codec 偏好，SDP 里只有 VP8/RTX，
    //              纯 NACK+RTX 重传兜底，用于对照组。
    //   ulpfec   → 宣告 RED + ULPFEC（默认值）。ULPFEC 的 FEC 包必须装在 RED
    //              里传输，所以 RED 与 ULPFEC 必须成对出现，缺 RED 时对端
    //              能收但还原不了，等于没开。
    //   flexfec  → 宣告 FlexFEC-03。FEC 走独立 SSRC，不依赖 RED；
    //              但发送能力依赖 p2p_media.cpp 里的 field trial。
    //   both     → 同时宣告 RED + ULPFEC + FlexFEC-03，由对端 answer 决定
    //              最终落在哪一种（本端偏好顺序 ULPFEC 在前）。
    //
    // 生效链路（缺一环都不成立）：
    //   1) 能力：p2p_media.cpp 里 FlexFEC 靠 "WebRTC-FlexFEC-03-Advertised"
    //      field trial 进入发送格式列表；RED/ULPFEC 由视频引擎默认提供。
    //   2) 选择：本字段 → P2pSession::ApplyCodecPreferences() 按策略把 codec
    //      塞进 SetCodecPreferences，写进本端 SDP 的 m=video 行。
    //   3) 协商：offer/answer 取交集，对端不支持的 FEC 会被 answer 丢掉，
    //      由 LogNegotiatedCodec() 打印结论并存入 negotiatedFec_。
    //   4) 运行：CollectStats() 每秒用 fec_packets_received / fec_ssrc 验证
    //      "协商了 FEC" 是否等于 "真的在收 FEC 包"。
    // ------------------------------------------------------------------
    std::string              fec = "ulpfec";
    // ------------------------------------------------------------------
    // 视频编码器策略（与 fec 同级的"策略入口"）
    //
    // 取值：auto / h265 / h264 / vp8，默认 auto。
    //   auto → 运行时探测硬件，有 H265 硬编硬解就用 H265，否则 H264，
    //          都没有才回落到 libvpx 的 VP8 软编软解；
    //   h265 → 只想要 H265 硬件，硬件缺失时按 auto 的顺序回落；
    //   h264 → 只想要 H264 硬件，硬件缺失时回落 VP8；
    //   vp8  → 强制软编软解，作为对照组（也是唯一跨平台一定有解的实现）。
    //
    // 生效位置有两处，必须一致，否则会出现"宣告了 H265 却造不出编码器"：
    //   1) 能力：P2pMedia::Init(policy) 注入的自定义工厂 GetSupportedFormats()
    //      决定本端能造哪些编码器，顺序即 SDP 优先级；
    //   2) 选择：ApplyCodecPreferences() 按同一份顺序把 codec 塞进偏好列表。
    // 工厂是进程级的，所以本字段只在进程内第一次 Start 时生效；同机双开时
    // 每个进程各自传参即可（例如一个 h264、一个 vp8 做对比测试）。
    // ------------------------------------------------------------------
    std::string              codec = "auto";
};

class P2pSession : public webrtc::PeerConnectionObserver {
public:
    using StatusFn = std::function<void(const std::string&)>;

    ~P2pSession() override;

    bool Start(const SessionOptions& opts, StatusFn onStatus);
    void Stop();

    webrtc::scoped_refptr<vm::media::LocalVideoSource> localSource() const {
        return videoSource_;
    }

    // UI 侧设置远端渲染 sink（可在 OnTrack 之后调用，内部会补挂）
    void SetRemoteVideoSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink);

    // ---------------- PeerConnectionObserver（必需） ----------------
    void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState) override {}
    void OnIceCandidate(const webrtc::IceCandidate* candidate) override;
    void OnDataChannel(
        webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) override;
    void OnIceGatheringChange(
        webrtc::PeerConnectionInterface::IceGatheringState state) override;

    // ---------------- PeerConnectionObserver（可选） ----------------
    void OnConnectionChange(
        webrtc::PeerConnectionInterface::PeerConnectionState state) override;
    void OnIceConnectionChange(
        webrtc::PeerConnectionInterface::IceConnectionState state) override;
    void OnTrack(
        webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) override;

private:
    bool StartMedia();
    void StopMedia();

    bool CreatePeerConnection(bool addLocalTracks);
    void ClosePeerConnection();
    void BindLocalTracks();
    void CreateOfferAndSend();
    void CreateAnswerAndSend();

    // 按 opts_.fec 设置视频 transceiver 的 codec 偏好（必须在 signaling 线程）
    void ApplyCodecPreferences();
    // 从本地 SDP 里解析出 video m-line 的 codec 列表并打印，得出 FEC 协商结论
    void LogNegotiatedCodec(const std::string& sdp, const char* who,
                            bool authoritative = false);

    // 每秒一次的 RTP 统计（丢包 / FEC 收包 / NACK），弱网测试就靠它出数据
    void StartStatsLoop();
    void StopStatsLoop();
    void CollectStats();

    void OnSignal(const vm::net::SignalMsg& msg);
    void HandleCandidate(const std::string& data);
    void FlushPendingCandidates();
    bool SendSignal(const std::string& to, const std::string& type,
                    const std::string& data);
    void SetStatus(const std::string& s);

    SessionOptions opts_;
    StatusFn       status_;

    std::unique_ptr<vm::net::SignalClient> signal_;

    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;
    webrtc::scoped_refptr<vm::media::LocalVideoSource>      videoSource_;
    webrtc::scoped_refptr<webrtc::VideoTrackInterface>      videoTrack_;
    webrtc::scoped_refptr<webrtc::AudioSourceInterface>     audioSource_;
    webrtc::scoped_refptr<webrtc::AudioTrackInterface>      audioTrack_;

    // 本地麦克风：micSource_ 是采集数据的入口（被 audioTrack_ 挂 sink），
    // mic_ 是采集线程（WASAPI 共享模式）。两者必须同生共死，且顺序固定：
    // 先 mic_->Stop() 再 micSource_ = nullptr（见 StopMedia）。
    webrtc::scoped_refptr<vm::media::PcmAudioSource>        micSource_;
    std::unique_ptr<vm::media::WasapiMicCapture>            mic_;

    std::unique_ptr<vm::media::CameraCapturer> camera_;
    std::unique_ptr<vm::media::PatternSource>  pattern_;

    std::mutex pcMutex_;
    std::mutex remoteMutex_;
    webrtc::VideoSinkInterface<webrtc::VideoFrame>* remoteSink_ = nullptr;
    webrtc::scoped_refptr<webrtc::VideoTrackInterface> remoteVideoTrack_;

    std::mutex               candMutex_;
    bool                     remoteDescSet_ = false;
    std::vector<std::string> pendingCandidates_;

    std::mutex  peerMutex_;
    std::string remotePeer_;

    std::mutex  fecMutex_;
    std::string negotiatedFec_ = "未知";

    std::atomic<bool> started_{false};
    std::atomic<bool> expectingAnswer_{false};

    // ------------------------------------------------------------------
    // 弱网 + FEC 诊断状态（只在统计回调里读写，由 fecDiag_ 的 mtx 保护）
    //
    // 为什么用 shared_ptr 而不是普通成员：
    //   GetStats 是异步的，回调可能在 Stop()/析构之后才回来。回调按值捕获
    //   这个 shared_ptr，就拿到一份独立的生命周期，不会访问已析构的 this。
    // ------------------------------------------------------------------
    struct FecDiagState {
        std::mutex mtx;
        // 弱网状态机：inWeak 表示"当前处于弱网"，weakRounds 是连续弱网秒数，
        // weakEpisodes 累计进入次数（用于日志里区分第几次弱网）。
        bool       inWeak       = false;
        int        weakRounds   = 0;
        int        weakEpisodes = 0;
        // 上一次采样的累计值。所有 FEC/NACK 指标都是累计量，必须做差才是
        // "这 1 秒"的增量，否则弱网期间根本看不出 FEC 救回了多少包。
        bool       hasPrev      = false;
        uint64_t   prevFecRecv  = 0;   // 本端收到的 FEC 包（inbound）
        uint64_t   prevFecDisc  = 0;   // 本端丢弃的 FEC 包（inbound）
        uint32_t   prevNack     = 0;   // 本端发出的 NACK（inbound 流）
        uint64_t   prevRtxRecv  = 0;   // 本端收到的重传包（inbound 流）
        uint32_t   prevOutNack  = 0;   // 对端发来的 NACK（outbound 流视角）
        uint64_t   prevRtxSent  = 0;   // 本端发出的重传包（outbound 流）
        uint32_t   prevDecoded  = 0;   // 本端解码帧数
        uint32_t   prevFreeze   = 0;   // 本端冻结计数（freeze_count）
        // —— 耗时类：webrtc 上报的是"累计秒"，同样要做差再除以帧数/包数，
        //    否则算出来是整场通话的历史平均，看不出当前这 1 秒的真实开销。
        double     prevEncTime   = 0;   // outbound total_encode_time（秒）
        uint32_t   prevEncFrames = 0;   // outbound frames_encoded
        double     prevDecTime   = 0;   // inbound  total_decode_time（秒）
        double     prevJbDelay   = 0;   // inbound  jitter_buffer_delay（秒）
        uint64_t   prevJbTarget  = 0;   // inbound  jitter_buffer_target_delay
        double     prevJbMin     = 0;   // inbound  jitter_buffer_minimum_delay
        uint64_t   prevJbEmit    = 0;   // inbound  jitter_buffer_emitted_count
        double     prevSendDelay = 0;   // outbound total_packet_send_delay（秒）
        uint64_t   prevSent      = 0;   // outbound packets_sent
        // —— 帧率 / 码率：bytes/帧计数也是累计值，同样做差得到这 1 秒的值
        uint64_t   prevBytesRecv  = 0;  // inbound  bytes_received
        uint64_t   prevBytesSent  = 0;  // outbound bytes_sent
        uint32_t   prevFramesSent = 0;  // outbound frames_sent
        uint32_t   prevPli        = 0;  // inbound  pli_count（对端请求关键帧次数）
        uint32_t   prevFramesRecv = 0;  // inbound  frames_received
        int64_t    prevSampleUs   = 0;  // 上次采样时刻（steady_clock 微秒），算 fps/码率用
        int32_t    prevLost       = 0;  // inbound  packets_lost
        uint32_t   prevRecv       = 0;  // inbound  packets_received
    };
    std::shared_ptr<FecDiagState> fecDiag_ = std::make_shared<FecDiagState>();

    std::atomic<bool> statsRunning_{false};
    std::thread       statsThread_;
};

}  // namespace vm::p2p
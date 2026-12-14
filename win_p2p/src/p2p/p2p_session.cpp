#include "p2p_session.h"

#include <api/jsep.h>
#include <api/media_types.h>
#include <api/rtp_parameters.h>
#include <api/stats/rtc_stats_collector_callback.h>
#include <api/stats/rtcstats_objects.h>
#include <rtc_base/ref_counted_object.h>

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <map>
#include <sstream>

#include "../media/audio_capture.h"
#include "../media/camera_capturer.h"
#include "../media/p2p_media.h"
#include "../media/pattern_source.h"
#include "../net/signal_client.h"
#include "../util/latency_stats.h"
#include "../util/log.h"

namespace vm::p2p {

namespace {

class SdpCreateObserver
    : public webrtc::RefCountedObject<webrtc::CreateSessionDescriptionObserver> {
public:
    using Ok = std::function<void(webrtc::SessionDescriptionInterface*)>;
    using Err = std::function<void(const std::string&)>;

    SdpCreateObserver(Ok ok, Err err) : ok_(std::move(ok)), err_(std::move(err)) {}

    void OnSuccess(webrtc::SessionDescriptionInterface* desc) override { ok_(desc); }
    void OnFailure(webrtc::RTCError error) override { err_(error.message()); }

private:
    Ok ok_;
    Err err_;
};

class SdpSetObserver
    : public webrtc::RefCountedObject<webrtc::SetSessionDescriptionObserver> {
public:
    explicit SdpSetObserver(std::function<void(const std::string&)> err)
        : err_(std::move(err)) {}

    void OnSuccess() override {}
    void OnFailure(webrtc::RTCError error) override { err_(error.message()); }

private:
    std::function<void(const std::string&)> err_;
};

class RemoteSetObserver
    : public webrtc::RefCountedObject<webrtc::SetRemoteDescriptionObserverInterface> {
public:
    explicit RemoteSetObserver(std::function<void(webrtc::RTCError)> done)
        : done_(std::move(done)) {}

    void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override {
        done_(std::move(error));
    }

private:
    std::function<void(webrtc::RTCError)> done_;
};

class StatsObserver
    : public webrtc::RefCountedObject<webrtc::RTCStatsCollectorCallback> {
public:
    using Fn = std::function<void(
        const webrtc::scoped_refptr<const webrtc::RTCStatsReport>&)>;

    explicit StatsObserver(Fn fn) : fn_(std::move(fn)) {}

    void OnStatsDelivered(
        const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report) override {
        if (fn_) fn_(report);
    }

private:
    Fn fn_;
};

std::string Lower(std::string s) {
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// ---------------------------------------------------------------------------
// 弱网判定阈值（只在 CollectStats() 的每秒采样里使用）
//
// 任一条件满足即判为"本端弱网"：
//   1) 本端接收丢包率 ≥ 5%     —— 最直观的弱网信号；
//   2) 本端接收抖动 ≥ 30ms    —— 丢包率不高但网络拥塞/排队严重时也能命中；
//   3) 本端每秒发出 NACK ≥ 20 —— 丢包导致连续补包请求，说明链路已不稳。
// 另有两条"对端弱网"信号（用于区分是"我收不好"还是"对端收不好"）：
//   4) 远端 RTCP RR 上报丢包率 ≥ 5%；
//   5) 对端每秒发来的 NACK ≥ 20（即本端每秒需重传 ≥ 20 包）。
//
// 阈值取"1 秒窗口"，与 StartStatsLoop() 的采样周期一致；弱网测试时若误判
// 频繁（例如抖动常态偏高），直接调这里的数值即可，不必改判定逻辑。
// ---------------------------------------------------------------------------
constexpr double   kWeakLossPct       = 5.0;
constexpr double   kWeakJitterMs      = 30.0;
constexpr uint32_t kWeakNackPerSec    = 20;
constexpr double   kWeakRemoteLossPct = 5.0;

// 从 SDP 的 m=video 行与 a=rtpmap 抽出编码清单，
// 打印成 "96=VP8 97=rtx 98=red 99=ulpfec" 这种形式。
// 这就是"靠 SDP 交换确认用哪种 FEC"的直接证据。
std::string DescribeVideoCodecs(const std::string& sdp) {
    std::vector<int>           videoPts;
    std::map<int, std::string> rtpmap;

    std::size_t pos = 0;
    while (pos <= sdp.size()) {
        std::size_t nl = sdp.find('\n', pos);
        std::string line =
            sdp.substr(pos, (nl == std::string::npos ? sdp.size() : nl) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (line.compare(0, 7, "m=video") == 0) {
            std::istringstream iss(line);
            std::string tok;
            int idx = 0;
            while (iss >> tok) {
                if (idx >= 3) videoPts.push_back(std::atoi(tok.c_str()));
                ++idx;
            }
        } else if (line.compare(0, 9, "a=rtpmap:") == 0) {
            std::string rest = line.substr(9);
            std::size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                int pt = std::atoi(rest.substr(0, sp).c_str());
                std::string v = rest.substr(sp + 1);
                std::size_t slash = v.find('/');
                rtpmap[pt] = (slash == std::string::npos) ? v : v.substr(0, slash);
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    std::string out;
    for (int pt : videoPts) {
        auto it = rtpmap.find(pt);
        if (it == rtpmap.end()) continue;
        if (!out.empty()) out += " ";
        out += std::to_string(pt) + "=" + it->second;
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------
P2pSession::~P2pSession() {
    Stop();
}

bool P2pSession::Start(const SessionOptions& opts, StatusFn onStatus) {
    if (started_.exchange(true)) return true;

    opts_ = opts;
    status_ = std::move(onStatus);

    if (!vm::media::P2pMedia::Instance().Init(
            vm::media::ParseCodecPolicy(opts.codec))) {
        SetStatus("媒体引擎初始化失败");
        started_ = false;
        return false;
    }
    if (!StartMedia()) {
        SetStatus("本地媒体启动失败");
        started_ = false;
        return false;
    }

    signal_ = std::make_unique<vm::net::SignalClient>();
    std::vector<std::string> peers;
    if (!signal_->Start(opts_.server, opts_.room, opts_.peer, &peers,
                        [this](const vm::net::SignalMsg& m) { OnSignal(m); })) {
        SetStatus("连接信令服务器失败: " + opts_.server);
        signal_.reset();
        StopMedia();
        started_ = false;
        return false;
    }

    if (!peers.empty()) {
        SetStatus("房间内已有对端 " + peers.front() + "，开始呼叫");
        if (!CreatePeerConnection(true)) return false;
        CreateOfferAndSend();
    } else {
        SetStatus("已进入房间 " + opts_.room + "，等待对方加入...");
    }
    return true;
}

void P2pSession::Stop() {
    if (!started_.exchange(false)) return;

    StopStatsLoop();

    if (signal_) {
        SendSignal("*", "bye", "bye");
        signal_->Stop();
        signal_.reset();
    }
    ClosePeerConnection();
    StopMedia();
}

void P2pSession::SetStatus(const std::string& text) {
    LOGT("session", "%s", text.c_str());
    if (status_) status_(text);
}

// ---------------------------------------------------------------------------
// 本地媒体
// ---------------------------------------------------------------------------
bool P2pSession::StartMedia() {
    auto& media = vm::media::P2pMedia::Instance();

    if (opts_.enableVideo) {
        videoSource_ = new webrtc::RefCountedObject<vm::media::LocalVideoSource>(false);

        if (!opts_.forcePattern) {
            camera_ = std::make_unique<vm::media::CameraCapturer>();
            camera_->SetRequestSize(opts_.width, opts_.height);
            camera_->SetEconomy(opts_.economy);
            if (!camera_->Start(opts_.cameraIndex, videoSource_)) {
                camera_.reset();
                // 回落原因已在 CameraCapturer 里打印（设备数量/序号/打开失败）。
                // 同机双开时第二个进程抢不到摄像头，属于预期行为。
                LOGT("media",
                     "摄像头不可用 → 回落合成图案源（彩条+毫秒时钟）。"
                     "同机双开时只有第一个进程能拿到摄像头，第二个请显式 --pattern");
                opts_.forcePattern = true;
            }
        }
        if (opts_.forcePattern) {
            pattern_ = std::make_unique<vm::media::PatternSource>();
            pattern_->SetNoise(opts_.patternNoise);
            pattern_->SetSize(opts_.width, opts_.height);
            pattern_->SetEconomy(opts_.economy);
            if (!pattern_->Start(videoSource_)) {
                SetStatus("视频源启动失败");
                return false;
            }
        }
        videoTrack_ = media.CreateVideoTrack(videoSource_, "video0");
    }

    if (opts_.enableAudio) {
        // 本地麦克风走自实现的 PcmAudioSource + WASAPI 共享模式采集，
        // 不用 PCF 内建 ADM 的录音通道（完整链路见 audio_capture.h 顶部）。
        // PcmAudioSource 只实现接口、不带引用计数，必须用 RefCountedObject 包一层。
        micSource_   = new webrtc::RefCountedObject<vm::media::PcmAudioSource>();
        audioSource_ = micSource_;  // 轨道与采集共用同一份源（向上转型到接口）
        audioTrack_  = media.CreateAudioTrack(audioSource_, "audio0");

        // 采集线程只持有 PcmAudioSource 裸指针，因此本会话必须全程持有
        // micSource_ 的引用（StopMedia 里先停线程、再放引用）。
        mic_ = std::make_unique<vm::media::WasapiMicCapture>();
        if (!mic_->Start(micSource_.get())) {
            LOGT("audio", "麦克风采集启动失败，本端将没有音频输入");
            mic_.reset();
        }
    }
    return true;
}

void P2pSession::StopMedia() {
    // 先停麦克风采集线程、再放 PcmAudioSource 引用：
    // 采集线程里保存的是源的裸指针，顺序反了就是 use-after-free。
    if (mic_) {
        mic_->Stop();
        mic_.reset();
    }
    if (camera_) {
        camera_->Stop();
        camera_.reset();
    }
    if (pattern_) {
        pattern_->Stop();
        pattern_.reset();
    }
    videoTrack_ = nullptr;
    audioTrack_ = nullptr;
    audioSource_ = nullptr;
    micSource_ = nullptr;
    videoSource_ = nullptr;
}

// ---------------------------------------------------------------------------
// PeerConnection
// ---------------------------------------------------------------------------
bool P2pSession::CreatePeerConnection(bool addLocalTracks) {
    webrtc::PeerConnectionInterface::RTCConfiguration config;
    config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
    for (const auto& url : opts_.iceServers) {
        webrtc::PeerConnectionInterface::IceServer server;
        server.urls.push_back(url);
        config.servers.push_back(server);
    }
    // 局域网直连为主：不配 STUN 也能靠 host candidate 打通。
    // 弱网测试（Android 远离路由器）时 NACK/RTX/FEC 都是默认开启的，
    // 无需在这里额外配置，统计见 CollectStats()。

    webrtc::PeerConnectionDependencies deps(this);
    auto pcf = vm::media::P2pMedia::Instance().factory();
    auto result = pcf->CreatePeerConnectionOrError(config, std::move(deps));
    if (!result.ok()) {
        SetStatus(std::string("创建 PeerConnection 失败: ") + result.error().message());
        return false;
    }
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc_ = result.MoveValue();
        pc  = pc_;
    }

    // 关掉 ADM 的录音通道，只保留播放：
    //   本地麦克风已由 WasapiMicCapture 采集并 PushPcm 进发送流；若 ADM 同时
    //   录音，AudioTransportImpl 会把 ADM 采到的同一路麦克风数据也投给这条
    //   AudioSendStream，两路叠加 → 对端听到双份/变速音频。
    //   SetAudioRecording(false) 只停录音，不影响远端播放（playout）。
    //   时机：放在 AddTrack/SDP 之前，避免 AudioState::AddSendingStream 抢先
    //   StartRecording（之后关也能停，但会白开一次采集设备）。
    //   --no-audio 时不碰音频引擎（没有发送流，ADM 本来也不会录音）。
    if (pc && opts_.enableAudio) pc->SetAudioRecording(false);

    if (addLocalTracks) BindLocalTracks();
    return true;
}

void P2pSession::ClosePeerConnection() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc.swap(pc_);
    }
    if (pc) pc->Close();
    {
        std::lock_guard<std::mutex> lock(remoteMutex_);
        remoteVideoTrack_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(candMutex_);
        remoteDescSet_ = false;
        pendingCandidates_.clear();
    }
}

void P2pSession::BindLocalTracks() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    std::vector<std::string> videoStreamIds = {"stream0"};
    std::vector<std::string> audioStreamIds = {"audio0"};
    if (videoTrack_) {
        auto r = pc->AddTrack(videoTrack_, videoStreamIds);
        if (!r.ok()) LOGT("pc", "AddTrack(video) 失败: %s", r.error().message());
    }
    if (audioTrack_) {
        auto r = pc->AddTrack(audioTrack_, audioStreamIds);
        if (!r.ok()) LOGT("pc", "AddTrack(audio) 失败: %s", r.error().message());
    }

    // 轨道挂上之后才有 video transceiver，此时再设 codec 偏好
    ApplyCodecPreferences();
}

// ---------------------------------------------------------------------------
// FEC 协商第 1 步：SetCodecPreferences 决定 SDP 里宣告哪些 FEC
//
// 为什么放在这里：轨道挂到 transceiver 之后才会生成 video m-line 的 codec
// 列表，此时调用 SetCodecPreferences 才能改到"下一次 offer/answer"里的顺序
// 和集合。必须在 signaling 线程调用（WebRTC 的 transceiver API 线程约束）。
//
// 注意：这里只做"本端宣告"，不决定最终结果。对端 answer 不支持某 FEC 时，
// 该 FEC 会被协商剔除，属于正常回落，不算失败。
// ---------------------------------------------------------------------------
void P2pSession::ApplyCodecPreferences() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    // 快照策略字符串：body 可能被投递到 signaling 线程稍后执行，
    // 用值捕获避免期间 opts_ 变化或对象已析构。
    const std::string fec = opts_.fec;
    // 编码器偏好顺序同样快照：body 在 signaling 线程执行，
    // 而 VideoCodecPreferenceNames 会做一次硬件探测（有静态缓存），
    // 放在调用线程算完再捕获，避免占用 signaling 线程。
    const std::vector<std::string> codecNames =
        vm::media::VideoCodecPreferenceNames(
            vm::media::ParseCodecPolicy(opts_.codec));

    // 能力查询挂在工厂上而不是 PeerConnection 上（m140 API 位置变化）：
    // GetRtpSenderCapabilities 是 PeerConnectionFactoryInterface 的方法，
    // 返回的正是工厂初始化时按 field trial 生成的那张能力表。
    auto pcf = vm::media::P2pMedia::Instance().factory();

    auto body = [pc, pcf, fec, codecNames]() {
        // 本端"发送能力"清单：包含视频引擎支持的全部 codec（含 RED/ULPFEC/
        // FlexFEC-03/RTX）。这份清单决定 addByName 能不能匹配到目标 FEC，
        // 匹配不到说明该能力没被编进 webrtc.lib 或没被 field trial 打开。
        if (!pcf) {
            LOGT("fec", "工厂为空，跳过 SetCodecPreferences");
            return;
        }
        auto caps = pcf->GetRtpSenderCapabilities(webrtc::MediaType::VIDEO);

        std::string avail;
        for (const auto& c : caps.codecs) {
            avail += c.name;
            avail += " ";
        }
        LOGT("fec", "本端视频发送能力: %s", avail.c_str());

        // 组装偏好列表：顺序即优先级，本端靠前声明的 codec 更可能被选中。
        // prefix=true 用于 FlexFEC——实际 codec 名是 flexfec-03，
        // 而 SDP 里还会出现 flexfec-03/90000 之类的写法，需前缀匹配。
        std::vector<webrtc::RtpCodecCapability> prefs;
        auto addByName = [&](const char* name, bool prefix) {
            std::string want = Lower(name);
            for (const auto& c : caps.codecs) {
                std::string cn = Lower(c.name);
                bool hit = prefix ? (cn.compare(0, want.size(), want) == 0)
                                  : (cn == want);
                if (hit) prefs.push_back(c);
            }
        };

        // 编码器顺序由策略决定（H265 硬编 > H264 硬编 > VP8 软编），
        // 与 p2p_media.cpp 注入的工厂 GetSupportedFormats() 顺序保持一致；
        // 顺序即优先级，本端靠前声明的 codec 更可能被选中。
        for (const auto& name : codecNames) {
            addByName(name.c_str(), false);
        }
        // ULPFEC 策略：RED 是 ULPFEC 的承载容器（FEC 包封装在 RED 块里），
        // 因此必须先加 RED 再加 ULPFEC，缺 RED 时对端收得到 FEC 包却无法还原。
        if (fec == "ulpfec" || fec == "both") {
            addByName("red", false);
            addByName("ulpfec", false);
        }
        // FlexFEC 策略：独立 SSRC 传 FEC，不依赖 RED；
        // 前提是 p2p_media.cpp 已用 trial 打开发送能力，否则这里匹配为空。
        if (fec == "flexfec" || fec == "both") {
            addByName("flexfec", true);  // 实际名字是 flexfec-03
        }

        // 一个都没匹配到（例如策略 flexfec 但 trial 没生效）：
        // 不改偏好，退回 WebRTC 默认协商，避免把 m-line 搞成只有 VP8。
        if (prefs.empty()) {
            LOGT("fec", "策略=%s 未匹配到可用 codec，保持默认协商", fec.c_str());
            return;
        }

        // 逐个视频 transceiver 设置偏好：SetCodecPreferences 只作用于
        // 该 transceiver 后续生成的 SDP，失败通常说明该 transceiver 已被
        // 停止/回收，或传入了不支持的 codec。
        for (const auto& t : pc->GetTransceivers()) {
            if (!t || t->media_type() != webrtc::MediaType::VIDEO) continue;
            webrtc::RTCError err = t->SetCodecPreferences(prefs);
            if (!err.ok()) {
                LOGT("fec", "SetCodecPreferences 失败: %s", err.message());
            }
        }

        std::string names;
        for (const auto& c : prefs) {
            names += c.name;
            names += " ";
        }
        LOGT("fec", "FEC 策略=%s → 视频偏好列表: %s", fec.c_str(), names.c_str());
    };

    // WebRTC 的 transceiver/codec API 只能在 signaling 线程调用；
    // 其他线程用 BlockingCall 同步过去，已在 signaling 线程则直接执行
    // （避免自身 BlockingCall 造成死锁）。
    webrtc::Thread* st = vm::media::P2pMedia::Instance().signalingThread();
    if (st && !st->IsCurrent()) {
        st->BlockingCall(std::move(body));
    } else {
        body();
    }
}

// ---------------------------------------------------------------------------
// FEC 协商第 2 步：从 SDP 解析出 video 编码清单，判定最终生效的 FEC
//
// 参数：
//   sdp            —— 要分析的 SDP 文本（本端 offer 或对端 answer）
//   who            —— 日志前缀，用于区分"本端 offer / 对端 answer"
//   authoritative  —— true 表示这是"最终生效"的描述（对端 answer），
//                     此时把结论写入 negotiatedFec_，供每秒统计日志引用；
//                     false 表示只是本端宣告的能力，不能当结论。
//
// 判定优先级：FlexFEC > ULPFEC(+RED) > ULPFEC(缺 RED) > 无 FEC。
// 之所以 ULPFEC 要求 RED 同时存在：FEC 包装在 RED 里传，缺 RED 时
// 对端能协商到 ulpfec 却还原不出丢失的媒体包，实际等于没开。
// ---------------------------------------------------------------------------
void P2pSession::LogNegotiatedCodec(const std::string& sdp, const char* who,
                            bool authoritative) {
    std::string list = DescribeVideoCodecs(sdp);
    LOGT("fec", "%s SDP 视频编码: %s", who, list.c_str());

    // 在 "96=VP8 97=rtx 98=red 99=ulpfec" 这样的清单里按 "=名字" 查，
    // 避免 "ulpfec" 被 "flexfec" 之类的子串误判。
    std::string low = Lower(list);
    auto has = [&low](const char* name) {
        return low.find(std::string("=") + name) != std::string::npos;
    };
    bool hasRed = has("red");
    bool hasUlp = has("ulpfec");
    bool hasFlex = has("flexfec");

    std::string concl;
    if (hasFlex) {
        concl = "FlexFEC-03";
    } else if (hasUlp && hasRed) {
        concl = "ULPFEC(+RED)";
    } else if (hasUlp) {
        concl = "ULPFEC(缺 RED，FEC 包无法还原)";
    } else {
        concl = "无 FEC";
    }

    // 只有对端 answer 才代表最终协商结果，写入 negotiatedFec_；
    // 本端 offer 里的 FEC 只是"我想用"，对端可能不接受。
    if (authoritative) {
        std::lock_guard<std::mutex> lock(fecMutex_);
        negotiatedFec_ = concl;
    }
    LOGT("fec", "%s 侧 FEC 结论: %s (red=%d ulpfec=%d flexfec=%d) [%s]", who,
         concl.c_str(), (int)hasRed, (int)hasUlp, (int)hasFlex,
         authoritative ? "最终生效" : "仅本端宣告");
}

// ---------------------------------------------------------------------------
// 发起 / 应答
// ---------------------------------------------------------------------------
void P2pSession::CreateOfferAndSend() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    auto obs = webrtc::scoped_refptr<webrtc::CreateSessionDescriptionObserver>(
        new SdpCreateObserver(
            [this, pc](webrtc::SessionDescriptionInterface* desc) {
                if (!desc) return;
                std::unique_ptr<webrtc::SessionDescriptionInterface> holder(desc);
                std::string sdp;
                holder->ToString(&sdp);

                // 这里只代表"本端宣告的发送能力"，最终用哪个 FEC 看对端 answer
                LogNegotiatedCodec(sdp, "本端 offer", false);

                // m140 的两参重载只接受裸指针：内部用 scoped_refptr 接管 observer、
                // 用 unique_ptr 接管 desc，这里用局部 scoped_refptr 保活到调用结束即可。
                webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> setObs(
                    new SdpSetObserver([](const std::string& e) {
                        LOGT("pc", "SetLocalDescription(offer) 失败: %s", e.c_str());
                    }));
                pc->SetLocalDescription(setObs.get(), holder.release());

                expectingAnswer_ = true;
                SendSignal("*", "offer", sdp);
            },
            [this](const std::string& e) { SetStatus("CreateOffer 失败: " + e); }));

    pc->CreateOffer(obs.get(),
                    webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
}

void P2pSession::CreateAnswerAndSend() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    auto obs = webrtc::scoped_refptr<webrtc::CreateSessionDescriptionObserver>(
        new SdpCreateObserver(
            [this, pc](webrtc::SessionDescriptionInterface* desc) {
                if (!desc) return;
                std::unique_ptr<webrtc::SessionDescriptionInterface> holder(desc);
                std::string sdp;
                holder->ToString(&sdp);

                // answer 是最终协商结果，authoritative = true
                LogNegotiatedCodec(sdp, "本端 answer", true);

                // 同上：两参重载需要裸指针，局部 scoped_refptr 保活到调用结束。
                webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> setObs(
                    new SdpSetObserver([](const std::string& e) {
                        LOGT("pc", "SetLocalDescription(answer) 失败: %s", e.c_str());
                    }));
                pc->SetLocalDescription(setObs.get(), holder.release());

                std::string to;
                {
                    std::lock_guard<std::mutex> lock(peerMutex_);
                    to = remotePeer_;
                }
                SendSignal(to.empty() ? "*" : to, "answer", sdp);
            },
            [this](const std::string& e) { SetStatus("CreateAnswer 失败: " + e); }));

    pc->CreateAnswer(obs.get(),
                     webrtc::PeerConnectionInterface::RTCOfferAnswerOptions());
}

// ---------------------------------------------------------------------------
// 信令分发
// ---------------------------------------------------------------------------
void P2pSession::OnSignal(const vm::net::SignalMsg& msg) {
    LOGT("signal", "收到 from=%s type=%s bytes=%d", msg.from.c_str(),
         msg.type.c_str(), (int)msg.data.size());

    if (msg.type == "offer") {
        {
            std::lock_guard<std::mutex> lock(peerMutex_);
            remotePeer_ = msg.from;
        }
        bool needPc = false;
        {
            std::lock_guard<std::mutex> lock(pcMutex_);
            needPc = (pc_ == nullptr);
        }
        if (needPc && !CreatePeerConnection(true)) return;

        webrtc::SdpParseError err;
        auto desc = webrtc::CreateSessionDescription(
            webrtc::SdpType::kOffer, msg.data, &err);
        if (!desc) {
            SetStatus("解析远端 offer 失败: " + err.description);
            return;
        }
        LogNegotiatedCodec(msg.data, "远端 offer", false);

        webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
        {
            std::lock_guard<std::mutex> lock(pcMutex_);
            pc = pc_;
        }
        if (!pc) return;

        pc->SetRemoteDescription(
            std::move(desc),
            webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface>(
                new RemoteSetObserver([this](webrtc::RTCError e) {
                    if (!e.ok()) {
                        SetStatus(std::string("SetRemoteDescription(offer) 失败: ") +
                                  e.message());
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(candMutex_);
                        remoteDescSet_ = true;
                    }
                    FlushPendingCandidates();
                    CreateAnswerAndSend();
                })));
        return;
    }

    if (msg.type == "answer") {
        webrtc::SdpParseError err;
        auto desc = webrtc::CreateSessionDescription(
            webrtc::SdpType::kAnswer, msg.data, &err);
        if (!desc) {
            SetStatus("解析远端 answer 失败: " + err.description);
            return;
        }
        LogNegotiatedCodec(msg.data, "远端 answer", true);

        webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
        {
            std::lock_guard<std::mutex> lock(pcMutex_);
            pc = pc_;
        }
        if (!pc) return;

        pc->SetRemoteDescription(
            std::move(desc),
            webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface>(
                new RemoteSetObserver([this](webrtc::RTCError e) {
                    if (!e.ok()) {
                        SetStatus(std::string("SetRemoteDescription(answer) 失败: ") +
                                  e.message());
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(candMutex_);
                        remoteDescSet_ = true;
                    }
                    FlushPendingCandidates();
                })));
        expectingAnswer_ = false;
        return;
    }

    if (msg.type == "candidate") {
        HandleCandidate(msg.data);
        return;
    }

    if (msg.type == "bye") {
        SetStatus("对端 " + msg.from + " 已离开，连接关闭");
        ClosePeerConnection();
        return;
    }

    if (msg.type == "info") {
        LOGT("signal", "info: %s", msg.data.c_str());
        return;
    }
}

// candidate 线上格式：mid\nmlineIndex\ncandidate 行
void P2pSession::HandleCandidate(const std::string& data) {
    std::size_t p1 = data.find('\n');
    std::size_t p2 = (p1 == std::string::npos) ? std::string::npos
                                               : data.find('\n', p1 + 1);
    std::string mid   = (p1 == std::string::npos) ? "" : data.substr(0, p1);
    std::string mline = (p1 == std::string::npos || p2 == std::string::npos)
                            ? "0"
                            : data.substr(p1 + 1, p2 - p1 - 1);
    std::string sdp   = (p2 == std::string::npos) ? data : data.substr(p2 + 1);

    webrtc::SdpParseError err;
    std::unique_ptr<webrtc::IceCandidateInterface> cand(
        webrtc::CreateIceCandidate(mid, std::atoi(mline.c_str()), sdp, &err));
    if (!cand) {
        LOGT("signal", "解析 candidate 失败: %s", err.description.c_str());
        return;
    }

    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(candMutex_);
        ready = remoteDescSet_;
        if (!ready) pendingCandidates_.push_back(data);
    }
    if (!ready) return;

    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    // m140 签名：AddIceCandidate 返回 bool（不是 RTCError）
    if (!pc->AddIceCandidate(cand.get())) {
        LOGT("signal", "AddIceCandidate 失败: mid=%s mline=%s", mid.c_str(),
             mline.c_str());
    }
}

void P2pSession::FlushPendingCandidates() {
    std::vector<std::string> pending;
    {
        std::lock_guard<std::mutex> lock(candMutex_);
        pending.swap(pendingCandidates_);
    }
    if (!pending.empty()) {
        LOGT("signal", "补发缓存的 %d 条 candidate", (int)pending.size());
    }
    for (const auto& d : pending) HandleCandidate(d);
}

bool P2pSession::SendSignal(const std::string& to, const std::string& type,
                            const std::string& data) {
    if (!signal_) return false;
    return signal_->Send(to, type, data);
}

// ---------------------------------------------------------------------------
// PeerConnectionObserver 回调
// ---------------------------------------------------------------------------
void P2pSession::OnIceCandidate(const webrtc::IceCandidate* candidate) {
    if (!candidate) return;

    std::string sdp;
    if (!candidate->ToString(&sdp)) return;

    std::string data = candidate->sdp_mid() + "\n" +
                       std::to_string(candidate->sdp_mline_index()) + "\n" + sdp;

    std::string to;
    {
        std::lock_guard<std::mutex> lock(peerMutex_);
        to = remotePeer_;
    }
    SendSignal(to.empty() ? "*" : to, "candidate", data);
}

void P2pSession::OnDataChannel(
    webrtc::scoped_refptr<webrtc::DataChannelInterface> data_channel) {
    if (data_channel) {
        LOGT("pc", "收到数据通道: %s", data_channel->label().c_str());
    }
}

void P2pSession::OnIceGatheringChange(
    webrtc::PeerConnectionInterface::IceGatheringState state) {
    switch (state) {
        case webrtc::PeerConnectionInterface::kIceGatheringNew:
            LOGT("ice", "ICE 收集: 新建");
            break;
        case webrtc::PeerConnectionInterface::kIceGatheringGathering:
            LOGT("ice", "ICE 收集: 进行中");
            break;
        case webrtc::PeerConnectionInterface::kIceGatheringComplete:
            LOGT("ice", "ICE 收集: 完成");
            break;
    }
}

void P2pSession::OnIceConnectionChange(
    webrtc::PeerConnectionInterface::IceConnectionState state) {
    switch (state) {
        case webrtc::PeerConnectionInterface::kIceConnectionNew:
            LOGT("ice", "ICE 连接: new");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionChecking:
            LOGT("ice", "ICE 连接: checking");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionConnected:
            LOGT("ice", "ICE 连接: connected");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionCompleted:
            LOGT("ice", "ICE 连接: completed");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionDisconnected:
            LOGT("ice", "ICE 连接: disconnected（弱网/丢包严重）");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionFailed:
            LOGT("ice", "ICE 连接: failed");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionClosed:
            LOGT("ice", "ICE 连接: closed");
            break;
        case webrtc::PeerConnectionInterface::kIceConnectionMax:
            // 枚举边界值（不是真实状态），补上只为消除 -Wswitch 警告。
            break;
    }
}

void P2pSession::OnConnectionChange(
    webrtc::PeerConnectionInterface::PeerConnectionState state) {
    switch (state) {
        case webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
            SetStatus("连接状态: 新建");
            break;
        case webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
            SetStatus("连接状态: 正在建立...");
            break;
        case webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
            SetStatus("连接状态: 已连通，开始通话");
            // FEC 诊断的启动点：只有连通后才有 RTP 流，CollectStats 才能读到
            // fec_packets_received / fec_ssrc 等字段，验证协商结果是否真的生效。
            StartStatsLoop();
            break;
        case webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
            SetStatus("连接状态: 已断开（网络抖动，等待恢复）");
            break;
        case webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
            SetStatus("连接状态: 失败");
            // 连接失败后 RTP 流会被销毁，统计采样已无意义，同时结束弱网诊断。
            StopStatsLoop();
            break;
        case webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
            SetStatus("连接状态: 已关闭");
            StopStatsLoop();
            break;
    }
}

void P2pSession::OnTrack(
    webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> transceiver) {
    if (!transceiver) return;
    auto receiver = transceiver->receiver();
    if (!receiver) return;
    auto track = receiver->track();
    if (!track || track->kind() != webrtc::MediaStreamTrackInterface::kVideoKind) {
        if (track) LOGT("pc", "收到远端 %s 轨道", track->kind().c_str());
        return;
    }

    webrtc::scoped_refptr<webrtc::VideoTrackInterface> videoTrack(
        static_cast<webrtc::VideoTrackInterface*>(track.get()));
    LOGT("pc", "收到远端视频轨道，挂载渲染 sink");

    std::lock_guard<std::mutex> lock(remoteMutex_);
    remoteVideoTrack_ = videoTrack;
    if (remoteSink_) {
        remoteVideoTrack_->AddOrUpdateSink(remoteSink_, webrtc::VideoSinkWants());
    }
}

void P2pSession::SetRemoteVideoSink(
    webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) {
    std::lock_guard<std::mutex> lock(remoteMutex_);
    if (remoteVideoTrack_ && remoteSink_ && remoteSink_ != sink) {
        remoteVideoTrack_->RemoveSink(remoteSink_);
    }
    remoteSink_ = sink;
    if (remoteVideoTrack_ && sink) {
        remoteVideoTrack_->AddOrUpdateSink(sink, webrtc::VideoSinkWants());
    }
}

// ---------------------------------------------------------------------------
// RTP 统计 / FEC 诊断的启动点（由 OnConnectionChange(kConnected) 调用）
//   [收] 包 / 丢包率 / FEC 收包 / FEC 丢弃 / NACK / 重传收 / 抖动 / 分辨率 / 解码帧
//   [发] 包 / NACK / 重传发 / 分辨率 / 编码帧
//   对比 ulpfec 与 flexfec 两轮，看"丢包率相同的情况下画面卡顿与解码帧增长"
//
// 只在连接成功后启动：未连通时 GetStats 里没有 RTP 流，采样无意义；
// 连接失败/关闭时由 OnConnectionChange 调用 StopStatsLoop() 停止。
// 采样周期 1 秒（5×200ms 分片睡眠，便于 Stop 时快速退出）。
// ---------------------------------------------------------------------------
void P2pSession::StartStatsLoop() {
    if (statsRunning_.exchange(true)) return;
    // 新一轮会话：清掉上一轮残留的耗时样本，避免跨会话混统计
    LatencyStats::Instance().Reset();
    // 同机双开时两个进程写同一个日志文件，标签带上 peer 才能分清是哪一路
    const std::string latTag = "lat-" + opts_.peer;
    statsThread_ = std::thread([this, latTag]() {
        while (statsRunning_.load()) {
            for (int i = 0; i < 5 && statsRunning_.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (!statsRunning_.load()) break;
            CollectStats();
            // 各阶段耗时汇总：与 RTP 统计同周期输出，方便对照——
            // 例如"丢包=0 但编码 20ms"，说明卡在 CPU 而不是网络。
            LatencyStats::Instance().Dump(latTag.c_str());
        }
    });
    LOGT("stats", "统计线程已启动（每 1 秒输出一行）");
}

void P2pSession::StopStatsLoop() {
    if (!statsRunning_.exchange(false)) return;
    if (statsThread_.joinable()) statsThread_.join();
    // 只停采样线程，不重置 FecDiagState：
    // 重新连接后 RTP 统计流会重建、累计计数归零，CollectStats 里对
    // 累计值做差时用 >= 判断并兜底 0，因此不会出现巨大的异常增量。
    LOGT("stats", "统计线程已停止");
}

// ---------------------------------------------------------------------------
// 每秒采集一次 RTP 统计并做 FEC 诊断（弱网测试的数据来源）
//
// 三类数据来源（都来自同一次 GetStats 快照）：
//   A. 本端接收 RTCInboundRtpStreamStats：
//      packets_received/packets_lost → 本端丢包率；
//      jitter                        → 本端抖动；
//      fec_packets_received/discarded→ FEC 是否真的在工作（累计值）；
//      fec_ssrc                      → 是否协商出了 FEC 流（FlexFEC 才会出现）；
//      nack_count/retransmitted_packets_received → 本端补包量；
//      frames_decoded/freeze_count   → FEC 效果最终体现在画面是否卡顿。
//   B. 本端发送 RTCOutboundRtpStreamStats：
//      nack_count/retransmitted_packets_sent → 对端在向我补包，说明对端弱网。
//   C. 远端 RTCRemoteInboundRtpStreamStats（对端 RTCP RR 上报）：
//      fraction_lost/round_trip_time → 从对端视角看我发出去的质量。
//
// FEC/NACK 指标全是累计值，所以必须与上一次采样做差（FecDiagState 里的
// prev* 字段）才能得到"这 1 秒"的增量；否则弱网期间看不出 FEC 救回多少包。
// ---------------------------------------------------------------------------
void P2pSession::CollectStats() {
    webrtc::scoped_refptr<webrtc::PeerConnectionInterface> pc;
    {
        std::lock_guard<std::mutex> lock(pcMutex_);
        pc = pc_;
    }
    if (!pc) return;

    // 取当前协商结论（由 LogNegotiatedCodec 在对端 answer 时写入），
    // 用于日志标注"这轮统计对应的 FEC 是 ULPFEC 还是 FlexFEC 还是无"。
    std::string fec;
    {
        std::lock_guard<std::mutex> lock(fecMutex_);
        fec = negotiatedFec_;
    }

    // 按值捕获 diag（shared_ptr）：GetStats 是异步的，回调可能晚于会话
    // 析构，捕获副本可避免访问悬垂 this。
    auto diag = fecDiag_;

    auto cb = webrtc::scoped_refptr<webrtc::RTCStatsCollectorCallback>(
        new StatsObserver([fec, diag](
                              const webrtc::scoped_refptr<const webrtc::RTCStatsReport>&
                                  report) {
            if (!report) return;
            bool any = false;

            // ---- A. 本端接收：把关键指标提取到局部变量，供下面增量计算 ----
            bool     haveInbound = false;
            uint32_t recv = 0;
            int32_t  lost = 0;
            uint64_t fecRecv = 0, fecDisc = 0;
            uint32_t nack = 0;
            uint64_t rtxRecv = 0;
            uint32_t decoded = 0, freeze = 0;
            double   jitterMs = 0.0;
            // 耗时类（累计秒 / 累计计数），下面统一做差求这 1 秒的平均值
            double   decodeTime = 0.0, jbDelay = 0.0;
            double   jbTarget = 0.0, jbMin = 0.0;
            uint64_t jbEmitted  = 0;
            uint32_t width = 0, height = 0;
            bool     hasFecSsrc = false;
            // 帧率 / 码率 / 关键帧请求：全部是累计值，下面做差得到每秒增量
            uint64_t bytesRecv = 0, framesRecv = 0;
            uint32_t pliCount = 0, firCount = 0;

            for (const auto* s :
                 report->GetStatsOfType<webrtc::RTCInboundRtpStreamStats>()) {
                if (!s->kind || *s->kind != "video") continue;
                any = haveInbound = true;

                recv     = s->packets_received.value_or(0);
                lost     = s->packets_lost.value_or(0);
                fecRecv  = s->fec_packets_received.value_or(0);
                fecDisc  = s->fec_packets_discarded.value_or(0);
                nack     = s->nack_count.value_or(0);
                rtxRecv  = s->retransmitted_packets_received.value_or(0);
                decoded  = s->frames_decoded.value_or(0);
                freeze   = s->freeze_count.value_or(0);
                jitterMs = s->jitter.value_or(0.0) * 1000.0;  // 秒 → 毫秒
                width    = s->frame_width.value_or(0);
                height   = s->frame_height.value_or(0);
                // fec_ssrc 只有 FlexFEC 这类独立 FEC 流才会填充，
                // ULPFEC 的 FEC 包混在 RED 里，没有独立 SSRC。
                hasFecSsrc = s->fec_ssrc.has_value();
                // jitter_buffer_delay / total_decode_time 都是"累计秒"，
                // 必须和上一次采样做差才能得到这 1 秒的真实开销。
                decodeTime = s->total_decode_time.value_or(0.0);
                jbDelay    = s->jitter_buffer_delay.value_or(0.0);
                jbEmitted  = s->jitter_buffer_emitted_count.value_or(0);
                jbTarget   = s->jitter_buffer_target_delay.value_or(0.0);
                jbMin      = s->jitter_buffer_minimum_delay.value_or(0.0);

                bytesRecv  = s->bytes_received.value_or(0);
                framesRecv = s->frames_received.value_or(0);
                pliCount   = s->pli_count.value_or(0);
                firCount   = s->fir_count.value_or(0);
            }
            // ---- A2. 本端接收音频：A/V 同步会把视频目标延迟抬到音频缓冲深度 ----
            // video/rtp_streams_synchronizer2.cc 的 ComputeDelays 结果最终通过
            // SetMinimumPlayoutDelay(target_video_delay_ms) 落到视频的
            // min_playout_delay，语义就是"视频等音频"。因此视频侧 300+ms 的
            // 抖动缓冲必须同时观测音频这一路才能归因。
            // jitter_buffer_delay 是"每个样本停留时长"的累加（单位秒），
            // 除以已发射样本数即单个样本的平均停留毫秒数。
            for (const auto* s :
                 report->GetStatsOfType<webrtc::RTCInboundRtpStreamStats>()) {
                if (!s->kind || *s->kind != "audio") continue;
                const uint64_t emitted = s->jitter_buffer_emitted_count.value_or(0);
                const double   perMs =
                    emitted > 0
                        ? s->jitter_buffer_delay.value_or(0.0) * 1000.0 / (double)emitted
                        : 0.0;
                const double   targetMs =
                    emitted > 0
                        ? s->jitter_buffer_target_delay.value_or(0.0) * 1000.0 /
                              (double)emitted
                        : 0.0;
                const double   minMs =
                    emitted > 0
                        ? s->jitter_buffer_minimum_delay.value_or(0.0) * 1000.0 /
                              (double)emitted
                        : 0.0;
                LOGT("stats",
                     "[收-音频] 收包=%u 抖动=%.1fms 缓冲/样本=%.1fms "
                     "目标/样本=%.1fms 最小/样本=%.1fms",
                     s->packets_received.value_or(0),
                     s->jitter.value_or(0.0) * 1000.0, perMs, targetMs, minMs);
            }


            // ---- B. 本端发送：对端反馈给我的压力（对端弱网信号） ----
            bool     haveOutbound = false;
            uint64_t sent = 0, rtxSent = 0;
            uint32_t outNack = 0, encoded = 0;
            double   encTime = 0.0, sendDelay = 0.0;
            // 发送侧：实际码率、目标码率、帧率、编码器限制原因（cpu/bandwidth/none）
            uint64_t bytesSent = 0, framesSent = 0;
            double   targetKbps = 0.0;
            uint32_t outW = 0, outH = 0;
            std::string qlr;
            for (const auto* s :
                 report->GetStatsOfType<webrtc::RTCOutboundRtpStreamStats>()) {
                if (!s->kind || *s->kind != "video") continue;
                any = haveOutbound = true;

                sent    = s->packets_sent.value_or(0);
                // outNack：对端发来的 NACK 数 → 对端收不到我发的包；
                // rtxSent：我应 NACK 发出的重传包数 → 重传兜底的实际开销。
                outNack = s->nack_count.value_or(0);
                rtxSent = s->retransmitted_packets_sent.value_or(0);
                encoded = s->frames_encoded.value_or(0);
                encTime   = s->total_encode_time.value_or(0.0);
                sendDelay = s->total_packet_send_delay.value_or(0.0);

                bytesSent  = s->bytes_sent.value_or(0);
                framesSent = s->frames_sent.value_or(0);
                targetKbps = s->target_bitrate.value_or(0.0) / 1000.0;
                outW       = s->frame_width.value_or(0);
                outH       = s->frame_height.value_or(0);
                qlr        = s->quality_limitation_reason.value_or("");
            }

            // ---- B2. 本端音频发送：验证自实现 WASAPI 采集是否真的进了编码器 ----
            // 音频统计不参与上面的视频弱网判定，只做一行观测：
            // 发包数随时间增长 → PushPcm → 发送流 → Opus 这条链路是通的；
            // 恒为 0 则说明采集没起来或 sink 没挂上。
            for (const auto* s :
                 report->GetStatsOfType<webrtc::RTCOutboundRtpStreamStats>()) {
                if (!s->kind || *s->kind != "audio") continue;
                LOGT("stats", "[发-音频] 发包=%llu 字节=%llu",
                     (unsigned long long)s->packets_sent.value_or(0),
                     (unsigned long long)s->bytes_sent.value_or(0));
            }

            // ---- C. 远端 RTCP RR：对端从"接收我的流"视角上报的质量 ----
            // 用它来区分"我收不好"（本端 inbound 差）与"对端收不好"
            // （远端上报差），避免弱网排查方向搞反。
            bool    haveRemote = false;
            double  remoteLossPct = 0.0, remoteRttMs = 0.0;
            int32_t remoteLost = 0;
            for (const auto* s : report->GetStatsOfType<
                     webrtc::RTCRemoteInboundRtpStreamStats>()) {
                if (!s->kind || *s->kind != "video") continue;
                haveRemote    = true;
                // m140 里 fraction_lost 已是 [0,1] 比例（内部由 RR 的
                // fraction_lost_raw/256 换算），直接乘 100 得百分比。
                remoteLossPct = s->fraction_lost.value_or(0.0) * 100.0;
                remoteLost    = s->packets_lost.value_or(0);
                remoteRttMs   = s->round_trip_time.value_or(0.0) * 1000.0;
            }

            if (!any) {
                LOGT("stats", "暂无视频 RTP 统计（尚未连通或没有视频流）");
                return;
            }

            // 以下状态读写在 diag->mtx 下进行：统计回调可能在别的线程执行，
            // 加锁保证 prev*/inWeak 的读写一致。
            std::lock_guard<std::mutex> lock(diag->mtx);

            // 累计值 → 每秒增量。用 >= 判断并兜底 0，防止统计流重建时
            // 计数归零导致 uint 下溢成一个巨大的增量。
            uint64_t dFecRecv = 0, dFecDisc = 0, dRtxRecv = 0, dRtxSent = 0;
            uint32_t dNack = 0, dOutNack = 0, dDecoded = 0, dFreeze = 0;
            if (diag->hasPrev) {
                dFecRecv = fecRecv >= diag->prevFecRecv ? fecRecv - diag->prevFecRecv : 0;
                dFecDisc = fecDisc >= diag->prevFecDisc ? fecDisc - diag->prevFecDisc : 0;
                dNack    = nack >= diag->prevNack ? nack - diag->prevNack : 0;
                dOutNack = outNack >= diag->prevOutNack ? outNack - diag->prevOutNack : 0;
                dRtxRecv = rtxRecv >= diag->prevRtxRecv ? rtxRecv - diag->prevRtxRecv : 0;
                dRtxSent = rtxSent >= diag->prevRtxSent ? rtxSent - diag->prevRtxSent : 0;
                dDecoded = decoded >= diag->prevDecoded ? decoded - diag->prevDecoded : 0;
                dFreeze  = freeze >= diag->prevFreeze ? freeze - diag->prevFreeze : 0;
            }
            // —— 耗时类：累计秒做差 → 这 1 秒的平均单帧 / 单包耗时 ——
            // 注意这两个字段的真实语义（已核对 libwebrtc m140 源码）：
            //   total_encode_time = send_statistics_proxy 里累加的
            //     (encode_finish_ms - encode_start_ms)，而 OveruseFrameDetector
            //     给它的其实是「编码器第一次看到这一帧 → 码流送进 pacer」的
            //     整段时间，也就是 采集→送发 的延迟，不只是编码器 CPU 开销。
            //     异步硬编如果不等输出，每帧会多压一个帧间隔（33ms），
            //     这一项就会显示 60~100ms。
            //   total_decode_time = generic_decoder 里累加的
            //     (now - decode_start)，decode_start 是这一帧交给解码器的时刻，
            //     所以它是「帧在解码器里（含 MFT 内部缓冲）待了多久」。
            //     解码器按 DPB 预取十几帧时，这一项会显示几百毫秒。
            // 两者都是"链路延迟"，不是纯 CPU 开销，故命名上明确区分。
            if (diag->hasPrev) {
                if (encoded >= diag->prevEncFrames && encTime >= diag->prevEncTime) {
                    const uint32_t dEnc = encoded - diag->prevEncFrames;
                    if (dEnc > 0) {
                        LatencyStats::Instance().Add(
                            "发送-采集到送发",
                            (encTime - diag->prevEncTime) * 1e6 / (double)dEnc);
                    }
                }
                if (decoded >= diag->prevDecoded && decodeTime >= diag->prevDecTime) {
                    const uint32_t dDec = decoded - diag->prevDecoded;
                    if (dDec > 0) {
                        LatencyStats::Instance().Add(
                            "解码-解码器内",
                            (decodeTime - diag->prevDecTime) * 1e6 / (double)dDec);
                    }
                }
                if (jbEmitted >= diag->prevJbEmit && jbTarget >= diag->prevJbTarget) {
                    const uint64_t dJbT = jbEmitted - diag->prevJbEmit;
                    if (dJbT > 0) {
                        LatencyStats::Instance().Add(
                            "rx-jitter-target",
                            (jbTarget - diag->prevJbTarget) * 1e6 / (double)dJbT);
                    }
                }
                if (jbEmitted >= diag->prevJbEmit && jbMin >= diag->prevJbMin) {
                    const uint64_t dJbM = jbEmitted - diag->prevJbEmit;
                    if (dJbM > 0) {
                        LatencyStats::Instance().Add(
                            "rx-jitter-min",
                            (jbMin - diag->prevJbMin) * 1e6 / (double)dJbM);
                    }
                }
                if (jbEmitted >= diag->prevJbEmit && jbDelay >= diag->prevJbDelay) {
                    const uint64_t dJb = jbEmitted - diag->prevJbEmit;
                    if (dJb > 0) {
                        LatencyStats::Instance().Add(
                            "接收-jitterbuffer",
                            (jbDelay - diag->prevJbDelay) * 1e6 / (double)dJb);
                    }
                }
                if (sent >= diag->prevSent && sendDelay >= diag->prevSendDelay) {
                    const uint64_t dSent = sent - diag->prevSent;
                    if (dSent > 0) {
                        LatencyStats::Instance().Add(
                            "发送-pacer排队",
                            (sendDelay - diag->prevSendDelay) * 1e6 / (double)dSent);
                    }
                }
            }
            // —— 每秒实时指标：帧率 / 码率 / 丢包率 / FEC / 抖动 / 分辨率 ——
            // 帧数和字节数都是累计值，用本次与上次的差值除以实测间隔得到每秒值；
            // 间隔用 steady_clock 实测，不假设统计回调正好 1 秒触发一次。
            // 必须放在下面"保存本次采样"之前，才能取到上一次的基准值。
            {
                const int64_t nowUs =
                    (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
                if (diag->prevSampleUs > 0 && nowUs > diag->prevSampleUs) {
                    const double dt = (double)(nowUs - diag->prevSampleUs) / 1e6;
                    if (dt > 0.2) {
                        const uint64_t dInBytes =
                            bytesRecv >= diag->prevBytesRecv
                                ? bytesRecv - diag->prevBytesRecv
                                : 0;
                        const uint64_t dOutBytes =
                            bytesSent >= diag->prevBytesSent
                                ? bytesSent - diag->prevBytesSent
                                : 0;
                        const uint32_t dFramesIn =
                            framesRecv >= diag->prevFramesRecv
                                ? (uint32_t)(framesRecv - diag->prevFramesRecv)
                                : 0;
                        const uint32_t dFramesOut =
                            framesSent >= diag->prevFramesSent
                                ? (uint32_t)(framesSent - diag->prevFramesSent)
                                : 0;
                        const uint32_t dEnc =
                            encoded >= diag->prevEncFrames
                                ? encoded - diag->prevEncFrames
                                : 0;
                        const uint32_t dPli =
                            pliCount >= diag->prevPli ? pliCount - diag->prevPli : 0;
                        const uint32_t dRcvPk =
                            recv >= diag->prevRecv ? recv - diag->prevRecv : 0;
                        const uint32_t dLostPk =
                            lost >= diag->prevLost ? (uint32_t)(lost - diag->prevLost) : 0;
                        const double lossSec =
                            (dRcvPk + dLostPk) > 0
                                ? 100.0 * (double)dLostPk / (double)(dRcvPk + dLostPk)
                                : 0.0;
                        LOGT("stats",
                             "[每秒] 收 %ux%u 帧率=%.1ffps 码率=%.0fkbps "
                             "丢包=%.2f%%(%u/%u) 抖动=%.1fms NACK+%u FEC收+%llu 弃+%llu "
                             "解码+%u PLI+%u | 发 %ux%u 帧率=%.1ffps 码率=%.0fkbps "
                             "目标=%.0fkbps NACK+%u 重传+%llu 编码+%u",
                             width, height, (double)dFramesIn / dt,
                             (double)dInBytes * 8.0 / dt / 1000.0, lossSec, dLostPk,
                             dRcvPk, jitterMs, dNack, (unsigned long long)dFecRecv,
                             (unsigned long long)dFecDisc, dDecoded, dPli, outW, outH,
                             (double)dFramesOut / dt,
                             (double)dOutBytes * 8.0 / dt / 1000.0, targetKbps, dOutNack,
                             (unsigned long long)dRtxSent, dEnc);
                    }
                }
                diag->prevBytesRecv  = bytesRecv;
                diag->prevBytesSent  = bytesSent;
                diag->prevFramesRecv = framesRecv;
                diag->prevFramesSent = framesSent;
                diag->prevPli       = pliCount;
                diag->prevRecv      = recv;
                diag->prevLost      = lost;
                diag->prevSampleUs  = nowUs;
            }

            // 保存本次采样，作为下一次算增量的基准。
            diag->hasPrev     = true;
            diag->prevFecRecv = fecRecv;
            diag->prevFecDisc = fecDisc;
            diag->prevNack    = nack;
            diag->prevOutNack = outNack;
            diag->prevRtxRecv = rtxRecv;
            diag->prevRtxSent = rtxSent;
            diag->prevDecoded = decoded;
            diag->prevFreeze  = freeze;
            diag->prevEncTime   = encTime;
            diag->prevEncFrames = encoded;
            diag->prevDecTime   = decodeTime;
            diag->prevJbDelay   = jbDelay;
            diag->prevJbTarget  = jbTarget;
            diag->prevJbMin     = jbMin;
            diag->prevJbEmit    = jbEmitted;
            diag->prevSendDelay = sendDelay;
            diag->prevSent      = sent;

            double total   = (double)recv + (double)lost;
            double lossPct = total > 0.0 ? 100.0 * (double)lost / total : 0.0;

            // FEC 三层判断（层层递进，排查时按这个顺序看）：
            //   fecNegotiated —— SDP 协商里有没有 FEC（来自对端 answer）；
            //   fecActive     —— 是否真的在收 FEC 包（fec_packets_received>0
            //                    或存在独立 fec_ssrc）。协商了但收不到 FEC 包，
            //                    通常是对端没在发（发送侧 trial/偏好没生效）。
            //   fecRecovered  —— 收-弃 = 实际用于还原媒体的 FEC 包数；
            //                    恢复率低说明 FEC 包本身也在丢，弱网太严重。
            bool fecNegotiated = fec.find("ULPFEC") != std::string::npos ||
                                 fec.find("FlexFEC") != std::string::npos;
            bool     fecActive     = fecRecv > 0 || hasFecSsrc;
            uint64_t fecRecovered  = fecRecv >= fecDisc ? fecRecv - fecDisc : 0;
            double   fecRecoverPct = fecRecv > 0
                                         ? 100.0 * (double)fecRecovered / (double)fecRecv
                                         : 0.0;

            // 弱网判定：本端三条信号任一命中，或对端两条信号任一命中。
            // recv > 0 用来排除"还没收到任何包"的启动阶段，避免误报。
            bool weak = (haveInbound && recv > 0 &&
                         (lossPct >= kWeakLossPct || jitterMs >= kWeakJitterMs ||
                          dNack >= kWeakNackPerSec)) ||
                        (haveRemote && remoteLossPct >= kWeakRemoteLossPct) ||
                        (haveOutbound && dOutNack >= kWeakNackPerSec);

            // 弱网状态机（只在状态切换时打醒目日志，避免刷屏）：
            //   未弱网 → 弱网：打印一次完整诊断快照（协商/启用/计数/对端侧）；
            //   弱网 → 弱网：每秒一条 [弱网第N秒] 增量明细；
            //   弱网 → 恢复：打印持续秒数与累计恢复包数。
            if (weak && !diag->inWeak) {
                diag->inWeak     = true;
                diag->weakRounds = 1;
                ++diag->weakEpisodes;
                LOGT("fec",
                     "===== 弱网检测：进入弱网（第 %d 次），开始输出 FEC 详细日志 =====",
                     diag->weakEpisodes);
                LOGT("fec",
                     "FEC 协商=%s 已启用=%s 实际收FEC包=%s | 本端丢包=%.2f%%(%d/%u) "
                     "抖动=%.1fms 每秒NACK=%u 每秒重传收=%llu",
                     fec.c_str(), fecNegotiated ? "是" : "否",
                     fecActive ? "是" : "否(未收到FEC包)", lossPct, lost, recv,
                     jitterMs, dNack, (unsigned long long)dRtxRecv);
                LOGT("fec",
                     "FEC 计数：收=%llu(+%llu) 弃=%llu(+%llu) 恢复=%llu(+%llu) "
                     "恢复率=%.1f%% fec_ssrc=%d | 解码=%u(+%u) 冻结=%u(+%u) %ux%u",
                     (unsigned long long)fecRecv, (unsigned long long)dFecRecv,
                     (unsigned long long)fecDisc, (unsigned long long)dFecDisc,
                     (unsigned long long)fecRecovered,
                     (unsigned long long)(dFecRecv >= dFecDisc ? dFecRecv - dFecDisc : 0),
                     fecRecoverPct, (int)hasFecSsrc, decoded, dDecoded, freeze,
                     dFreeze, width, height);
                LOGT("fec",
                     "对端侧：远端上报丢包=%.2f%%(%d) RTT=%.1fms | 对端NACK=%u(+%u) "
                     "重传发=%llu(+%llu) 发包=%llu",
                     remoteLossPct, remoteLost, remoteRttMs, outNack, dOutNack,
                     (unsigned long long)rtxSent, (unsigned long long)dRtxSent,
                     (unsigned long long)sent);
            } else if (weak) {
                ++diag->weakRounds;
                LOGT("fec",
                     "[弱网第%d秒] FEC=%s 丢包=%.2f%% 抖动=%.1fms NACK+%u "
                     "FEC收+%llu 弃+%llu 恢复+%llu(%.1f%%) RTX收+%llu "
                     "对端NACK+%u 重传发+%llu 解码+%u 冻结+%u 远端丢包=%.2f%% RTT=%.1fms",
                     diag->weakRounds, fec.c_str(), lossPct, jitterMs, dNack,
                     (unsigned long long)dFecRecv, (unsigned long long)dFecDisc,
                     (unsigned long long)(dFecRecv >= dFecDisc ? dFecRecv - dFecDisc : 0),
                     fecRecoverPct, (unsigned long long)dRtxRecv, dOutNack,
                     (unsigned long long)dRtxSent, dDecoded, dFreeze,
                     remoteLossPct, remoteRttMs);
            } else if (diag->inWeak) {
                LOGT("fec",
                     "===== 弱网恢复：持续 %d 秒，FEC 累计恢复 %llu 包"
                     "（收=%llu 弃=%llu），当前丢包=%.2f%% 抖动=%.1fms =====",
                     diag->weakRounds, (unsigned long long)fecRecovered,
                     (unsigned long long)fecRecv, (unsigned long long)fecDisc,
                     lossPct, jitterMs);
                diag->inWeak     = false;
                diag->weakRounds = 0;
            }
        }));

    pc->GetStats(cb.get());
}
}  // namespace vm::p2p
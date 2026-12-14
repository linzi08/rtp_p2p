// =============================================================================
// Media Foundation 硬件编解码器实现（H.264 / H.265）
// 设计说明见 mf_video_codec.h 顶部。
// =============================================================================
#include "mf_video_codec.h"

#include <windows.h>

#include <codecapi.h>
#include <strmif.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <timeapi.h>

#include <api/video/i420_buffer.h>
#include <api/video/video_frame.h>
#include <api/video/video_frame_buffer.h>

#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "../util/latency_stats.h"
#include "../util/log.h"

namespace vm::media {

namespace {
int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

const char* TAG = "mf";

int64_t NowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// webrtc::SystemTimeNanos() 在 Windows 上用的就是 timeGetTime()（见 rtc_base/system_time.cc），
// 所以钟差必须按 timeGetTime() 算：GetTickCount64 的更新粒度随系统计时器周期走，
// 实测有 ~15.6ms 的量化抖动，会让统计凭空抖动 ±10ms。
// NowUs() 用的是 steady_clock（QPC），两者相减就是这条固定钟差。
int64_t WebrtcClockOffsetUs() {
    static std::atomic<DWORD> lastMs{0};
    static std::atomic<int64_t> wrapUs{0};
    const DWORD now = ::timeGetTime();
    const DWORD prev = lastMs.exchange(now);
    // timeGetTime 是 32 位毫秒计数，49.7 天回绕一次，回绕时补 2^32 毫秒。
    if (now < prev && prev > 0xf0000000u && now < 0x0fffffffu) {
        wrapUs += (1LL << 32) * 1000;
    }
    return NowUs() - (wrapUs.load() + static_cast<int64_t>(now) * 1000);
}

// 作用域计时器：构造打点，析构时把本阶段耗时写入全链路统计。
struct StageTimer {
    explicit StageTimer(const char* stage) : stage_(stage), t0_(NowUs()) {}
    ~StageTimer() {
        const int64_t us = NowUs() - t0_;
        if (us > 0) {
            LatencyStats::Instance().Add(stage_, static_cast<double>(us));
        }
    }
    StageTimer(const StageTimer&)            = delete;
    StageTimer& operator=(const StageTimer&) = delete;
    const char* stage_;
    int64_t     t0_;
};


// 本地定义媒体子类型 GUID：避免依赖 mfuuid.lib 是否导出这些符号。
// 数值等价于 mfapi.h 里的 MFVideoFormat_* （FCC 宏把四字符码放到 GUID.Data1）。
const GUID kSubtypeNv12   = {0x3231564E, 0x0000, 0x0010,
                             {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubtypeH264   = {0x34363248, 0x0000, 0x0010,
                             {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubtypeHevc   = {0x43564548, 0x0000, 0x0010,
                             {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubtypeH264Es = {0x3F40F4F0, 0x5622, 0x4FF8,
                             {0xB6, 0xD8, 0xA1, 0x7A, 0x58, 0x4B, 0xEE, 0x5E}};
const GUID kSubtypeHevcEs = {0x53564548, 0x0000, 0x0010,
                             {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

// ICodecAPI 参数 GUID（数值取自 codecapi.h 的 STATIC_CODECAPI_* 宏）
const GUID kCodecApiLowLatency = {0x9c27891a, 0xed7a, 0x40e1,
                                  {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};
const GUID kCodecApiBPictureCount = {0x8d390aac, 0xdc5c, 0x4200,
                                     {0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2}};
const GUID kCodecApiForceKeyFrame = {0x398c1b98, 0x8353, 0x475a,
                                     {0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45}};
const GUID kCodecApiMeanBitRate = {0xf7222374, 0x2144, 0x4815,
                                   {0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52}};
const GUID kCodecApiMaxBitRate = {0x9651eae4, 0x39b9, 0x4ebf,
                                  {0x85, 0xef, 0xd7, 0xf4, 0x44, 0xec, 0x74, 0x65}};
const GUID kCodecApiRateControlMode = {0x1c0608e9, 0x370c, 0x4710,
                                       {0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23}};
const GUID kCodecApiGopSize = {0x95f31b26, 0x95a4, 0x41aa,
                               {0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1}};
const UINT32 kRateControlCbr = 0;   // eAVEncCommonRateControlMode_CBR

// 编码/解码线程各自需要 COM（MTA）。线程局部只做一次，不配对 Uninitialize：
// 进程生命周期内线程数很少，泄漏一次引用计数可以接受。
void EnsureThreadCom() {
    static thread_local bool done = false;
    if (done) return;
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    done = true;
}

// 枚举并激活一个硬件 MFT。SORTANDFILTER 让系统把"最优"的排在前面。
// allowSoftware：只对解码器有意义。硬件解码 MFT 没有时，是否回落系统内置
// 软解 MFT（Microsoft H.264 / HEVC Video Decoder MFT）。
IMFTransform* ActivateMft(bool encoder, MfCodecKind kind,
                          GUID* outSubtype = nullptr,
                          bool allowSoftware = true) {
    EnsureThreadCom();

    MFT_REGISTER_TYPE_INFO inType{};
    inType.guidMajorType = MFMediaType_Video;

    MFT_REGISTER_TYPE_INFO outType{};
    outType.guidMajorType = MFMediaType_Video;

    // 编码器输出子类型的注册写法在不同驱动里不一致：
    //   多数驱动（含 Intel 核显）注册 MFVideoFormat_H264 / HEVC；
    //   少数注册 MFVideoFormat_H264_ES / HEVC_ES。
    // 所以枚举时两种都试，先试 H264/HEVC（Chromium 也是这么写的）。
    const GUID kEncOut1 = (kind == MfCodecKind::kH265) ? kSubtypeHevc
                                                        : kSubtypeH264;
    const GUID kEncOut2 = (kind == MfCodecKind::kH265) ? kSubtypeHevcEs
                                                        : kSubtypeH264Es;
    if (encoder) {
        inType.guidSubtype = kSubtypeNv12;
    } else {
        // 解码：压缩码流进，NV12 出
        inType.guidSubtype  = (kind == MfCodecKind::kH265) ? kSubtypeHevc
                                                          : kSubtypeH264;
        outType.guidSubtype = kSubtypeNv12;
    }

    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    HRESULT hr = E_FAIL;
    const UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    if (encoder) {
        // 编码器：输出子类型两种写法都试一次，命中即停。
        const GUID* outs[2] = {&kEncOut1, &kEncOut2};
        for (int i = 0; i < 2; ++i) {
            outType.guidSubtype = *outs[i];
            acts  = nullptr;
            count = 0;
            hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &inType,
                             &outType, &acts, &count);
            if (SUCCEEDED(hr) && acts && count > 0) {
                if (outSubtype) *outSubtype = *outs[i];
                break;
            }
            if (acts) ::CoTaskMemFree(acts);
            acts = nullptr;
        }
    } else {
        hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &inType, &outType,
                         &acts, &count);
        if ((FAILED(hr) || count == 0) && allowSoftware) {
            // 本机实测：显卡的解码器走 DXVA/D3D11VA，不进 MFT 枚举，
            // 所以硬件解码 MFT 经常是 0 个。此时回落系统内置的软解 MFT
            // （Microsoft H.264 / HEVC Video Decoder MFT），保证还能出画面。
            const UINT32 allFlags = MFT_ENUM_FLAG_SYNCMFT |
                                    MFT_ENUM_FLAG_ASYNCMFT |
                                    MFT_ENUM_FLAG_HARDWARE |
                                    MFT_ENUM_FLAG_SORTANDFILTER;
            hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, allFlags, &inType,
                             &outType, &acts, &count);
        }
    }
    if (FAILED(hr) || !acts || count == 0) {
        LOGT(TAG, "%s %s MFT 枚举为空 hr=0x%08x count=%u", MfCodecName(kind),
             encoder ? "编码" : "解码", static_cast<unsigned>(hr),
             static_cast<unsigned>(count));
        if (acts) ::CoTaskMemFree(acts);
        return nullptr;
    }
    LOGT(TAG, "%s %s MFT 命中 %u 个", MfCodecName(kind),
         encoder ? "编码" : "解码", static_cast<unsigned>(count));

    IMFTransform* mft = nullptr;
    for (UINT32 i = 0; i < count && !mft; ++i) {
        if (SUCCEEDED(acts[i]->ActivateObject(IID_PPV_ARGS(&mft)) )) {
            if (mft) {
                // 打一行"最终用的是哪个 MFT"，硬件/软解一目了然。
                WCHAR* name = nullptr;
                UINT32 nameLen = 0;
                if (SUCCEEDED(acts[i]->GetAllocatedString(
                        MFT_FRIENDLY_NAME_Attribute, &name, &nameLen)) &&
                    name) {
                    char utf8[256] = {};
                    ::WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8,
                                          sizeof(utf8) - 1, nullptr, nullptr);
                    LOGT(TAG, "%s %s 使用 MFT: %s", MfCodecName(kind),
                         encoder ? "编码" : "解码", utf8);
                    ::CoTaskMemFree(name);
                }
                break;
            }
        }
    }
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    ::CoTaskMemFree(acts);
    return mft;
}

// I420（三平面）-> NV12（Y 平面 + 交错 UV 半平面）
void I420ToNv12(const webrtc::I420BufferInterface& src, uint8_t* dst) {
    const int w = src.width();
    const int h = src.height();
    uint8_t* dy  = dst;
    uint8_t* duv = dst + static_cast<size_t>(w) * h;
    for (int r = 0; r < h; ++r) {
        std::memcpy(dy + static_cast<size_t>(r) * w,
                    src.DataY() + static_cast<size_t>(r) * src.StrideY(), w);
    }
    for (int r = 0; r < h / 2; ++r) {
        const uint8_t* su = src.DataU() + static_cast<size_t>(r) * src.StrideU();
        const uint8_t* sv = src.DataV() + static_cast<size_t>(r) * src.StrideV();
        uint8_t* d = duv + static_cast<size_t>(r) * w;
        for (int c = 0; c < w / 2; ++c) {
            d[2 * c]     = su[c];
            d[2 * c + 1] = sv[c];
        }
    }
}

// NV12 -> I420
void Nv12ToI420(const uint8_t* src, int w, int h, webrtc::I420Buffer* dst) {
    const uint8_t* sy  = src;
    const uint8_t* suv = src + static_cast<size_t>(w) * h;
    for (int r = 0; r < h; ++r) {
        std::memcpy(dst->MutableDataY() + static_cast<size_t>(r) * dst->StrideY(),
                    sy + static_cast<size_t>(r) * w, w);
    }
    for (int r = 0; r < h / 2; ++r) {
        const uint8_t* s  = suv + static_cast<size_t>(r) * w;
        uint8_t* du = dst->MutableDataU() + static_cast<size_t>(r) * dst->StrideU();
        uint8_t* dv = dst->MutableDataV() + static_cast<size_t>(r) * dst->StrideV();
        for (int c = 0; c < w / 2; ++c) {
            du[c] = s[2 * c];
            dv[c] = s[2 * c + 1];
        }
    }
}

// 扫 Annex-B 起始码，按 NAL 类型判断是不是关键帧。
//   H.264: type 5(IDR) / 7(SPS) / 8(PPS)
//   H.265: type 16..21(IRAP) / 32(VPS) / 33(SPS) / 34(PPS)
bool IsKeyFrame(const uint8_t* data, size_t len, MfCodecKind kind) {
    if (!data || len < 5) return false;
    for (size_t i = 0; i + 4 <= len; ++i) {
        if (data[i] != 0 || data[i + 1] != 0) continue;
        size_t hdr = 0;
        if (data[i + 2] == 1) {
            hdr = 3;
        } else if (i + 3 < len && data[i + 2] == 0 && data[i + 3] == 1) {
            hdr = 4;
        }
        if (hdr == 0) continue;
        const size_t p = i + hdr;
        if (p >= len) break;
        if (kind == MfCodecKind::kH264) {
            const int t = data[p] & 0x1F;
            if (t == 5 || t == 7 || t == 8) return true;
        } else {
            const int t = (data[p] >> 1) & 0x3F;
            if ((t >= 16 && t <= 21) || t == 32 || t == 33 || t == 34) return true;
        }
        i = p - 1;
    }
    return false;
}

}  // namespace

void MfEnsureStarted() {
    static std::once_flag once;
    std::call_once(once, [] {
        EnsureThreadCom();
        HRESULT hr = ::MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) {
            LOGT(TAG, "MFStartup 失败 hr=0x%08x", static_cast<unsigned>(hr));
        }
    });
}

const char* MfCodecName(MfCodecKind kind) {
    return kind == MfCodecKind::kH265 ? "H265" : "H264";
}

bool MfProbeHardwareEncoder(MfCodecKind kind) {
    MfEnsureStarted();
    IMFTransform* mft = ActivateMft(true, kind);
    if (!mft) return false;
    mft->Release();
    return true;
}

// 注意：本机实测硬件解码 MFT 往往为 0 个（显卡解码走 DXVA，不注册 MFT），
// 所以这里探测的是"能不能解码"，允许回落到系统内置软解 MFT。
bool MfProbeDecoder(MfCodecKind kind) {
    MfEnsureStarted();
    IMFTransform* mft = ActivateMft(false, kind, nullptr, true);
    if (!mft) return false;
    mft->Release();
    return true;
}

namespace {

// ===========================================================================
// 硬件编码器
// ===========================================================================
class MfEncoder final : public webrtc::VideoEncoder {
public:
    explicit MfEncoder(MfCodecKind kind) : kind_(kind) {}
    ~MfEncoder() override { Release(); }

    int InitEncode(const webrtc::VideoCodec* cfg, const Settings& settings) override;
    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) override {
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t Release() override;
    int32_t Encode(const webrtc::VideoFrame& frame,
                   const std::vector<webrtc::VideoFrameType>* frame_types) override;
    void SetRates(const RateControlParameters& parameters) override;
    EncoderInfo GetEncoderInfo() const override;

private:
    GUID OutSubtype() const;
    bool ConfigureTypes();
    bool PrepareTransform();
    bool ResetTransform();
    void ClearPendingFrames();
    bool ApplyBitrate();
    bool ApplyBitrateLive();
    bool ForceKeyFrame();
    void ClearForceKeyFlag();
    void ApplyLowLatency();
    HRESULT CreateInputSample(int64_t ts_us, IMFSample** out);
    void TryFeedInput();
    void PushRtp(int64_t ts100ns, uint32_t rtp, int64_t bcUs);
    uint32_t TakeRtp(int64_t ts100ns, int64_t* feedWallUs = nullptr,
                     int64_t* bcUs = nullptr);
    HRESULT ReadOneOutput(IMFSample** outSample);
    void Deliver(IMFSample* sample, uint32_t rtp, int64_t feedWallUs,
                int64_t bcUs);
    int32_t DrainSync();    void StartDrainThread();
    void StopDrainThread();
    void DrainLoop();
    void DrainEventsOnce();

    MfCodecKind kind_;
    IMFTransform* mft_ = nullptr;
    IMFMediaEventGenerator* events_ = nullptr;
    webrtc::EncodedImageCallback* callback_ = nullptr;
    bool async_ = false;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    double fps_ = 30.0;
    uint32_t bitrate_ = 2000000;
    bool bitrateDirty_ = false;
    // 强制关键帧标志：驱动把它当成"粘性开关"，喂完这一帧必须手动清掉。
    bool forceKeyPending_ = false;
    // MF_E_NOTACCEPTING 是异步硬编的正常背压，几乎每一帧都会遇到一次。
    // 逐帧打日志会刷爆日志（实测 3 分钟 5000 行，把真正有用的行全冲掉），
    // 所以按时间节流：最多每 5 秒打一行，并带上这一窗口内的累计次数。
    int64_t  lastNotAcceptingLogMs_ = 0;
    uint64_t notAcceptingCount_     = 0;
    // ProcessInput 返回硬错误（E_FAIL）时的日志节流与自愈计数。
    int64_t  lastFeedFailLogMs_ = 0;
    uint64_t feedFailCount_     = 0;
    uint64_t resetCount_        = 0;
    uint32_t rtp_ = 0;
    std::vector<uint8_t> nv12_;
    // 异步 MFT 的待喂帧队列：硬件编码器需要 2~3 帧在途才跑得满吞吐。
    struct PendingFrame {
        IMFSample* sample;
        uint32_t   rtp;
        int64_t    ts100ns;
        // 该帧被采集侧分发（Broadcast）的时刻，steady 微秒。
        // 用它算「采集→码流」可以完全避开 webrtc 时钟与 QPC 的固定偏移。
        int64_t    bcUs;
    };
    std::deque<PendingFrame> pendingQ_;
    static constexpr size_t kMaxPendingFrames = 3;
    // Encode 里"等本帧输出"的上限。硬编单帧 5~10ms，8ms 能覆盖绝大多数情况，
    // 又不至于把编码线程长时间占住（30fps 的帧间隔是 33ms）。
    static constexpr int64_t kOutputWaitMs = 8;
    std::atomic<uint64_t> dropCount_{0};
    // 已喂进去但还没吐出来的帧：按采样时间配对 RTP 时间戳。
    // 不用先进先出队列，是因为驱动内部可能丢帧——丢一帧就整体错位，
    // 之后每帧 RTP 都配错，上层（编码耗时、码控、jitter buffer）统计全乱。
    struct RtpEntry {
        int64_t  ts;
        uint32_t rtp;
        int64_t  wallUs;   // 该帧被喂进驱动的时刻（steady 微秒）
        int64_t  bcUs;     // 该帧被采集侧分发的时刻（steady 微秒）
    };
    RtpEntry rtpRing_[32] = {};
    int rtpHead_  = 0;
    int rtpCount_ = 0;
    uint32_t lastRtp_ = 0;
    std::atomic<uint64_t> rtpMiss_{0};
    // 观测：本统计周期内 WebRTC 送来多少帧、实际喂进 MFT 多少帧。
    // 两个数差得多说明编码器吞吐跟不上、帧被丢，码率自然上不去。
    std::atomic<uint64_t> inputCount_{0};
    std::atomic<uint64_t> feedCount_{0};
    // 已交给上层的编码帧数（观测用）。
    std::atomic<uint64_t> deliverCount_{0};
    // 异步 MFT 的"喂入/取输出"必须由独立线程驱动：驱动只在事件到来时才接受
    // 输入，如果只在 Encode 里排空事件，一帧要白等 1~3 个帧间隔（实测 30fps
    // 下"采集→真正喂进驱动"要 96ms）。独立线程 1ms 轮询事件，待喂帧基本
    // 在 1ms 内就被喂进驱动，编码侧延迟从 128ms 降到 30ms 量级。
    std::recursive_mutex mftMu_;
    std::thread       drainThread_;
    std::atomic<bool> drainStop_{false};
    // 驱动已经开口要过数据、但当时本地没有帧可喂。等 Encode 推进新帧时
    // 立刻补喂，否则要等到驱动下一次发 NeedInput（可能已是下一个帧间隔）。
    bool needInput_   = false;
    // 驱动进了错误态（ProcessInput 一律 E_FAIL），等编码线程来重建编码器：
    // 重建要停掉取输出线程，不能在驱动事件线程里直接做。
    std::atomic<bool> resetNeeded_{false};
    // 取输出线程取到、还没交给上层的样本。交付要在锁外做（上层回调可能耗时），
    // 所以先暂存，出了锁再 Deliver。
    struct OutFrame {
        IMFSample* sample;
        int64_t    st100ns;
        uint32_t   rtp;
        int64_t    feedWallUs;
        int64_t    bcUs;
    };
    std::vector<OutFrame> outQ_;    // 真实帧间隔（微秒）：实时编码的帧间隔有抖动，按实际间隔给时长
    // 比固定 1/fps 更准，码控不会把抖动误判成帧率变化。
    int64_t pendingUs_ = 0;
    int64_t pendingDurationUs_ = 0;
    // 驱动改写输出类型（STREAM_CHANGE）时的重试计数，防止递归失控。
    int streamChangeCount_ = 0;
    // 输出码率观测：累计字节/帧数，每 30 帧打一行，用来确认码控是否真的生效。
    uint64_t statBytes_   = 0;
    uint64_t statFrames_  = 0;
    uint64_t statKeys_    = 0;
    int64_t  statSinceMs_ = 0;
    // 枚举时实际命中的输出子类型（H264 / H264_ES / HEVC / HEVC_ES），
    // 设输出类型时必须用同一个，否则 SetOutputType 会被拒。
    GUID outSubtype_ = {};
};

int MfEncoder::InitEncode(const webrtc::VideoCodec* cfg, const Settings& /*settings*/) {
    Release();
    if (!cfg || cfg->width <= 0 || cfg->height <= 0) {
        return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    MfEnsureStarted();
    mft_ = ActivateMft(true, kind_, &outSubtype_);
    if (!mft_) {
        LOGT(TAG, "%s 硬件编码器不可用", MfCodecName(kind_));
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    // NV12 要求宽高为偶数
    width_  = static_cast<uint32_t>(cfg->width & ~1);
    height_ = static_cast<uint32_t>(cfg->height & ~1);
    if (width_ == 0 || height_ == 0) {
        Release();
        return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }
    fps_     = cfg->maxFramerate > 0 ? cfg->maxFramerate : 30.0;
    bitrate_ = cfg->startBitrate > 0 ? cfg->startBitrate * 1000u : 2000000u;

    if (!PrepareTransform()) {
        LOGT(TAG, "%s 编码器初始化失败", MfCodecName(kind_));
        Release();
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    // 异步驱动的喂入/取输出由独立线程负责，这里启动它。
    if (async_) StartDrainThread();

    nv12_.resize(static_cast<size_t>(width_) * height_ * 3 / 2);
    LOGT(TAG, "%s 硬件编码就绪 %ux%u@%.0f bitrate=%u async=%d", MfCodecName(kind_),
         width_, height_, fps_, bitrate_, static_cast<int>(async_));
    return WEBRTC_VIDEO_CODEC_OK;
}

// 激活 MFT + 设类型 + 低延迟 + 开流。InitEncode 与 ResetTransform 共用，
// 保证"首次初始化"和"错误后重建"走完全一样的一条路径。
bool MfEncoder::PrepareTransform() {
    MfEnsureStarted();
    mft_ = ActivateMft(true, kind_, &outSubtype_);
    if (!mft_) {
        LOGT(TAG, "%s 硬件编码器不可用", MfCodecName(kind_));
        return false;
    }

    // 异步 MFT 必须先解锁，否则 ProcessInput 一律返回 MF_E_TRANSFORM_ASYNC_LOCKED。
    // 这是 Intel QSV 最容易踩的坑。
    IMFAttributes* attrs = nullptr;
    async_ = false;
    if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
        UINT32 isAsync = 0;
        attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        async_ = (isAsync != 0);
        if (async_) attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        attrs->Release();
    }

    if (!ConfigureTypes()) {
        LOGT(TAG, "%s 输入/输出媒体类型设置失败", MfCodecName(kind_));
        return false;
    }
    ApplyLowLatency();

    if (async_ && FAILED(mft_->QueryInterface(IID_PPV_ARGS(&events_)))) {
        LOGT(TAG, "%s 异步 MFT 但取不到事件接口", MfCodecName(kind_));
        return false;
    }

    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

// 硬件编码器被打进错误态（ProcessInput 一律 E_FAIL）后的自愈。
//
// 为什么会进错误态：MF 对编码器的约束是 SetOutputType 只能在流 FLUSH 之后、
// BEGIN_STREAMING 之前调用。运行时改码率若走到"重设输出类型"的兜底分支，
// 顺序一旦反了（先 BEGIN_STREAMING 再 SetOutputType），Intel QSV 不报错，
// 而是把 MFT 永久打进错误态——之后每一帧 ProcessInput 都返回 E_FAIL，
// 表现为"本端编码帧数不再增长、发送分辨率变 0x0、对端一直黑屏"。
//
// 错误态没有 API 能复位，唯一可靠的办法是丢掉这个 MFT 实例、按原配置重建。
bool MfEncoder::ResetTransform() {
    // 顺序很重要：先停事件线程（它持续访问 mft_/events_），再释放驱动。
    // 调用本函数时不能持有 mftMu_，否则 join 会和事件线程抢锁而死锁。
    StopDrainThread();
    {
        std::lock_guard<std::recursive_mutex> lk(mftMu_);
        ClearPendingFrames();
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft_->Release();
            mft_ = nullptr;
        }
        if (events_) {
            events_->Release();
            events_ = nullptr;
        }
        needInput_   = false;
        resetNeeded_ = false;
    }
    if (!PrepareTransform()) return false;
    // 重建后码控参数全部回到驱动默认，必须重新下发一次。
    ApplyBitrateLive();
    ForceKeyFrame();   // 关键帧让对端立刻恢复解码
    ++resetCount_;
    LOGT(TAG, "%s 编码器已重建（第 %llu 次），已请求关键帧", MfCodecName(kind_),
         static_cast<unsigned long long>(resetCount_));
    if (async_) StartDrainThread();
    return true;
}

// FLUSH 之后驱动内部的帧已经被丢弃，本地待喂队列里对应的样本也必须清掉，
// 否则这些样本的时间戳再也配不上 RTP，后续每帧都会 RTP 失配。
void MfEncoder::ClearPendingFrames() {
    for (auto& f : pendingQ_) f.sample->Release();
    pendingQ_.clear();
    rtpHead_  = 0;
    rtpCount_ = 0;
}

int32_t MfEncoder::Release() {
    // 先停事件线程，再释放 mft_/events_，否则线程会访问已释放的驱动。
    StopDrainThread();
    std::lock_guard<std::recursive_mutex> lk(mftMu_);
    ClearPendingFrames();
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (events_) {
        events_->Release();
        events_ = nullptr;
    }
    needInput_   = false;
    resetNeeded_ = false;
    async_ = false;
    nv12_.clear();
    return WEBRTC_VIDEO_CODEC_OK;
}

GUID MfEncoder::OutSubtype() const {
    if (outSubtype_.Data1 != 0) return outSubtype_;
    return kind_ == MfCodecKind::kH265 ? kSubtypeHevc : kSubtypeH264;
}

bool MfEncoder::ConfigureTypes() {
    // 编码器要求先设输出类型：它需要先知道要产出什么码流，才能决定输入细节。
    IMFMediaType* out = nullptr;
    if (FAILED(::MFCreateMediaType(&out))) return false;
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, OutSubtype());
    ::MFSetAttributeSize(out, MF_MT_FRAME_SIZE, width_, height_);
    ::MFSetAttributeRatio(out, MF_MT_FRAME_RATE,
                          static_cast<UINT32>(fps_ * 1000), 1000);
    ::MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out->SetUINT32(MF_MT_AVG_BITRATE, bitrate_);
    out->SetUINT32(MF_MT_MPEG2_PROFILE,
                   kind_ == MfCodecKind::kH264 ? eAVEncH264VProfile_Base
                                               : eAVEncH265VProfile_Main_420_8);
    out->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, FALSE);
    HRESULT hr = mft_->SetOutputType(0, out, 0);
    out->Release();
    if (FAILED(hr)) {
        LOGT(TAG, "%s SetOutputType 失败 hr=0x%08x", MfCodecName(kind_),
             static_cast<unsigned>(hr));
        return false;
    }

    IMFMediaType* in = nullptr;
    if (FAILED(::MFCreateMediaType(&in))) return false;
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, kSubtypeNv12);
    ::MFSetAttributeSize(in, MF_MT_FRAME_SIZE, width_, height_);
    ::MFSetAttributeRatio(in, MF_MT_FRAME_RATE,
                          static_cast<UINT32>(fps_ * 1000), 1000);
    ::MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft_->SetInputType(0, in, 0);
    in->Release();
    if (FAILED(hr)) {
        LOGT(TAG, "%s SetInputType 失败 hr=0x%08x", MfCodecName(kind_),
             static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

bool MfEncoder::ApplyBitrate() {
    IMFMediaType* out = nullptr;
    if (FAILED(::MFCreateMediaType(&out))) return false;
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out->SetGUID(MF_MT_SUBTYPE, OutSubtype());
    ::MFSetAttributeSize(out, MF_MT_FRAME_SIZE, width_, height_);
    ::MFSetAttributeRatio(out, MF_MT_FRAME_RATE,
                          static_cast<UINT32>(fps_ * 1000), 1000);
    ::MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out->SetUINT32(MF_MT_AVG_BITRATE, bitrate_);
    out->SetUINT32(MF_MT_MPEG2_PROFILE,
                   kind_ == MfCodecKind::kH264 ? eAVEncH264VProfile_Base
                                               : eAVEncH265VProfile_Main_420_8);
    HRESULT hr = mft_->SetOutputType(0, out, 0);
    out->Release();
    return SUCCEEDED(hr);
}

bool MfEncoder::ApplyBitrateLive() {
    // ICodecAPI 的 MeanBitRate 是"运行中直接改"，不会重置参考链。
    // 返回 false 表示驱动不支持，调用方退回重设输出类型。
    ICodecAPI* api = nullptr;
    if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&api))) || !api) return false;
    VARIANT v;
    ::VariantInit(&v);
    v.vt    = VT_UI4;
    v.ulVal = bitrate_;
    const HRESULT hr = api->SetValue(&kCodecApiMeanBitRate, &v);
    if (SUCCEEDED(hr)) {
        VARIANT vmax;
        ::VariantInit(&vmax);
        vmax.vt    = VT_UI4;
        vmax.ulVal = bitrate_ * 3 / 2;
        api->SetValue(&kCodecApiMaxBitRate, &vmax);
    }
    api->Release();
    return SUCCEEDED(hr);
}

bool MfEncoder::ForceKeyFrame() {
    // 让驱动在"下一帧"插一个 IDR。比 FLUSH 温和得多：不丢已排队的帧。
    ICodecAPI* api = nullptr;
    if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&api))) || !api) return false;
    VARIANT v;
    ::VariantInit(&v);
    v.vt      = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    const HRESULT hr = api->SetValue(&kCodecApiForceKeyFrame, &v);
    api->Release();
    forceKeyPending_ = SUCCEEDED(hr);
    return SUCCEEDED(hr);
}

void MfEncoder::ClearForceKeyFlag() {
    ICodecAPI* api = nullptr;
    if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&api))) || !api) return;
    VARIANT v;
    ::VariantInit(&v);
    v.vt      = VT_BOOL;
    v.boolVal = VARIANT_FALSE;
    api->SetValue(&kCodecApiForceKeyFrame, &v);
    api->Release();
}

void MfEncoder::TryFeedInput() {
    // 调用者必须持有 mftMu_：待喂队列同时被编码线程和事件线程访问。
    // 一直喂到驱动明确说"满了"为止：一次 Encode 可能喂进多帧，
    // 驱动的流水线始终有活干，吞吐才跟得上实时帧率。
    while (!pendingQ_.empty()) {
        PendingFrame& f = pendingQ_.front();
        const HRESULT hr = mft_->ProcessInput(0, f.sample, 0);
        if (hr == MF_E_NOTACCEPTING) {
            ++notAcceptingCount_;
            const int64_t nowMs = NowMs();
            if (nowMs - lastNotAcceptingLogMs_ >= 5000) {
                LOGT(TAG, "%s ProcessInput 背压 NOTACCEPTING 累计 %llu 次（队列满，等事件重喂）",
                     MfCodecName(kind_),
                     static_cast<unsigned long long>(notAcceptingCount_));
                lastNotAcceptingLogMs_ = nowMs;
                notAcceptingCount_     = 0;
            }
            return;
        }
        if (FAILED(hr)) {
            // 硬错误（典型是 E_FAIL）：MFT 已经进了错误态，喂什么都失败。
            // 重建要停掉事件线程，只能由编码线程做，这里只打标记并清掉本帧。
            f.sample->Release();
            pendingQ_.pop_front();
            ++feedFailCount_;
            const int64_t nowMs = NowMs();
            if (nowMs - lastFeedFailLogMs_ >= 5000) {
                LOGT(TAG, "%s ProcessInput 失败 hr=0x%08x（累计 %llu 次），待重建",
                     MfCodecName(kind_), static_cast<unsigned>(hr),
                     static_cast<unsigned long long>(feedFailCount_));
                lastFeedFailLogMs_ = nowMs;
            }
            resetNeeded_ = true;
            return;
        }
        PushRtp(f.ts100ns, f.rtp, f.bcUs);
        ++feedCount_;
        needInput_ = false;
        // 采集分发 → 真正喂进驱动：包含编码队列 + 本地待喂队列的等待。
        // 用采集侧的 steady 时刻，避免 webrtc 时钟（timeGetTime）与 QPC 的固定偏移。
        if (f.bcUs > 0) {
            const int64_t nowUs = NowUs();
            if (nowUs >= f.bcUs) {
                LatencyStats::Instance().Add(
                    "编码-待喂", static_cast<double>(nowUs - f.bcUs));
            }
        }
        if (forceKeyPending_) {
            ClearForceKeyFlag();
            forceKeyPending_ = false;
        }
        f.sample->Release();
        pendingQ_.pop_front();
    }
}

void MfEncoder::PushRtp(int64_t ts100ns, uint32_t rtp, int64_t bcUs) {
    lastRtp_ = rtp;
    if (rtpCount_ == 32) {
        // 环满（正常不会发生，异步 MFT 内部队列远小于 32 帧）：
        // 丢掉最老的一条，保证新帧的时间戳不被挤掉。
        rtpRing_[rtpHead_] = RtpEntry{ts100ns, rtp, NowUs(), bcUs};
        rtpHead_ = (rtpHead_ + 1) % 32;
        return;
    }
    rtpRing_[(rtpHead_ + rtpCount_) % 32] = RtpEntry{ts100ns, rtp, NowUs(), bcUs};
    ++rtpCount_;
}

uint32_t MfEncoder::TakeRtp(int64_t ts100ns, int64_t* feedWallUs, int64_t* bcUs) {
    if (rtpCount_ == 0) return lastRtp_;
    // 先按采样时间精确配对；驱动丢了帧时这一条已经不在了，
    // 退回"取最老一条"，同时累加失配计数供观测。
    const int start = rtpHead_;
    int hit = -1;
    for (int i = 0; i < rtpCount_; ++i) {
        if (rtpRing_[(start + i) % 32].ts == ts100ns) {
            hit = (start + i) % 32;
            break;
        }
    }
    if (hit < 0) {
        ++rtpMiss_;
        hit = start;
    }
    const uint32_t v = rtpRing_[hit].rtp;
    if (feedWallUs) *feedWallUs = rtpRing_[hit].wallUs;
    if (bcUs) *bcUs = rtpRing_[hit].bcUs;
    // 把命中位置及其之前的所有条目都出队（驱动不会再吐出更老的帧了）。
    int removed = 0;
    while (rtpCount_ > 0) {
        const int idx = (rtpHead_ + removed) % 32;
        ++removed;
        --rtpCount_;
        if (idx == hit) break;
    }
    rtpHead_ = (rtpHead_ + removed) % 32;
    return v;
}
void MfEncoder::ApplyLowLatency() {
    // 低延迟：关 B 帧。硬件编码器默认可能开 B 帧，一旦开就会出帧顺序错位 +
    // 多出 2~3 帧延迟，表现为"画面比摄像头慢一截"。
    ICodecAPI* api = nullptr;
    if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&api))) || !api) return;
    VARIANT v;
    ::VariantInit(&v);
    v.vt      = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    api->SetValue(&kCodecApiLowLatency, &v);   // 不支持就忽略
    ::VariantInit(&v);
    v.vt   = VT_UI4;
    v.ulVal = 0;
    api->SetValue(&kCodecApiBPictureCount, &v);

    // GOP 必须显式给，否则 Intel QSV 默认按"全 I 帧"跑：
    // 实测每帧都是 IDR，1080p 单帧 500KB，直接把 pacer 堆到 1 秒以上。
    ::VariantInit(&v);
    v.vt    = VT_UI4;
    v.ulVal = static_cast<UINT32>(fps_ > 0 ? fps_ * 2 : 60);
    api->SetValue(&kCodecApiGopSize, &v);

    // 码率控制必须显式指定，否则 Intel QSV 会按"不限码率"跑：
    // 实测 1080p 输出约 1MB/s（目标 300kbps），pacer 立刻堆积到 1 秒以上。
    ::VariantInit(&v);
    v.vt    = VT_UI4;
    v.ulVal = kRateControlCbr;
    const HRESULT hrMode = api->SetValue(&kCodecApiRateControlMode, &v);
    ::VariantInit(&v);
    v.vt    = VT_UI4;
    v.ulVal = bitrate_;
    const HRESULT hrMean = api->SetValue(&kCodecApiMeanBitRate, &v);
    ::VariantInit(&v);
    v.vt    = VT_UI4;
    v.ulVal = bitrate_ * 3 / 2;
    const HRESULT hrMax = api->SetValue(&kCodecApiMaxBitRate, &v);
    VARIANT rv;
    ::VariantInit(&rv);
    api->GetValue(&kCodecApiMeanBitRate, &rv);
    const unsigned long readMean =
        (rv.vt == VT_UI4) ? static_cast<unsigned long>(rv.ulVal) : 0xFFFFFFFFul;
    ::VariantClear(&rv);
    ::VariantInit(&rv);
    api->GetValue(&kCodecApiRateControlMode, &rv);
    const unsigned long readMode =
        (rv.vt == VT_UI4) ? static_cast<unsigned long>(rv.ulVal) : 0xFFFFFFFFul;
    ::VariantClear(&rv);
    LOGT(TAG, "%s 码控设置 CBR hr=0x%08lx mean hr=0x%08lx max hr=0x%08lx"
         " 回读 mode=%lu mean=%lu",
         MfCodecName(kind_), static_cast<unsigned long>(hrMode),
         static_cast<unsigned long>(hrMean), static_cast<unsigned long>(hrMax),
         readMode, readMean);
    api->Release();
}

HRESULT MfEncoder::CreateInputSample(int64_t ts_us, IMFSample** out) {
    const DWORD need = static_cast<DWORD>(nv12_.size());

    IMFSample* sample = nullptr;
    HRESULT hr = ::MFCreateSample(&sample);
    if (FAILED(hr)) return hr;

    IMFMediaBuffer* buf = nullptr;
    hr = ::MFCreateMemoryBuffer(need, &buf);
    if (FAILED(hr)) {
        sample->Release();
        return hr;
    }

    BYTE* p = nullptr;
    DWORD maxLen = 0;
    if (FAILED(buf->Lock(&p, &maxLen, nullptr))) {
        buf->Release();
        sample->Release();
        return E_FAIL;
    }
    std::memcpy(p, nv12_.data(), need);
    buf->Unlock();
    buf->SetCurrentLength(need);
    sample->AddBuffer(buf);
    buf->Release();

    sample->SetSampleTime(static_cast<LONGLONG>(ts_us) * 10);   // 100ns 单位
    // 用实际帧间隔做时长：首帧还没有间隔时退回 1/fps。
    // 摄像头卡顿后（实测出现过十几秒不出帧）实际间隔会变成一个巨大值，
    // 这种样本时长会被驱动当成异常输入，所以夹在 [1ms, 4 倍帧间隔] 之间。
    int64_t durUs = pendingDurationUs_;
    const int64_t nominalUs = fps_ > 0 ? static_cast<int64_t>(1000000.0 / fps_) : 33333;
    if (durUs < 1000 || durUs > nominalUs * 4) durUs = nominalUs;
    sample->SetSampleDuration(static_cast<LONGLONG>(durUs * 10));
    *out = sample;
    return S_OK;
}
int32_t MfEncoder::Encode(const webrtc::VideoFrame& frame,
                          const std::vector<webrtc::VideoFrameType>* frame_types) {
    if (!mft_ || nv12_.empty()) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if (!callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;

    if (frame.width() != static_cast<int>(width_) ||
        frame.height() != static_cast<int>(height_)) {
        return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    StageTimer timer("编码-总计");
    ++inputCount_;
    rtp_ = frame.rtp_timestamp();

    const int64_t nowUs = NowUs();
    pendingDurationUs_ = pendingUs_ > 0 ? nowUs - pendingUs_ : 0;
    pendingUs_         = nowUs;
    // 进入编码器的排队时间：把"WebRTC 编码队列等待"和"驱动内部排队"区分开。
    // 帧的 timestamp_us 已被 VideoStreamEncoder 钳到 post_time（webrtc 时钟基准），
    // 与 NowUs()（QPC）之间有固定钟差，必须扣掉，否则会凭空多出 20~35ms。
    if (frame.timestamp_us() > 0) {
        const int64_t qUs = nowUs - frame.timestamp_us() - WebrtcClockOffsetUs();
        if (qUs >= 0) {
            LatencyStats::Instance().Add("编码-入口排队", static_cast<double>(qUs));
        }
    }

    // 采集侧在 Broadcast 入口打的 steady 时刻：编码侧所有"采集之后"的阶段都用它，
    // 不碰帧自带的 timestamp_us（webrtc 时钟基准），统计才不会被钟差污染。
    const int64_t bcNowUs = vm::gLastBroadcastUs.load();
    // 帧龄 = 采集分发到进入编码器的耗时。与"编码-入口排队"对照判定性质：
    //   两者接近 -> 帧是新的，等待发生在 WebRTC 编码队列调度；
    //   帧龄明显更小 -> 进来的已是旧帧，队列里压了一个帧间隔。
    if (bcNowUs > 0 && nowUs >= bcNowUs) {
        LatencyStats::Instance().Add("编码-帧龄", static_cast<double>(nowUs - bcNowUs));
    }

    {
        static std::atomic<int64_t> lastStart{0};
        const int64_t ls = lastStart.exchange(nowUs);
        if (ls > 0 && nowUs >= ls) {
            LatencyStats::Instance().Add("编码-调用间隔", static_cast<double>(nowUs - ls));
        }
    }

    {
        static std::atomic<int> dbgClock{0};
        static std::atomic<int64_t> lastCnt{0};
        if (dbgClock.fetch_add(1) % 30 == 0) {
            const int64_t cnt = vm::gBroadcastCount.load();
            const int64_t prevCnt = lastCnt.exchange(cnt);
            const int64_t offUs = WebrtcClockOffsetUs();
            LOGT("mf",
                 "[时钟对照] 帧龄=%.2fms 入队(修正)=%.2fms 新增广播=%lld 钟差(QPC-timeGetTime)=%.2fms",
                 (double)(nowUs - bcNowUs) / 1000.0,
                 (double)(nowUs - frame.timestamp_us() - offUs) / 1000.0,
                 (long long)(prevCnt > 0 ? cnt - prevCnt : 0),
                 (double)offUs / 1000.0);
        }
    }

    const auto tConv0 = std::chrono::steady_clock::now();
    webrtc::scoped_refptr<webrtc::I420BufferInterface> i420 =
        frame.video_frame_buffer()->ToI420();
    if (!i420) return WEBRTC_VIDEO_CODEC_ERROR;
    I420ToNv12(*i420, nv12_.data());
    LatencyStats::Instance().Add("编码-转换",
        std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - tConv0).count());

    // 码率变化：优先用 ICodecAPI 直接改，不动参考链、不丢帧；
    // 驱动不支持时才退回"FLUSH + 重设输出类型"的笨办法。
    bool keyframeHandled = false;
    // 事件线程发现驱动进错误态时只打标记；重建要停掉那个线程，只能在这里做。
    if (resetNeeded_.exchange(false)) {
        LOGT(TAG, "%s 驱动进入错误态，重建编码器", MfCodecName(kind_));
        if (!ResetTransform()) return WEBRTC_VIDEO_CODEC_ERROR;
        keyframeHandled = true;   // ResetTransform 里已经请求过关键帧
    }
    if (bitrateDirty_) {
        bitrateDirty_ = false;
        bool needReset = false;
        {
            std::lock_guard<std::recursive_mutex> lk(mftMu_);
            if (!ApplyBitrateLive()) {
                // 顺序必须是 FLUSH → SetOutputType → BEGIN_STREAMING。
                // 若先 BEGIN_STREAMING 再 SetOutputType，Intel QSV 会把 MFT
                // 永久打进错误态，之后每帧 ProcessInput 都返回 E_FAIL。
                mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                ClearPendingFrames();
                if (!ApplyBitrate()) {
                    needReset = true;
                } else {
                    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
                    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                    ForceKeyFrame();
                }
            }
        }
        if (needReset) {
            LOGT(TAG, "%s 运行中改码率失败，重建编码器", MfCodecName(kind_));
            if (!ResetTransform()) return WEBRTC_VIDEO_CODEC_ERROR;
            keyframeHandled = true;   // ResetTransform 里已经请求过关键帧
        }
    }

    // 关键帧请求：优先 ICodecAPI 的"强制下一帧 IDR"，它不影响 MFT 里
    // 已经排队的帧；驱动不支持才退到 FLUSH。FLUSH 会丢掉 MFT 内部所有
    // 未输出的帧，1080p 硬编时能造成几十毫秒的空窗和延迟尖峰。
    if (!keyframeHandled && frame_types && !frame_types->empty() &&
        frame_types->front() == webrtc::VideoFrameType::kVideoFrameKey) {
        std::lock_guard<std::recursive_mutex> lk(mftMu_);
        if (!ForceKeyFrame()) {
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            ClearPendingFrames();
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            ForceKeyFrame();
        }
    }

    IMFSample* in = nullptr;
    if (FAILED(CreateInputSample(frame.timestamp_us(), &in)) || !in) {
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    if (!async_) {
        // 同步 MFT：喂进去立刻取出来，不存在排队问题。
        HRESULT hr = mft_->ProcessInput(0, in, 0);
        in->Release();
        if (FAILED(hr)) {
            LOGT(TAG, "%s ProcessInput 失败 hr=0x%08x", MfCodecName(kind_),
                 static_cast<unsigned>(hr));
            return WEBRTC_VIDEO_CODEC_ERROR;
        }
        return DrainSync();
    }

    // 异步 MFT（Intel QSV / NVENC 都是）：驱动只在事件到来时才接受输入，
    // 所以喂入/取输出交给独立的事件线程（StartDrainThread）持续驱动。
    // 这里只把帧放进待喂队列并顺手喂一次，绝不在编码线程里等驱动吐数据——
    // 之前那套"Encode 里排空事件 + 有界等待"会让每帧白等 1~3 个帧间隔，
    // 实测"采集→真正喂进驱动"要 96ms，是编码侧延迟的主要来源。
    std::lock_guard<std::recursive_mutex> lk(mftMu_);
    if (pendingQ_.size() >= kMaxPendingFrames) {
        pendingQ_.front().sample->Release();
        pendingQ_.pop_front();
        ++dropCount_;
    }
    pendingQ_.push_back(PendingFrame{in, rtp_, frame.timestamp_us() * 10, bcNowUs});
    const auto tFeed0 = std::chrono::steady_clock::now();
    TryFeedInput();
    LatencyStats::Instance().Add("编码-喂入",
        std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - tFeed0).count());
    return WEBRTC_VIDEO_CODEC_OK;
}

void MfEncoder::SetRates(const RateControlParameters& parameters) {
    const uint32_t bps = parameters.target_bitrate.get_sum_bps();
    if (bps > 0 && bps != bitrate_) {
        bitrate_     = bps;
        bitrateDirty_ = true;
    }
    if (parameters.framerate_fps > 0) {
        fps_ = parameters.framerate_fps;
    }
}

webrtc::VideoEncoder::EncoderInfo MfEncoder::GetEncoderInfo() const {
    EncoderInfo info;
    info.implementation_name           = std::string("MF-") + MfCodecName(kind_);
    info.is_hardware_accelerated       = true;
    info.has_trusted_rate_controller   = true;
    info.requested_resolution_alignment = 2;
    return info;
}

int32_t MfEncoder::DrainSync() {
    for (int guard = 0; guard < 8; ++guard) {
        IMFSample* sample = nullptr;
        if (ReadOneOutput(&sample) != S_OK || !sample) break;
        LONGLONG st = 0;
        sample->GetSampleTime(&st);
        int64_t feedWallUs = 0;
        int64_t bcUs = 0;
        const uint32_t rtp = TakeRtp(static_cast<int64_t>(st), &feedWallUs, &bcUs);
        Deliver(sample, rtp, feedWallUs, bcUs);
        sample->Release();
    }
    return WEBRTC_VIDEO_CODEC_OK;
}

// 事件线程：驱动的 NeedInput/HaveOutput 都只在事件到来时才允许处理。
// 在编码线程里排空事件等于"每个帧间隔才轮询一次"，延迟直接翻倍；
// 独立线程 1ms 轮询，帧从入队到喂进驱动基本在 1~2ms 内完成。
void MfEncoder::StartDrainThread() {
    if (!async_ || drainThread_.joinable()) return;
    drainStop_ = false;
    // 默认系统时钟粒度是 15.6ms，sleep_for(1ms) 会退化成最长 15.6ms，
    // 那样事件线程的响应速度还不如编码线程自己轮询。提到 1ms 后
    // 待喂帧基本能在 1~2ms 内喂进驱动。
    ::timeBeginPeriod(1);
    drainThread_ = std::thread(&MfEncoder::DrainLoop, this);
}

void MfEncoder::StopDrainThread() {
    if (!drainThread_.joinable()) return;
    drainStop_ = true;
    drainThread_.join();
    ::timeEndPeriod(1);
}

void MfEncoder::DrainLoop() {
    std::vector<OutFrame> batch;
    while (!drainStop_.load()) {
        batch.clear();
        {
            std::lock_guard<std::recursive_mutex> lk(mftMu_);
            DrainEventsOnce();
            batch.swap(outQ_);
        }
        // 交付放到锁外：上层回调里可能涉及发送排队，不能占着驱动锁。
        for (auto& f : batch) {
            Deliver(f.sample, f.rtp, f.feedWallUs, f.bcUs);
            f.sample->Release();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::lock_guard<std::recursive_mutex> lk(mftMu_);
    for (auto& f : outQ_) f.sample->Release();
    outQ_.clear();
}

void MfEncoder::DrainEventsOnce() {
    if (!mft_ || !events_) return;
    for (int guard = 0; guard < 8; ++guard) {
        IMFMediaEvent* ev = nullptr;
        HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
        if (FAILED(hr) || !ev) break;

        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        ev->Release();

        if (type == METransformNeedInput) {
            // 驱动开口要数据了：有帧就立刻喂，没帧就记下，等 Encode 补喂。
            needInput_ = true;
            TryFeedInput();
        } else if (type == METransformHaveOutput) {
            IMFSample* sample = nullptr;
            if (ReadOneOutput(&sample) == S_OK && sample) {
                OutFrame out;
                out.sample = sample;
                LONGLONG st = 0;
                sample->GetSampleTime(&st);
                out.st100ns = static_cast<int64_t>(st);
                out.rtp = TakeRtp(out.st100ns, &out.feedWallUs, &out.bcUs);
                outQ_.push_back(out);
            }
        }
    }
}

HRESULT MfEncoder::ReadOneOutput(IMFSample** outSample) {
    *outSample = nullptr;
    MFT_OUTPUT_DATA_BUFFER odb = {};
    odb.dwStreamID = 0;

    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);

    IMFSample* sample = odb.pSample;
    if (odb.pEvents) odb.pEvents->Release();

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        // 驱动改写了输出类型（常见于码流参数调整），按新类型重设一次。
        if (sample) sample->Release();
        IMFMediaType* cur = nullptr;
        if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &cur)) && cur) {
            mft_->SetOutputType(0, cur, 0);
            cur->Release();
        }
        return S_FALSE;
    }
    if (hr != S_OK || !sample) {
        if (sample) sample->Release();
        return S_FALSE;
    }

    // 样本交给调用者，在锁外交付（上层回调不该占着驱动锁）。
    *outSample = sample;
    return S_OK;
}

void MfEncoder::Deliver(IMFSample* sample, uint32_t rtp, int64_t feedWallUs,
                        int64_t bcUs) {
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return;

    // 注意：Lock 的第二个出参是缓冲区容量，不是实际码流长度。
    // 早期版本误把容量当长度，导致每帧都按 512KB 的容量上报，
    // 码率被放大几十倍、pacer 直接堆到 1 秒以上。
    BYTE* p     = nullptr;
    DWORD maxLen = 0;
    if (FAILED(buf->Lock(&p, &maxLen, nullptr))) {
        buf->Release();
        return;
    }
    DWORD len = 0;
    if (FAILED(buf->GetCurrentLength(&len)) || len == 0) len = maxLen;

    if (len > 0 && p) {
        webrtc::EncodedImage image;
        image.SetEncodedData(webrtc::EncodedImageBuffer::Create(p, len));
        image._encodedWidth  = width_;
        image._encodedHeight = height_;
        image.SetRtpTimestamp(rtp);
        // 关键帧判定优先用 MFT 自己给的 CleanPoint 属性（最权威），
        // 驱动不提供时才退回扫 Annex-B 起始码。
        UINT32 cleanPoint = 0;
        const bool hasCleanPoint =
            SUCCEEDED(sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint));
        const bool isKey =
            hasCleanPoint ? (cleanPoint != 0) : IsKeyFrame(p, len, kind_);
        image.SetFrameType(isKey ? webrtc::VideoFrameType::kVideoFrameKey
                                 : webrtc::VideoFrameType::kVideoFrameDelta);
        statBytes_ += len;
        ++statFrames_;
        if (isKey) ++statKeys_;
        const int64_t nowMs = NowMs();
        if (statSinceMs_ == 0) statSinceMs_ = nowMs;
        if (statFrames_ % 30 == 0 && nowMs > statSinceMs_) {
            const uint32_t kbps = static_cast<uint32_t>(
                statBytes_ * 8 / (nowMs - statSinceMs_));
            LOGT(TAG, "%s 输出码率≈%u kbps 帧均=%u KB 关键帧=%llu/%llu", MfCodecName(kind_),
                 kbps, static_cast<uint32_t>(statBytes_ / statFrames_ / 1024),
                 static_cast<unsigned long long>(statKeys_),
                 static_cast<unsigned long long>(statFrames_));
            // 输入帧数 vs 实际喂进驱动的帧数：差得多说明编码吞吐跟不上，
            // 驱动队列长期满载，码控按低帧率算 bit/frame，输出码率自然偏低。
            LOGT(TAG,
                 "%s 喂帧统计 输入=%llu 喂入=%llu 丢弃=%llu RTP失配=%llu 在途=%d 待喂=%d",
                 MfCodecName(kind_),
                 static_cast<unsigned long long>(inputCount_),
                 static_cast<unsigned long long>(feedCount_),
                 static_cast<unsigned long long>(dropCount_),
                 static_cast<unsigned long long>(rtpMiss_),
                 static_cast<int>(rtpCount_),
                 static_cast<int>(pendingQ_.size()));
            inputCount_ = 0;
            rtpMiss_    = 0;
            feedCount_  = 0;
            dropCount_  = 0;
            statBytes_ = 0;
            statFrames_ = 0;
            statKeys_  = 0;
            statSinceMs_ = nowMs;
        }
        if (callback_) {
            webrtc::CodecSpecificInfo info;
            info.codecType = kind_ == MfCodecKind::kH265 ? webrtc::kVideoCodecH265
                                                        : webrtc::kVideoCodecH264;
            callback_->OnEncodedImage(image, &info);
            ++deliverCount_;
            // 编码端到端 = 采集分发 → 码流交给上层。打点用采集侧的 steady 时刻，
            // 不用帧自带的 timestamp_us（那是 webrtc 时钟基准，混着两套时钟的偏移）。
            if (bcUs > 0) {
                const int64_t endUs = NowUs();
                if (endUs >= bcUs) {
                    LatencyStats::Instance().Add(
                        "编码-端到端", static_cast<double>(endUs - bcUs));
                }
            }
            // 驱动内停留 = 喂进 MFT → 吐出码流。端到端扣掉「入口排队」后
            // 剩下的那段到底花在驱动里还是别处，看这个字段就能分清。
            if (feedWallUs > 0) {
                LatencyStats::Instance().Add(
                    "编码-驱动内",
                    static_cast<double>(NowUs() - feedWallUs));
            }
        }
    }
    buf->Unlock();
    buf->Release();
}
// ===========================================================================
// 硬件解码器
// ===========================================================================
class MfDecoder final : public webrtc::VideoDecoder {
public:
    explicit MfDecoder(MfCodecKind kind) : kind_(kind) {}
    ~MfDecoder() override { Release(); }

    bool Configure(const Settings& settings) override;
    int32_t Decode(const webrtc::EncodedImage& input, bool missing_frames,
                   int64_t render_time_ms) override;
    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) override {
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }
    int32_t Release() override;
    DecoderInfo GetDecoderInfo() const override;
    const char* ImplementationName() const override {
        return kind_ == MfCodecKind::kH265 ? "MF-H265-dec" : "MF-H264-dec";
    }

private:
    struct TsEntry {
        int64_t ts;
        uint32_t rtp;
        int64_t us;   // 该帧进入解码器的时刻（steady 微秒），用来量解码排队延迟
    };

    bool ConfigureTypes();
    bool UpdateOutputType();
    void ApplyLowLatency();
    HRESULT ReadOneOutput();
    void Deliver(IMFSample* sample);
    int32_t DrainSync();
    int32_t DrainAsync();
    void PushTs(int64_t ts, uint32_t rtp);
    uint32_t TakeTs(int64_t ts);
    uint32_t TakeOldestTs();
    uint32_t PopTo(int hit);

    MfCodecKind kind_;
    IMFTransform* mft_ = nullptr;
    IMFMediaEventGenerator* events_ = nullptr;
    webrtc::DecodedImageCallback* callback_ = nullptr;
    bool async_ = false;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::vector<uint8_t> nv12_;
    int64_t nextTs100ns_ = 0;
    TsEntry tsRing_[32] = {};
    int ringHead_ = 0;
    int ringCount_ = 0;
    uint32_t lastRtp_ = 0;
    // 配对成功那一帧的入队时刻，Deliver 里用 now - matchedUs_ 量解码排队。
    int64_t  matchedUs_ = 0;
    // 观测：同一时刻"已喂进去、还没吐出来"的帧数上限。
    // 这个数稳定在十几，说明解码器内部在缓冲（延迟就锁死在这个帧数上）。
    int      maxInFlight_ = 0;
    DWORD outFlags_  = 0;   // MFT_OUTPUT_STREAM_* 标志，决定输出样本由谁分配
    DWORD outCbSize_ = 0;   // 解码器要求我们提供的输出缓冲区大小
    bool  loggedOutFail_ = false;
    uint64_t decFrames_ = 0;
    uint64_t rtpMiss_   = 0;
};

bool MfDecoder::Configure(const Settings& /*settings*/) {
    Release();
    MfEnsureStarted();
    mft_ = ActivateMft(false, kind_, nullptr, true);
    if (!mft_) {
        LOGT(TAG, "%s 硬件解码器不可用", MfCodecName(kind_));
        return false;
    }

    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
        UINT32 isAsync = 0;
        attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        async_ = (isAsync != 0);
        if (async_) attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        // MF_LOW_LATENCY 与 CODECAPI_AVLowLatencyMode 是同一个 GUID。
        // 必须在 SetInputType 之前设：Microsoft H264 Video Decoder MFT
        // 默认按 H.264 DPB/重排窗口缓冲输出（实测稳定延迟 ~19 帧 ≈ 630ms），
        // 只有开了低延迟才变成"解一帧出一帧"。
        attrs->SetUINT32(kCodecApiLowLatency, TRUE);
        attrs->Release();
    }

    if (!ConfigureTypes()) {
        Release();
        return false;
    }
    ApplyLowLatency();
    if (async_ && FAILED(mft_->QueryInterface(IID_PPV_ARGS(&events_)))) {
        Release();
        return false;
    }

    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    nextTs100ns_ = 0;
    ringHead_ = 0;
    ringCount_ = 0;
    LOGT(TAG, "%s 硬件解码就绪 async=%d", MfCodecName(kind_),
         static_cast<int>(async_));
    return true;
}

int32_t MfDecoder::Release() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (events_) {
        events_->Release();
        events_ = nullptr;
    }
    async_ = false;
    width_ = height_ = 0;
    nv12_.clear();
    return WEBRTC_VIDEO_CODEC_OK;
}

bool MfDecoder::ConfigureTypes() {
    // 解码器此时还不知道分辨率（要知道得先解析码流），所以只设输入类型；
    // 输出类型等第一帧喂进去、驱动发 MF_E_TRANSFORM_STREAM_CHANGE 后再定。
    IMFMediaType* in = nullptr;
    if (FAILED(::MFCreateMediaType(&in))) return false;
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE,
                kind_ == MfCodecKind::kH265 ? kSubtypeHevc : kSubtypeH264);
    HRESULT hr = mft_->SetInputType(0, in, 0);
    in->Release();
    if (FAILED(hr)) {
        LOGT(TAG, "%s 解码器 SetInputType 失败 hr=0x%08x", MfCodecName(kind_),
             static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

bool MfDecoder::UpdateOutputType() {
    // 在可用输出类型里找 NV12（硬件解码器通常只提供 NV12）。
    for (DWORD i = 0; i < 16; ++i) {
        IMFMediaType* t = nullptr;
        if (FAILED(mft_->GetOutputAvailableType(0, i, &t)) || !t) return false;

        GUID sub = {};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        UINT32 w = 0, h = 0;
        ::MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
        if (IsEqualGUID(sub, kSubtypeNv12) && w > 0 && h > 0) {
            width_  = w;
            height_ = h;
            nv12_.resize(static_cast<size_t>(w) * h * 3 / 2);
            HRESULT hr = mft_->SetOutputType(0, t, 0);
            t->Release();
            if (FAILED(hr)) {
                LOGT(TAG, "%s 解码 SetOutputType 失败 hr=0x%08x",
                     MfCodecName(kind_), static_cast<unsigned>(hr));
                return false;
            }
            LOGT(TAG, "%s 解码输出 %ux%u", MfCodecName(kind_), w, h);
            return true;
        }
        t->Release();
    }
    return false;
}

// 低延迟解码：ICodecAPI 与 MFT 属性双管齐下。
// Microsoft H264 Video Decoder MFT 收到这个开关后不再按 DPB 深度预取输出，
// 延迟从"十几帧"降到"一帧"。驱动/解码器不支持时返回失败码，只记录不致命。
void MfDecoder::ApplyLowLatency() {
    ICodecAPI* api = nullptr;
    if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&api))) || !api) {
        LOGT(TAG, "%s 解码器不支持 ICodecAPI，低延迟开关跳过", MfCodecName(kind_));
        return;
    }
    VARIANT v;
    ::VariantInit(&v);
    v.vt      = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    const HRESULT hr = api->SetValue(&kCodecApiLowLatency, &v);
    api->Release();
    LOGT(TAG, "%s 解码低延迟 hr=0x%08x", MfCodecName(kind_),
         static_cast<unsigned>(hr));
}

int32_t MfDecoder::Decode(const webrtc::EncodedImage& input,
                          bool /*missing_frames*/, int64_t /*render_time_ms*/) {
    if (!mft_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if (!callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    if (!input.data() || input.size() == 0) return WEBRTC_VIDEO_CODEC_ERROR;

    IMFSample* sample = nullptr;
    if (FAILED(::MFCreateSample(&sample))) return WEBRTC_VIDEO_CODEC_ERROR;

    IMFMediaBuffer* buf = nullptr;
    const DWORD need = static_cast<DWORD>(input.size());
    if (FAILED(::MFCreateMemoryBuffer(need, &buf)) || !buf) {
        sample->Release();
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    BYTE* p = nullptr;
    DWORD maxLen = 0;
    if (FAILED(buf->Lock(&p, &maxLen, nullptr))) {
        buf->Release();
        sample->Release();
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    std::memcpy(p, input.data(), need);
    buf->Unlock();
    buf->SetCurrentLength(need);
    sample->AddBuffer(buf);
    buf->Release();

    const int64_t ts = nextTs100ns_;
    nextTs100ns_ += 333333;   // 100ns 单位，约 30fps
    sample->SetSampleTime(static_cast<LONGLONG>(ts));
    PushTs(ts, input.RtpTimestamp());

    const auto tIn0 = std::chrono::steady_clock::now();
    HRESULT hr = mft_->ProcessInput(0, sample, 0);
    LatencyStats::Instance().Add("解码-输入",
        std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - tIn0).count());
    if (hr == MF_E_NOTACCEPTING) {
        DrainAsync();
        hr = mft_->ProcessInput(0, sample, 0);
    }
    sample->Release();

    if (FAILED(hr)) {
        LOGT(TAG, "%s ProcessInput 失败 hr=0x%08x", MfCodecName(kind_),
             static_cast<unsigned>(hr));
        return WEBRTC_VIDEO_CODEC_ERROR;
    }
    const auto tOut0 = std::chrono::steady_clock::now();
    const int32_t r = async_ ? DrainAsync() : DrainSync();
    LatencyStats::Instance().Add("解码-输出",
        std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - tOut0).count());
    return r;
}

int32_t MfDecoder::DrainSync() {
    for (int guard = 0; guard < 8; ++guard) {
        if (ReadOneOutput() != S_OK) break;
    }
    return WEBRTC_VIDEO_CODEC_OK;
}

int32_t MfDecoder::DrainAsync() {
    if (!events_) return DrainSync();
    // 这里绝不能遇到 METransformNeedInput 就 break：
    // 异步解码器（系统自带的 Microsoft H264 Video Decoder MFT 就是）几乎
    // 每个周期都会先抛一个 NeedInput。事件是按序排队的，一旦在 NeedInput
    // 处提前跳出，排在它后面的 HaveOutput 就永远取不到——事件在队列里越积
    // 越多，出帧速率掉到 10fps 左右、jitter buffer 持续堆积、端到端延迟
    // 一路涨到几秒。正确做法是把这个事件消费掉继续往后找 HaveOutput。
    // guard 给到 32：卡顿之后一次调用要把积压的输出全部取干净（NO_WAIT 不阻塞）。
    for (int guard = 0; guard < 32; ++guard) {
        IMFMediaEvent* ev = nullptr;
        HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
        if (FAILED(hr) || !ev) break;

        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        ev->Release();

        if (type == METransformHaveOutput) {
            if (ReadOneOutput() != S_OK) break;
        }
        // METransformNeedInput / 其它事件：消费掉，继续往后取。
    }
    return WEBRTC_VIDEO_CODEC_OK;
}

HRESULT MfDecoder::ReadOneOutput() {
    // 同步 MFT（例如系统自带的 Microsoft H264 Video Decoder MFT）不会自己分配
    // 输出样本，必须由调用方按 MFT_OUTPUT_STREAM_INFO.cbSize 建好缓冲区再传进去；
    // 只有带 MFT_OUTPUT_STREAM_PROVIDES_SAMPLES 标志的 MFT 才允许 pSample 传空。
    if (outCbSize_ == 0) {
        MFT_OUTPUT_STREAM_INFO info = {};
        if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &info))) {
            outFlags_  = info.dwFlags;
            outCbSize_ = info.cbSize;
        }
        if (outCbSize_ == 0 && width_ && height_) {
            outCbSize_ = width_ * height_ * 3 / 2;
        }
    }

    MFT_OUTPUT_DATA_BUFFER odb = {};
    odb.dwStreamID = 0;

    IMFSample* ownSample = nullptr;
    if (!(outFlags_ & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) && outCbSize_ > 0) {
        IMFMediaBuffer* obuf = nullptr;
        if (SUCCEEDED(::MFCreateMemoryBuffer(outCbSize_, &obuf)) && obuf) {
            if (SUCCEEDED(::MFCreateSample(&ownSample)) && ownSample) {
                ownSample->AddBuffer(obuf);
            }
            obuf->Release();
        }
        if (!ownSample) return S_FALSE;
        odb.pSample = ownSample;
    }

    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);

    IMFSample* sample = odb.pSample;
    if (odb.pEvents) odb.pEvents->Release();

    // 两个"还没准备好"的返回码都要先补设输出类型，否则解码器会一直卡住：
    //   MF_E_TRANSFORM_STREAM_CHANGE —— 码流分辨率变了，要重设输出类型
    //   MF_E_TRANSFORM_TYPE_NOT_SET  —— 输入类型刚设好但输出类型还没设，
    //                                   同步软解 MFT 首次调用就走这里
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE || hr == MF_E_TRANSFORM_TYPE_NOT_SET) {
        if (sample) sample->Release();
        outCbSize_ = 0;   // 分辨率可能变了，输出缓冲区大小要重新问
        if (!UpdateOutputType()) return S_FALSE;
        return S_OK;      // 返回 S_OK 让外层循环立刻再取一次
    }
    if (hr != S_OK || !sample) {
        if (sample) sample->Release();
        if (hr != MF_E_TRANSFORM_NEED_MORE_INPUT && hr != MF_E_NO_MORE_TYPES &&
            !loggedOutFail_) {
            LOGT(TAG, "%s ProcessOutput 未出帧 hr=0x%08x status=%u",
                 MfCodecName(kind_), static_cast<unsigned>(hr),
                 static_cast<unsigned>(status));
            loggedOutFail_ = true;
        }
        return S_FALSE;
    }
    loggedOutFail_ = false;

    Deliver(sample);
    sample->Release();
    return S_OK;
}

void MfDecoder::PushTs(int64_t ts, uint32_t rtp) {
    tsRing_[ringHead_ % 32].ts  = ts;
    tsRing_[ringHead_ % 32].rtp = rtp;
    tsRing_[ringHead_ % 32].us  = NowUs();
    ++ringHead_;
    if (ringCount_ < 32) ++ringCount_;
    if (ringCount_ > maxInFlight_) maxInFlight_ = ringCount_;
}

uint32_t MfDecoder::TakeTs(int64_t ts) {
    const int start = ringHead_ - ringCount_;
    for (int i = 0; i < ringCount_; ++i) {
        const int idx = (start + i) % 32;
        if (tsRing_[idx].ts == ts) return PopTo(idx);
    }
    return TakeOldestTs();
}

uint32_t MfDecoder::TakeOldestTs() {
    if (ringCount_ <= 0) {
        matchedUs_ = 0;
        return lastRtp_;
    }
    ++rtpMiss_;
    return PopTo((ringHead_ - ringCount_) % 32);
}

uint32_t MfDecoder::PopTo(int hit) {
    const uint32_t v = tsRing_[hit].rtp;
    matchedUs_ = tsRing_[hit].us;
    const int start = ringHead_ - ringCount_;
    int removed = 0;
    for (int i = 0; i < ringCount_; ++i) {
        ++removed;
        if ((start + i) % 32 == hit) break;
    }
    ringCount_ -= removed;
    if (ringCount_ < 0) ringCount_ = 0;
    lastRtp_ = v;
    return v;
}

void MfDecoder::Deliver(IMFSample* sample) {
    if (width_ == 0 || height_ == 0) return;

    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return;

    BYTE* p   = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&p, &len, nullptr))) {
        buf->Release();
        return;
    }

    if (p && len >= nv12_.size()) {
        const auto tCv0 = std::chrono::steady_clock::now();
        webrtc::scoped_refptr<webrtc::I420Buffer> i420 =
            webrtc::I420Buffer::Create(static_cast<int>(width_),
                                       static_cast<int>(height_));
        Nv12ToI420(p, static_cast<int>(width_), static_cast<int>(height_),
                   i420.get());
        LatencyStats::Instance().Add("解码-转换",
            std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - tCv0).count());

        LONGLONG t = 0;
        const bool haveTs = SUCCEEDED(sample->GetSampleTime(&t));
        const uint32_t rtp = haveTs ? TakeTs(static_cast<int64_t>(t)) : TakeOldestTs();
        // 排队延迟 = 这一帧进入解码器 → 它真正被解出来交给上层的耗时。
        // 这一项和"解码-转换/输出"不同：那两项是解码本身的 CPU 开销（几毫秒），
        // 这一项才是帧在解码器内部"躺着等"的时间（硬件/软解 MFT 的预取深度）。
        if (matchedUs_ > 0) {
            LatencyStats::Instance().Add(
                "解码-排队", static_cast<double>(NowUs() - matchedUs_));
        }

        webrtc::VideoFrame frame = webrtc::VideoFrame::Builder()
                                       .set_video_frame_buffer(i420)
                                       .set_timestamp_rtp(rtp)
                                       .set_timestamp_us(t / 10)
                                       .set_rotation(webrtc::kVideoRotation_0)
                                       .build();
        if (callback_) callback_->Decoded(frame);
        ++decFrames_;
        if (decFrames_ % 30 == 0) {
            LOGT(TAG, "%s 解码出帧 时间戳失配=%llu 在途峰值=%d 帧",
                 MfCodecName(kind_),
                 static_cast<unsigned long long>(rtpMiss_), maxInFlight_);
            rtpMiss_    = 0;
            maxInFlight_ = 0;
        }
    }
    buf->Unlock();
    buf->Release();
}

webrtc::VideoDecoder::DecoderInfo MfDecoder::GetDecoderInfo() const {
    DecoderInfo info;
    info.implementation_name    = ImplementationName();
    info.is_hardware_accelerated = true;
    return info;
}

}  // namespace

std::unique_ptr<webrtc::VideoEncoder> MfCreateEncoder(MfCodecKind kind) {
    MfEnsureStarted();
    if (!MfProbeHardwareEncoder(kind)) return nullptr;
    return std::make_unique<MfEncoder>(kind);
}

std::unique_ptr<webrtc::VideoDecoder> MfCreateDecoder(MfCodecKind kind) {
    MfEnsureStarted();
    if (!MfProbeDecoder(kind)) return nullptr;
    return std::make_unique<MfDecoder>(kind);
}

}  // namespace vm::media
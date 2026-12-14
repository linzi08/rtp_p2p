#include "video_codec_select.h"

#include "mf_video_codec.h"
#include "../util/log.h"

#include <api/video/video_codec_type.h>
#include <api/video_codecs/video_decoder_factory_template.h>
#include <api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h>
#include <api/video_codecs/video_encoder_factory_template.h>
#include <api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h>
#include <modules/rtp_rtcp/source/create_video_rtp_depacketizer.h>

#include <cctype>

namespace vm::media {

namespace {

const char* TAG = "codec";

webrtc::SdpVideoFormat H264Format() {
    return webrtc::SdpVideoFormat(
        "H264", {{"profile-level-id", "42e01f"},
                 {"packetization-mode", "1"},
                 {"level-asymmetry-allowed", "1"}});
}

webrtc::SdpVideoFormat H265Format() {
    return webrtc::SdpVideoFormat("H265");
}

struct HwCaps {
    bool h265;
    bool h264;
};

// 预编译的 webrtc.lib 是否把 H265 编进了 RTP 层（源码里对应宏 RTC_ENABLE_H265）。
//
// 为什么必须探这个：只有 Media Foundation 的硬编硬解不代表能用 H265。
// RTP 打包/解包在 webrtc 源码里是条件编译的：
//   - rtp_format.cc              没宏 → H265 退化成通用打包器，发出去的不是 H265 RTP 格式；
//   - create_video_rtp_depacketizer.cc 没宏 → H265 分支直接 return nullptr；
//   - rtp_video_frame_assembler.cc     没宏 → 收侧组帧器拿着空 depacketizer。
// 实测后果：两端 SDP 协商成 35=H265，发送侧"发包"在涨，接收侧永远 0 收包，
// 且第一帧 H265 到达时进程直接 0xC0000005（空 depacketizer 解引用）崩溃。
//
// 探测方式：直接调库里的工厂函数。它返回 nullptr 就说明这个库不支持收 H265，
// 此时绝不能把 H265 宣告进 SDP。
bool RtpSupportsH265() {
    static const bool supported = [] {
        auto dep = webrtc::CreateVideoRtpDepacketizer(webrtc::kVideoCodecH265);
        return dep != nullptr;
    }();
    return supported;
}

const HwCaps& Caps() {
    static const HwCaps caps = [] {
        HwCaps c;
        const bool rtp265 = RtpSupportsH265();
        c.h265 = rtp265 && MfProbeHardwareEncoder(MfCodecKind::kH265) &&
                 MfProbeDecoder(MfCodecKind::kH265);
        c.h264 = MfProbeHardwareEncoder(MfCodecKind::kH264) &&
                 MfProbeDecoder(MfCodecKind::kH264);
        if (!rtp265) {
            LOGT(TAG, "webrtc.lib 未启用 H265 RTP（RTC_ENABLE_H265 未定义），"
                      "本端不宣告 H265，改用 H264/VP8");
        }
        return c;
    }();
    return caps;
}

}  // namespace

CodecPolicy ParseCodecPolicy(const std::string& text) {
    std::string t;
    for (char c : text) {
        t += static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    }
    if (t == "h265" || t == "hevc") return CodecPolicy::kH265;
    if (t == "h264" || t == "avc") return CodecPolicy::kH264;
    if (t == "vp8") return CodecPolicy::kVp8;
    return CodecPolicy::kAuto;
}

const char* CodecPolicyName(CodecPolicy policy) {
    switch (policy) {
        case CodecPolicy::kH265: return "h265";
        case CodecPolicy::kH264: return "h264";
        case CodecPolicy::kVp8:  return "vp8";
        default:                 return "auto";
    }
}

std::vector<webrtc::SdpVideoFormat> SupportedVideoFormats(CodecPolicy policy) {
    const HwCaps& hw = Caps();
    const bool want265 =
        policy == CodecPolicy::kAuto || policy == CodecPolicy::kH265;
    const bool want264 = policy == CodecPolicy::kAuto ||
                         policy == CodecPolicy::kH265 ||
                         policy == CodecPolicy::kH264;
    if (policy == CodecPolicy::kH265 && !hw.h265) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOGT(TAG, "策略=h265 但本端 H265 不可用（RTP 未编入或硬编硬解缺失），"
                      "回落 H264/VP8");
        }
    }
    std::vector<webrtc::SdpVideoFormat> out;
    if (want265 && hw.h265) out.push_back(H265Format());
    if (want264 && hw.h264) out.push_back(H264Format());
    out.push_back(webrtc::SdpVideoFormat("VP8"));
    return out;
}

std::vector<std::string> VideoCodecPreferenceNames(CodecPolicy policy) {
    std::vector<std::string> names;
    for (const auto& f : SupportedVideoFormats(policy)) names.push_back(f.name);
    return names;
}

namespace {

class SelectedEncoderFactory : public webrtc::VideoEncoderFactory {
public:
    explicit SelectedEncoderFactory(CodecPolicy policy)
        : formats_(SupportedVideoFormats(policy)) {}

    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        return formats_;
    }

    std::unique_ptr<webrtc::VideoEncoder> Create(
        const webrtc::Environment& env,
        const webrtc::SdpVideoFormat& format) override {
        if (format.name == "H265") {
            auto enc = MfCreateEncoder(MfCodecKind::kH265);
            if (!enc) LOGT(TAG, "H265 hardware encoder unavailable");
            return enc;
        }
        if (format.name == "H264") {
            auto enc = MfCreateEncoder(MfCodecKind::kH264);
            if (!enc) LOGT(TAG, "H264 hardware encoder unavailable");
            return enc;
        }
        if (format.name == "VP8") return vp8_.Create(env, format);
        LOGT(TAG, "unsupported encode format: %s", format.name.c_str());
        return nullptr;
    }

private:
    std::vector<webrtc::SdpVideoFormat> formats_;
    webrtc::VideoEncoderFactoryTemplate<webrtc::LibvpxVp8EncoderTemplateAdapter>
        vp8_;
};

}  // namespace

namespace {

class SelectedDecoderFactory : public webrtc::VideoDecoderFactory {
public:
    explicit SelectedDecoderFactory(CodecPolicy policy)
        : formats_(SupportedVideoFormats(policy)) {}

    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        return formats_;
    }

    std::unique_ptr<webrtc::VideoDecoder> Create(
        const webrtc::Environment& env,
        const webrtc::SdpVideoFormat& format) override {
        if (format.name == "H265") {
            auto dec = MfCreateDecoder(MfCodecKind::kH265);
            if (!dec) LOGT(TAG, "H265 hardware decoder unavailable");
            return dec;
        }
        if (format.name == "H264") {
            auto dec = MfCreateDecoder(MfCodecKind::kH264);
            if (!dec) LOGT(TAG, "H264 hardware decoder unavailable");
            return dec;
        }
        if (format.name == "VP8") return vp8_.Create(env, format);
        LOGT(TAG, "unsupported decode format: %s", format.name.c_str());
        return nullptr;
    }

private:
    std::vector<webrtc::SdpVideoFormat> formats_;
    webrtc::VideoDecoderFactoryTemplate<webrtc::LibvpxVp8DecoderTemplateAdapter>
        vp8_;
};

}  // namespace

std::unique_ptr<webrtc::VideoEncoderFactory> CreateEncoderFactory(
    CodecPolicy policy) {
    return std::make_unique<SelectedEncoderFactory>(policy);
}

std::unique_ptr<webrtc::VideoDecoderFactory> CreateDecoderFactory(
    CodecPolicy policy) {
    return std::make_unique<SelectedDecoderFactory>(policy);
}

std::string DescribeCodecPlan(CodecPolicy policy) {
    const HwCaps& hw = Caps();
    std::string s = "policy=";
    s += CodecPolicyName(policy);
    s += " hw(H265=";
    s += hw.h265 ? "yes" : "no";
    s += " H264=";
    s += hw.h264 ? "yes" : "no";
    s += ") order=";
    const auto fmts = SupportedVideoFormats(policy);
    for (size_t i = 0; i < fmts.size(); ++i) {
        if (i) s += " > ";
        s += fmts[i].name;
    }
    return s;
}

}  // namespace vm::media
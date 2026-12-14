// =============================================================================
// 视频编码器选择：策略层 + 能力层 + 执行层
// =============================================================================
#pragma once

#include <api/video_codecs/sdp_video_format.h>
#include <api/video_codecs/video_decoder_factory.h>
#include <api/video_codecs/video_encoder_factory.h>

#include <memory>
#include <string>
#include <vector>

namespace vm::media {

enum class CodecPolicy {
    kAuto,
    kH265,
    kH264,
    kVp8,
};

CodecPolicy ParseCodecPolicy(const std::string& text);
const char* CodecPolicyName(CodecPolicy policy);

std::vector<std::string> VideoCodecPreferenceNames(CodecPolicy policy);
std::vector<webrtc::SdpVideoFormat> SupportedVideoFormats(CodecPolicy policy);

std::unique_ptr<webrtc::VideoEncoderFactory> CreateEncoderFactory(CodecPolicy policy);
std::unique_ptr<webrtc::VideoDecoderFactory> CreateDecoderFactory(CodecPolicy policy);

std::string DescribeCodecPlan(CodecPolicy policy);

}  // namespace vm::media

#include "camera_capturer.h"

#include <chrono>

#include "../util/latency_stats.h"
#include "../util/log.h"

#include <api/video/i420_buffer.h>
#include <libyuv.h>

namespace vm::media {

static const char* TAG = "camera";

// VCM 帧回调（采集线程）→ 经济模式降档 → 分发给轨道
void CameraCapturer::OnFrame(const webrtc::VideoFrame& frame) {
    // 采集回调耗时：含经济模式的 I420Scale + 分发到所有 sink。
    // 注意这测不到"摄像头曝光 -> 回调"的硬件延迟，那部分在驱动里。
    const auto t0 = std::chrono::steady_clock::now();
    if (!source_) return;

    // —— 经济模式（共享屏幕时）：30→10fps + 分辨率减半 ——
    if (economy_) {
        // 帧率节流：每 3 帧发 1 帧（30fps 摄像头 → 10fps）
        if (++econSeq_ % 3 != 1) return;
    }

    webrtc::VideoFrame out = frame;
    if (economy_) {
        auto buf = frame.video_frame_buffer();
        if (buf && buf->type() == webrtc::VideoFrameBuffer::Type::kI420) {
            int w = buf->width() / 2 & ~1, h = buf->height() / 2 & ~1;
            if (w >= 160 && h >= 120) {
                auto scaled = webrtc::I420Buffer::Create(w, h);
                const auto* src = buf->GetI420();
                libyuv::I420Scale(src->DataY(), src->StrideY(), src->DataU(), src->StrideU(),
                                  src->DataV(), src->StrideV(), buf->width(), buf->height(),
                                  scaled->MutableDataY(), scaled->StrideY(),
                                  scaled->MutableDataU(), scaled->StrideU(),
                                  scaled->MutableDataV(), scaled->StrideV(), w, h,
                                  libyuv::kFilterBox);
                out = webrtc::VideoFrame::Builder()
                          .set_video_frame_buffer(scaled)
                          .set_timestamp_us(frame.timestamp_us())
                          .set_rtp_timestamp(frame.rtp_timestamp())
                          .set_rotation(frame.rotation())
                          .build();
            }
        }
    }

    {
        static int n = 0;
        auto buf = out.video_frame_buffer();
        if (n == 0) {
            LOGT(TAG, "[采集] 首帧实际分辨率=%dx%d 格式=%d（这就是硬件给的真实能力）",
                 buf->width(), buf->height(), (int)buf->type());
        }
        if (n++ % 90 == 0) {
            LOGT(TAG, "[采集] 帧格式=%d 尺寸=%dx%d 经济=%d", (int)buf->type(),
                 buf->width(), buf->height(), (int)economy_);
        }
    }
    source_->Broadcast(out);
    LatencyStats::Instance().Add(
        "采集-回调",
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0)
            .count());
}

std::vector<std::string> CameraCapturer::EnumDevices() {
    std::vector<std::string> names;
    // m140：VideoCaptureFactory 直接在 webrtc 命名空间（无 videocapturemodule 前缀）
    std::unique_ptr<webrtc::VideoCaptureModule::DeviceInfo> info(
        webrtc::VideoCaptureFactory::CreateDeviceInfo());
    if (!info) return names;

    uint32_t n = info->NumberOfDevices();
    for (uint32_t i = 0; i < n; ++i) {
        char name[256] = {0}, guid[256] = {0};
        if (info->GetDeviceName(i, name, sizeof(name), guid, sizeof(guid)) == 0) {
            names.push_back(name);
        }
    }
    return names;
}

bool CameraCapturer::Start(int index, webrtc::scoped_refptr<LocalVideoSource> source) {
    Stop();
    source_ = source;

    std::unique_ptr<webrtc::VideoCaptureModule::DeviceInfo> info(
        webrtc::VideoCaptureFactory::CreateDeviceInfo());
    if (!info) {
        LOGT(TAG, "摄像头枚举失败：VCM/DirectShow 后端不可用");
        return false;
    }

    // 先把设备数量打出来：排查"为什么回落彩条"时第一眼看这里
    const int count = (int)info->NumberOfDevices();
    if (count <= 0) {
        LOGT(TAG, "未找到任何摄像头设备（--pattern 用合成源，--no-video 关视频）");
        return false;
    }

    // index < 0 表示"自动"：取第 0 个。
    // 注意 GetDeviceName 的序号参数是 uint32_t，传 -1 会变成 0xFFFFFFFF，
    // 结果是 name/guid 全为空串、Create("") 失败，而且报错里连设备名都没有。
    if (index < 0) {
        index = 0;
        LOGT(TAG, "未指定 --camera，自动选择第 0 个摄像头");
    }
    if (index >= count) {
        LOGT(TAG, "摄像头序号 %d 越界（本机共 %d 个）", index, count);
        return false;
    }

    char name[256] = {0}, guid[256] = {0};
    if (info->GetDeviceName(index, name, sizeof(name), guid, sizeof(guid)) != 0 ||
        !guid[0]) {
        LOGT(TAG, "读取摄像头 %d 的设备信息失败", index);
        return false;
    }
    LOGT(TAG, "选择摄像头 %d/%d: %s", index, count, name);

    // Create(deviceUniqueId)：DirectShow 后端按唯一 id 打开
    module_ = webrtc::VideoCaptureFactory::Create(guid);
    if (!module_) {
        LOGT(TAG,
             "打开摄像头失败: %s（设备可能被别的程序独占；同机双开第二个进程请用 --pattern）",
             name);
        return false;
    }

    module_->RegisterCaptureDataCallback(this);

    // 打印设备支持的全部能力，并据此得出"能不能真的给 1080p"的结论。
    int maxW = 0, maxH = 0, maxFps = 0;
    {
        const int ncap = info->NumberOfCapabilities(guid);
        for (int i = 0; i < ncap; ++i) {
            webrtc::VideoCaptureCapability c;
            if (info->GetCapability(guid, i, c) != 0) continue;
            LOGT(TAG, "[能力] %dx%d@%d fps 格式=%d", c.width, c.height, c.maxFPS,
                 (int)c.videoType);
            if (c.width > maxW) { maxW = c.width; maxH = c.height; maxFps = c.maxFPS; }
        }
    }

    // 请求能力：1080p@30（DirectShow 协商最接近的能力；不支持时驱动给最近档位）
    webrtc::VideoCaptureCapability cap;
    cap.width     = reqW_;
    cap.height    = reqH_;
    cap.maxFPS    = 30;
    cap.videoType = webrtc::VideoType::kI420;
    cap.interlaced = false;

    // 结论直接由上面的能力列表得出：驱动根本没有 1920x1080 档位时，
    // 请求 1080p 会被悄悄降级到最接近的档位，所以这里明确打印真实上限。
    if (maxW > 0) {
        if (maxW < 1920 || maxH < 1080) {
            LOGT(TAG,
                 "设备不支持 1920x1080：硬件最高只有 %dx%d@%d，按真实能力采集",
                 maxW, maxH, maxFps);
        } else {
            LOGT(TAG, "设备支持 1920x1080，按 1080p@%d 采集", maxFps);
        }
    }

    if (module_->StartCapture(cap) != 0) {
        LOGT(TAG, "启动采集失败: %s（设备可能被其他程序独占，或驱动不支持 1920x1080@30）", name);
        Stop();
        return false;
    }

    LOGT(TAG, "摄像头采集已启动: %s（请求 1920x1080@30，实际分辨率见首帧日志）", name);
    return true;
}

void CameraCapturer::Stop() {
    if (module_) {
        module_->StopCapture();
        module_->DeRegisterCaptureDataCallback();
        module_ = nullptr;
    }
    source_ = nullptr;
}

}  // namespace vm::media
// =============================================================================
// 合成图案视频源（--pattern / 无摄像头时的兜底）
//  - 640x360@30 I420 彩条 + 毫秒时钟烧录在画面中
//  - 【联调利器】对端窗口里的时钟与本地系统时钟之差 ≈ 端到端延迟，截图即测
//  - 纯 CPU 合成，虚拟机可跑通全链路（信令→编码→SFU→解码→渲染）
// =============================================================================
#pragma once

#include <atomic>
#include <string>
#include <thread>

#include "local_video_source.h"

namespace vm::media {

class PatternSource {
public:
    ~PatternSource() { Stop(); }

    bool Start(webrtc::scoped_refptr<LocalVideoSource> source);
    void Stop();

    // 经济模式（共享屏幕时自动降档）：30→10fps + 分辨率减半
    void SetEconomy(bool on) { economy_ = on; }

    // 噪声模式：在彩条上叠一层逐行噪声。
    // 彩条大面积平坦，编码器几乎不用干活（几毫秒压完），
    // 用它测出的编码/延迟完全不代表真实摄像头画面。
    // 打开后每帧宏块内容都在变，编码开销接近实拍，适合做延迟基准。
    void SetNoise(bool on) { noise_ = on; }

    // 输出分辨率（--size 传入），默认 1920x1080
    void SetSize(int w, int h) { reqW_ = w; reqH_ = h; }

private:
    void Run();

    std::thread                           thread_;
    std::atomic<bool>                     running_{false};
    std::atomic<bool>                     economy_{false};
    std::atomic<bool>                     noise_{false};
    std::atomic<int>                      reqW_{1920};
    std::atomic<int>                      reqH_{1080};
    webrtc::scoped_refptr<LocalVideoSource> source_;
};

}  // namespace vm::media
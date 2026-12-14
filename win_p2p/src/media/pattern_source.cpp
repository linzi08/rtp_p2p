#include "pattern_source.h"

#include "../util/log.h"
#include "../util/latency_stats.h"

#include <api/video/i420_buffer.h>
#include <chrono>
#include <cmath>

namespace vm::media {

static const char* TAG = "pattern";

// ---------------------------------------------------------------------------
// 5x7 点阵字库（0-9 与 ':' '.'）—— 烧录毫秒时钟用，避免拉字体库
// ---------------------------------------------------------------------------
static const uint8_t kFont[12][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},  // 2
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},  // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
    {0x00, 0x00, 0x08, 0x00, 0x08, 0x00, 0x00},  // :
    {0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x00},  // .
};

static void DrawChar(webrtc::scoped_refptr<webrtc::I420Buffer> buf, char c, int x0, int y0,
                     int scale) {
    int idx = -1;
    if (c >= '0' && c <= '9') idx = c - '0';
    else if (c == ':') idx = 10;
    else if (c == '.') idx = 11;
    if (idx < 0) return;
    const int w = buf->width(), h = buf->height();
    uint8_t* y = buf->MutableDataY();
    for (int r = 0; r < 7; ++r) {
        uint8_t bits = kFont[idx][r];
        for (int col = 0; col < 5; ++col) {
            if (!(bits & (1 << (4 - col)))) continue;
            for (int sy = 0; sy < scale; ++sy)
                for (int sx = 0; sx < scale; ++sx) {
                    int px = x0 + col * scale + sx, py = y0 + r * scale + sy;
                    if (px < 0 || px >= w || py < 0 || py >= h) continue;
                    y[py * buf->StrideY() + px] = 235;  // 白（Y 分量，高亮即可）
                }
        }
    }
}

bool PatternSource::Start(webrtc::scoped_refptr<LocalVideoSource> source) {
    Stop();
    source_ = source;
    running_ = true;
    thread_  = std::thread([this] { Run(); });
    LOGT(TAG, "合成图案源已启动 (%dx%d@30, 含毫秒时钟可测端到端延迟)", reqW_.load(), reqH_.load());
    return true;
}

void PatternSource::Stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    source_ = nullptr;
}

void PatternSource::Run() {
    int frame = 0;
    int econSeq = 0;
    auto next = std::chrono::steady_clock::now();

    // 行模板优化：彩条是竖向的，每行内容相同 → 每帧只算一行 Y/UV，再逐行 memcpy
    // （1080p 逐像素双重循环 ≈ 4-6ms/帧，行填充 <0.5ms）
#include <vector>
    std::vector<uint8_t> rowY(4096), rowU(2048), rowV(2048);
    // 2 倍长：逐行错位时直接用指针偏移，避免内层循环里做取模（1080p 取模会吃掉几十毫秒）
    std::vector<int8_t>  noiseRow(8192, 0);

    while (running_.load()) {
        // 30fps 固定节拍（对齐系统时钟，避免累计漂移）
        next += std::chrono::milliseconds(33);
        std::this_thread::sleep_until(next);

        // —— 经济模式（共享屏幕时）：30→10fps + 分辨率减半（1080p→540p）——
        bool economy = economy_.load();
        if (economy && ++econSeq % 3 != 1) continue;
        const int reqW = reqW_.load(), reqH = reqH_.load();
        int W = economy ? reqW / 2 : reqW, H = economy ? reqH / 2 : reqH;

        const auto tGen0 = std::chrono::steady_clock::now();
        auto buf = webrtc::I420Buffer::Create(W, H);

        // —— 彩条行模板（8 竖条，亮度渐变 + 缓慢滚动）——
        int shift = (frame / 3) % 160;
        for (int c = 0; c < W; ++c) {
            int bar    = ((c + shift) * 8 / W) % 8;
            rowY[c]    = (uint8_t)(40 + bar * 25);
        }
        for (int c = 0; c < W / 2; ++c) {
            int bar    = ((c * 2 + shift) * 8 / W) % 8;
            rowU[c]    = (uint8_t)(60 + bar * 8);
            rowV[c]    = (uint8_t)(180 - bar * 8);
        }
        // 噪声模式：每帧重新生成一行伪随机噪声，逐行错位叠加。
        // 目的是让编码器每帧都要重编全部宏块，编码耗时接近摄像头实拍。
        const bool useNoise = noise_.load();
        if (useNoise) {
            static uint32_t seed = 12345u;
            for (int c = 0; c < W; ++c) {
                seed = seed * 1103515245u + 12345u;
                const int8_t v = (int8_t)((int)((seed >> 16) & 0x1Fu) - 16);
                noiseRow[c]     = v;
                noiseRow[c + W] = v;  // 后半段镜像，便于无取模地错位叠加
            }
        }

        uint8_t* y = buf->MutableDataY();
        uint8_t* u = buf->MutableDataU();
        uint8_t* v = buf->MutableDataV();
        for (int r = 0; r < H; ++r) {
            uint8_t* dst = y + (size_t)r * buf->StrideY();
            if (!useNoise) {
                memcpy(dst, rowY.data(), W);
                continue;
            }
            const int off = (r * 37) % W;
            const int8_t* nrow = noiseRow.data() + off;
            for (int c = 0; c < W; ++c) {
                const int val = (int)rowY[c] + (int)nrow[c];
                dst[c]        = (uint8_t)(val < 0 ? 0 : (val > 255 ? 255 : val));
            }
        }
        for (int r = 0; r < H / 2; ++r) {
            memcpy(u + (size_t)r * buf->StrideU(), rowU.data(), W / 2);
            memcpy(v + (size_t)r * buf->StrideV(), rowV.data(), W / 2);
        }

        // —— 毫秒时钟烧录（对端画面与本地时钟差 ≈ 端到端延迟；1080p 下 scale 12）——
        auto  nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
        int   secs = (int)(nowMs / 1000), ms = (int)(nowMs % 1000);
        char  text[32];
        snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d", (secs / 3600) % 24, (secs / 60) % 60,
                 secs % 60, ms);
        int x = 120, ty = 180, sc = 12;
        for (char* p = text; *p; ++p) {
            DrawChar(buf, *p, x, ty, sc);
            x += (5 + 1) * sc;
        }
        // 帧号（判断是否卡顿/丢帧）
        char fr[16];
        snprintf(fr, sizeof(fr), "%d", frame);
        x = 120;
        for (char* p = fr; *p; ++p) {
            DrawChar(buf, *p, x, 360, 6);
            x += (5 + 1) * 6;
        }

        auto vf = webrtc::VideoFrame::Builder()
                      .set_video_frame_buffer(buf)
                      .set_timestamp_us(std::chrono::duration_cast<std::chrono::microseconds>(
                                            std::chrono::system_clock::now().time_since_epoch())
                                            .count())
                      .build();
        {
            const double genUs = std::chrono::duration<double, std::micro>(
                                     std::chrono::steady_clock::now() - tGen0).count();
            LatencyStats::Instance().Add("采集-生成", genUs);
        }
        const auto tBc0 = std::chrono::steady_clock::now();
        source_->Broadcast(vf);
        LatencyStats::Instance().Add(
            "采集-分发",
            std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - tBc0).count());
        ++frame;
    }
}

}  // namespace vm::media
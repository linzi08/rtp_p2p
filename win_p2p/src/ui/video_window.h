// =============================================================================
// 视频窗口（Win32 + GDI）：远端视频全窗显示 + 本地预览右下角小窗 + 状态栏
//
// 为什么用 GDI 而不是 video_meeting 的 D3D11 渲染器：
//   demo 追求"零额外依赖、一次编译就能跑"。GDI StretchDIBits 足够显示 I420 转
//   ARGB 的帧，省掉 D3D11 交换链/着色器/纹理上传一整套代码。
//   代价：4K 帧 CPU 拷贝较贵；正式产品应换 D3D11（video_meeting 已有实现可参考）。
//
// 线程模型：OnFrame 在 webrtc 采集/解码线程 → 转 ARGB 存缓冲 → PostMessage；
// 绘制只在 UI 线程的 WM_PAINT 里做（GDI 句柄不跨线程）。
// =============================================================================
#pragma once

#include <api/video/video_frame.h>
#include <api/video/video_sink_interface.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

namespace vm::ui {

constexpr UINT WM_APP_FRAME  = WM_APP + 1;
constexpr UINT WM_APP_STATUS = WM_APP + 2;

// 单路视频帧接收 + GDI 绘制
class FrameSink : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
public:
    void OnFrame(const webrtc::VideoFrame& frame) override;

    void Attach(HWND hwnd) { hwnd_ = hwnd; }
    void SetTag(const char* tag) { tag_ = tag; }
    // 端到端延迟只在远端帧上统计：本地预览帧不跨网络，没有端到端语义
    void SetMeasureE2E(bool on) { measureE2e_ = on; }
    void ResetPending() { pending_ = false; }
    bool HasFrame();
    // 当前画面分辨率：窗口据此把自己调整到 1:1，不做任何缩放
    void GetSize(int* w, int* h);
    void Draw(HDC hdc, const RECT& dst);

    // 取出并清零最近一帧的到达时刻 / 帧自带时间戳（微秒）。
    // 返回 0 表示自上次取走之后没有新帧——避免同一帧被重复统计，
    // 否则窗口静止时排队延迟会被累加成一个巨大的假值。
    int64_t ConsumeArriveUs()  { return arriveUs_.exchange(0); }
    int64_t ConsumeFrameTsUs() { return frameTsUs_.exchange(0); }

private:
    // 一帧 ARGB 由 shared_ptr 持有：生产者（采集/解码线程）只写自己独占的那块，
    // 绘制线程取一份快照后就在锁外做 GDI 贴图。
    // 之前是"持锁 StretchDIBits"——HALFTONE 缩放一次要 40ms+，
    // 解码线程在 OnFrame 里等这把锁，等于被 UI 拖住了 40ms，这是延迟的最大来源之一。
    struct FrameData {
        std::vector<unsigned char> argb;
        int                        w = 0;
        int                        h = 0;
    };

    HWND                                    hwnd_ = nullptr;
    std::mutex                              m_;
    std::shared_ptr<FrameData>              front_;  // 锁内读写：当前可绘制帧
    std::vector<std::shared_ptr<FrameData>> pool_;   // 生产者复用池（锁内挑选）
    std::atomic<bool>                       pending_{false};
    std::atomic<int>            frames_{0};
    const char*                 tag_ = "video";
    std::atomic<int64_t>        arriveUs_{0};   // steady_clock：帧到达渲染层的时刻
    std::atomic<int64_t>        frameTsUs_{0};  // 帧自带 timestamp_us（system_clock）
    bool                        measureE2e_ = false;
};

class VideoWindow {
public:
    ~VideoWindow() { Destroy(); }

    bool Create(const std::wstring& title, int width, int height);
    void Destroy();

    // 阻塞式消息循环（窗口关闭后返回）
    void Run();

    // 任意线程可调用
    void SetStatus(const std::string& utf8);

    FrameSink* remoteSink() { return &remote_; }
    FrameSink* localSink() { return &local_; }
    HWND       hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void OnPaint();
    // 首帧到达后，把窗口调整成与画面 1:1（只做一次，不改画面本身）
    void AutoFitToFrame();

    // 双缓冲：整帧先画到内存位图，最后一次 BitBlt 上屏。
    // GDI 直接画窗口 DC 时，"清背景"和"贴画面"是两次独立 blit，
    // 30~60fps 重绘下中间那一瞬会露出背景色，肉眼就是一闪一闪。
    void EnsureBackBuffer(HDC hdc, int w, int h);
    void ReleaseBackBuffer();

    HWND          hwnd_ = nullptr;
    FrameSink     remote_;
    FrameSink     local_;
    HFONT         font_ = nullptr;
    HBRUSH        bgBrush_ = nullptr;
    // 首帧到达后按画面分辨率把窗口调整成 1:1（只做一次，之后尊重用户拖拽）
    bool          autoFit_ = true;
    std::mutex    statusM_;
    std::wstring  status_;

    HDC           memDc_  = nullptr;
    HBITMAP       memBmp_ = nullptr;
    HBITMAP       memOld_ = nullptr;
    int           memW_   = 0;
    int           memH_   = 0;
};

}  // namespace vm::ui
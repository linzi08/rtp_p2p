#include "video_window.h"

#include <libyuv.h>

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "../util/latency_stats.h"
#include "../util/log.h"

namespace vm::ui {

// ---------------------------------------------------------------------------
// FrameSink
// ---------------------------------------------------------------------------
void FrameSink::OnFrame(const webrtc::VideoFrame& frame) {
    // 帧到达渲染层的时刻（steady_clock）：排队延迟从这一刻算起
    arriveUs_.store(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
    // 端到端只用远端帧：timestamp_us 是发送端采集时刻，
    // 同机双开时两端共享同一个 system_clock，相减就是真实端到端延迟。
    if (measureE2e_) frameTsUs_.store(frame.timestamp_us());

    const auto tConv0 = std::chrono::steady_clock::now();
    auto i420 = frame.video_frame_buffer()->ToI420();
    if (!i420) return;
    // 显示尺寸取 VideoFrame 的可见宽高，而不是解码缓冲的宽高：
    // H.264 的 1080 高度在 I420 缓冲里按 16 对齐成 1088，
    // 用缓冲高度会多出 8 行填充，窗口也会被撑成 1920x1088。
    const int w = frame.width();
    const int h = frame.height();
    if (w <= 0 || h <= 0 || w > i420->width() || h > i420->height()) return;

    // 取一块当前没人持有的缓冲（绘制线程正在用的那块 use_count>1，跳过）。
    // 这样 I420->ARGB 完全在采集/解码线程上完成，不必和 UI 线程抢锁。
    std::shared_ptr<FrameData> dst;
    {
        std::lock_guard<std::mutex> lock(m_);
        for (auto& b : pool_) {
            if (b.use_count() == 1) { dst = b; break; }
        }
        if (!dst) {
            dst = std::make_shared<FrameData>();
            pool_.push_back(dst);
        }
    }
    dst->argb.resize((size_t)w * h * 4);
    libyuv::I420ToARGB(i420->DataY(), i420->StrideY(),
                       i420->DataU(), i420->StrideU(),
                       i420->DataV(), i420->StrideV(),
                       dst->argb.data(), w * 4, w, h);
    dst->w = w;
    dst->h = h;
    {
        // 只在这一瞬间持锁：把新帧挂成 front_，绘制线程下次取到的就是它
        std::lock_guard<std::mutex> lock(m_);
        front_ = dst;
    }
    // I420 -> ARGB 是整幅全分辨率的 CPU 转换（1080p 约 3~6ms），
    // 它在解码线程上，会直接推迟下一帧的处理。
    LatencyStats::Instance().Add(
        "渲染-转换",
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - tConv0)
            .count());

    if (++frames_ % 300 == 0) {
        LOGT("ui", "%s 帧 #%d (%dx%d)", tag_, frames_.load(), w, h);
    }

    // 合并通知：UI 还没画完上一帧时不重复投递，避免消息堆积
    if (!pending_.exchange(true) && hwnd_) {
        ::PostMessage(hwnd_, WM_APP_FRAME, 0, 0);
    }
}

bool FrameSink::HasFrame() {
    std::lock_guard<std::mutex> lock(m_);
    return front_ && front_->w > 0 && front_->h > 0;
}

void FrameSink::GetSize(int* w, int* h) {
    std::lock_guard<std::mutex> lock(m_);
    *w = front_ ? front_->w : 0;
    *h = front_ ? front_->h : 0;
}

void FrameSink::Draw(HDC hdc, const RECT& dst) {
    // 只取一份快照就释放锁。GDI 贴图（HALFTONE 缩放）单次可达几十毫秒，
    // 持锁期间解码线程会卡在 OnFrame 里等锁，等于把 UI 的开销算进了网络延迟。
    std::shared_ptr<FrameData> f;
    {
        std::lock_guard<std::mutex> lock(m_);
        f = front_;
    }
    if (!f || f->w <= 0 || f->h <= 0 || f->argb.empty()) return;

    const auto tDraw0 = std::chrono::steady_clock::now();

    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = f->w;
    bi.bmiHeader.biHeight      = -f->h;  // 负值 = 自上而下
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    const int dw = dst.right - dst.left;
    const int dh = dst.bottom - dst.top;
    // 默认用 COLORONCOLOR（丢行/复制行），VM_STRETCH=halftone 可切回高质量抖动缩放。
    // 实测 1080p 铺满 1280x720 窗口：HALFTONE ≈150ms/次，COLORONCOLOR ≈3ms/次。
    // HALFTONE 的误差扩散是逐像素抖动，代价与目标像素数成正比，是 UI 线程最大的开销。
    static const bool fastStretch = [] {
        const char* v = std::getenv("VM_STRETCH");
        return !(v && std::strcmp(v, "halftone") == 0);
    }();

    if (dw == f->w && dh == f->h) {
        // 尺寸一致时不需要缩放：SetDIBitsToDevice 是 1:1 拷贝，
        // 比 StretchDIBits+HALFTONE 快一个数量级（HALFTONE 要做误差扩散抖动）。
        SetDIBitsToDevice(hdc, dst.left, dst.top, f->w, f->h, 0, 0, 0, f->h,
                          f->argb.data(), &bi, DIB_RGB_COLORS);
    } else {
        if (fastStretch) {
            SetStretchBltMode(hdc, COLORONCOLOR);
        } else {
            SetStretchBltMode(hdc, HALFTONE);
            SetBrushOrgEx(hdc, 0, 0, nullptr);
        }
        StretchDIBits(hdc,
                      dst.left, dst.top, dw, dh,
                      0, 0, f->w, f->h,
                      f->argb.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
    }

    // 贴图耗时：HALFTONE 缩放是纯 CPU 工作，
    // 1080p 缩到小窗口时窗口尺寸越大越慢，是"看着卡"的常见来源。
    const std::string stage = std::string("渲染-贴图-") + tag_;
    LatencyStats::Instance().Add(
        stage.c_str(),
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - tDraw0)
            .count());
}

// ---------------------------------------------------------------------------
// VideoWindow
// ---------------------------------------------------------------------------
// 同机多开时所有实例的初始位置都是 CW_USEDEFAULT，会严丝合缝地叠在一起。
// 这里只负责"摆位置"，绝不改尺寸：窗口大小由画面分辨率决定（见 OnPaint 的
// autoFit），任何情况下都不允许为了塞进屏幕而缩小画面。
static void PlaceMultiInstance(HWND self) {
    RECT work{};
    if (!::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return;

    RECT selfRc{};
    if (!::GetWindowRect(self, &selfRc)) return;
    const int w = selfRc.right - selfRc.left;
    const int h = selfRc.bottom - selfRc.top;

    HWND wins[8];
    int n = 0, idx = -1;
    HWND other = nullptr;
    while (n < 8 &&
           (other = ::FindWindowExW(nullptr, other, L"WinP2PVideoWindow", nullptr)) != nullptr) {
        if (other == self) idx = n;
        wins[n++] = other;
    }
    if (n <= 1 || idx < 0) return;

    const int workW = work.right - work.left;
    const int gap   = 8;
    int x = work.left, y = work.top;
    if ((n * (w + gap)) <= workW) {
        // 屏幕放得下：真正的并排，每路保持完整尺寸
        x = work.left + idx * (w + gap);
    } else {
        // 放不下（例如两块 1080p 窗口放在 1080p 屏幕上）：级联错开，
        // 尺寸仍然不动，用户自己拖动即可。
        x = work.left + idx * 48;
        y = work.top + idx * 48;
    }
    ::SetWindowPos(self, nullptr, x, y, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void VideoWindow::AutoFitToFrame() {
    if (!autoFit_ || !remote_.HasFrame()) return;
    int vw = 0, vh = 0;
    remote_.GetSize(&vw, &vh);
    if (vw <= 0 || vh <= 0) return;
    autoFit_ = false;

    RECT cur{};
    ::GetClientRect(hwnd_, &cur);
    if ((cur.right - cur.left) == vw && (cur.bottom - cur.top) == vh) return;

    RECT wr{};
    ::GetWindowRect(hwnd_, &wr);
    RECT adj{0, 0, vw, vh};
    ::AdjustWindowRect(&adj, WS_OVERLAPPEDWINDOW, FALSE);
    ::SetWindowPos(hwnd_, nullptr, wr.left, wr.top,
                   adj.right - adj.left, adj.bottom - adj.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    LOGT("ui", "窗口按画面真实分辨率调整为 %dx%d（1:1 显示，不做缩放）", vw, vh);
}

bool VideoWindow::Create(const std::wstring& title, int width, int height) {
    HINSTANCE inst = ::GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = &VideoWindow::WndProc;
    wc.hInstance     = inst;
    wc.hCursor       = ::LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)::GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"WinP2PVideoWindow";
    if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    hwnd_ = ::CreateWindowExW(0, wc.lpszClassName, title.c_str(),
                              WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, width, height,
                              nullptr, nullptr, inst, this);
    if (!hwnd_) return false;

    font_ = ::CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei");
    // 背景画刷缓存一份：每帧 CreateSolidBrush/DeleteObject 是纯浪费，
    // 每秒几十次句柄分配对 GDI 也没好处。
    bgBrush_ = ::CreateSolidBrush(RGB(24, 24, 24));
    remote_.Attach(hwnd_);
    local_.Attach(hwnd_);
    remote_.SetTag("远端");
    local_.SetTag("本地");
    remote_.SetMeasureE2E(true);
    PlaceMultiInstance(hwnd_);
    ::ShowWindow(hwnd_, SW_SHOW);
    ::UpdateWindow(hwnd_);
    return true;
}

void VideoWindow::Destroy() {
    ReleaseBackBuffer();
    if (bgBrush_) {
        ::DeleteObject(bgBrush_);
        bgBrush_ = nullptr;
    }
    if (font_) {
        ::DeleteObject(font_);
        font_ = nullptr;
    }
    if (hwnd_) {
        ::SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void VideoWindow::Run() {
    MSG msg;
    while (::GetMessageW(&msg, nullptr, 0, 0)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
}

void VideoWindow::SetStatus(const std::string& utf8) {
    std::wstring w;
    if (!utf8.empty()) {
        int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
        if (n > 0) {
            w.resize((size_t)n);
            ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), w.data(), n);
        }
    }
    {
        std::lock_guard<std::mutex> lock(statusM_);
        status_ = std::move(w);
    }
    if (hwnd_) ::PostMessage(hwnd_, WM_APP_STATUS, 0, 0);
}

void VideoWindow::EnsureBackBuffer(HDC hdc, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (memDc_ && memW_ == w && memH_ == h) return;

    if (!memDc_) memDc_ = ::CreateCompatibleDC(hdc);
    if (memBmp_) {
        // 换尺寸：先把旧位图从 DC 摘下来再删，否则 SelectObject 返回的
        // 原句柄会随位图一起被删掉，DC 后续绘制直接失败。
        ::SelectObject(memDc_, memOld_);
        ::DeleteObject(memBmp_);
        memBmp_ = nullptr;
        memOld_ = nullptr;
    }
    memBmp_ = ::CreateCompatibleBitmap(hdc, w, h);
    if (!memBmp_) {
        // 位图创建失败（内存紧张）：退回直绘，宁可有闪烁也别黑屏
        ReleaseBackBuffer();
        return;
    }
    memOld_ = (HBITMAP)::SelectObject(memDc_, memBmp_);
    memW_   = w;
    memH_   = h;
}

void VideoWindow::ReleaseBackBuffer() {
    if (memDc_) {
        if (memOld_) ::SelectObject(memDc_, memOld_);
        if (memBmp_) ::DeleteObject(memBmp_);
        ::DeleteDC(memDc_);
    }
    memDc_  = nullptr;
    memBmp_ = nullptr;
    memOld_ = nullptr;
    memW_   = 0;
    memH_   = 0;
}

void VideoWindow::OnPaint() {
    ScopedTimer tPaint("渲染-OnPaint");

    PAINTSTRUCT ps;
    HDC hdc = ::BeginPaint(hwnd_, &ps);

    RECT rc;
    ::GetClientRect(hwnd_, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;

    // 所有绘制先落到内存位图，最后一次 BitBlt 上屏：
    // 直接画窗口 DC 时"清背景→贴画面"两次 blit 之间会露出背景色，
    // 每秒几十次重绘就是肉眼可见的一闪一闪。
    EnsureBackBuffer(hdc, cw, ch);
    HDC target = memDc_ ? memDc_ : hdc;

    if (bgBrush_) ::FillRect(target, &rc, bgBrush_);

    // 远端视频铺满
    remote_.Draw(target, rc);

    // 本地预览：右下角 1/3
    if (local_.HasFrame()) {
        const int pw = rc.right / 3;
        const int ph = rc.bottom / 3;
        RECT pr{rc.right - pw - 12, rc.bottom - ph - 12, rc.right - 12, rc.bottom - 12};
        local_.Draw(target, pr);
        ::FrameRect(target, &pr, (HBRUSH)::GetStockObject(GRAY_BRUSH));
    }

    // 状态栏
    std::wstring st;
    {
        std::lock_guard<std::mutex> lock(statusM_);
        st = status_;
    }
    if (!st.empty()) {
        if (font_) ::SelectObject(target, font_);
        ::SetBkMode(target, TRANSPARENT);
        ::SetTextColor(target, RGB(235, 235, 235));
        RECT tr{12, 12, rc.right - 12, 52};
        ::DrawTextW(target, st.c_str(), -1, &tr,
                    DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    if (memDc_) ::BitBlt(hdc, 0, 0, cw, ch, memDc_, 0, 0, SRCCOPY);

    // 画面真正上屏之后才统计，否则测到的是"画完"而不是"看到"。
    // 排队：帧到达渲染层 -> 上屏（含 I420->ARGB 转换 + 消息循环等待）
    // 端到端：帧采集时刻 -> 上屏。跨机时钟不同步，只有同机双开时数值可信。
    {
        const int64_t nowSteady = std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
        const int64_t arriveUs = remote_.ConsumeArriveUs();
        if (arriveUs > 0 && nowSteady > arriveUs) {
            LatencyStats::Instance().Add("渲染-排队", (double)(nowSteady - arriveUs));
        }

        const int64_t frameTs = remote_.ConsumeFrameTsUs();
        if (frameTs > 0) {
            const int64_t nowSys = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
            // 远端帧的 timestamp_us 是 webrtc 按 RTP 时间戳重算的，基准接近 0，
            // 和本机 system_clock 相减会得出"约等于当前系统时间"的荒谬值。
            // 只接受 0~5s 的合理区间，其余样本丢弃，避免污染日志。
            const int64_t diffUs = nowSys - frameTs;
            if (diffUs > 0 && diffUs < 5000000) {
                LatencyStats::Instance().Add("端到端", (double)diffUs);
            }
        }
    }

    ::EndPaint(hwnd_, &ps);
}

LRESULT CALLBACK VideoWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    VideoWindow* self = (VideoWindow*)::GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
        case WM_CREATE: {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return 0;
        }
        case WM_APP_FRAME:
            if (self) {
                self->remote_.ResetPending();
                self->local_.ResetPending();
                self->AutoFitToFrame();
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_APP_STATUS:
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            if (self) self->OnPaint();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) ::DestroyWindow(hwnd);
            return 0;
        case WM_CLOSE:
            ::DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            ::PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace vm::ui
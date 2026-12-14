// =============================================================================
// Win P2P 视频通话 Demo 入口
//
// 用法：
//   win_p2p.exe --server http://127.0.0.1:8080 --room demo --peer win1
//   win_p2p.exe --room demo --peer win2 --pattern      # 同机双开（摄像头独占）
//   win_p2p.exe --room demo --stun stun:stun.l.google.com:19302  # 跨网段
//
// 两台机器（或同机两个进程）用同一个 room 即可自动配对：
//   后启动的一方发 offer，先启动的一方应答。
// 与 Android/浏览器互通：对方只需实现 signaling_server.py 的 4 个 HTTP 接口，
// 并使用 VP8 + Opus（浏览器默认、Android libwebrtc 默认都支持）。
// =============================================================================
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "media/camera_capturer.h"
#include "media/p2p_media.h"
#include "media/pattern_source.h"
#include "net/signal_client.h"
#include "p2p/p2p_session.h"
#include "ui/video_window.h"
#include "util/log.h"

namespace {

struct Args {
    std::string              server = "http://127.0.0.1:8080";
    std::string              room = "demo";
    std::string              peer;
    std::vector<std::string> ice;
    bool                     pattern = false;
    bool                     patternNoise = false;
    bool                     noVideo = false;
    bool                     noAudio = false;
    int                      camera = -1;
    std::string              fec = "ulpfec";
    std::string              codec = "auto";
    bool                     economy = false;
    int                      width  = 1920;
    int                      height = 1080;
};

std::string DefaultPeerId() {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "win-%lu",
                  (unsigned long)::GetCurrentProcessId());
    return buf;
}

void ParseArgs(int argc, char** argv, Args* a) {
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&](std::string* out) {
            if (i + 1 < argc) *out = argv[++i];
        };
        if (k == "--server") {
            next(&a->server);
        } else if (k == "--room") {
            next(&a->room);
        } else if (k == "--peer") {
            next(&a->peer);
        } else if (k == "--stun" || k == "--ice") {
            std::string v;
            next(&v);
            if (!v.empty()) a->ice.push_back(v);
        } else if (k == "--camera") {
            std::string v;
            next(&v);
            a->camera = std::atoi(v.c_str());
        } else if (k == "--fec") {
            // FEC 策略透传：none | ulpfec | flexfec | both
            // 这里只做字符串保存，不做校验；非法值会在 ApplyCodecPreferences
            // 里匹配不到任何 FEC codec，从而回落到默认协商（日志可见）。
            next(&a->fec);
        } else if (k == "--codec") {
            // 编码器策略：auto | h265 | h264 | vp8（默认 auto）
            // 只做字符串保存；非法值按 auto 处理（ParseCodecPolicy 兜底）。
            next(&a->codec);
        } else if (k == "--pattern") {
            a->pattern = true;
        } else if (k == "--pattern-noise") {
            a->pattern      = true;
            a->patternNoise = true;
        } else if (k == "--size") {
            std::string v;
            next(&v);
            if (std::sscanf(v.c_str(), "%dx%d", &a->width, &a->height) != 2 ||
                a->width <= 0 || a->height <= 0) {
                std::printf("--size 格式错误，应为 WxH，例如 1920x1080\n");
                std::exit(1);
            }
            a->width  = (a->width  + 1) & ~1;   // I420 需要偶数宽高
            a->height = (a->height + 1) & ~1;
        } else if (k == "--economy") {
            a->economy = true;
        } else if (k == "--no-video") {
            a->noVideo = true;
        } else if (k == "--no-audio") {
            a->noAudio = true;
        } else if (k == "--help" || k == "-h") {
            std::printf(
                "用法: win_p2p.exe [--server URL] [--room NAME] [--peer ID]\n"
                "                   [--stun URL] [--pattern] [--camera N]\n"
                "   --camera N  : 摄像头序号（默认自动选第 0 个；同机双开第二个进程\n"
                "                 抢不到摄像头，请改用 --pattern）\n"
                "   --pattern-noise : 彩条+噪声，近似实拍复杂度（同机双开第二路用）\n"
                "   --size WxH  : 请求分辨率，默认 1920x1080。驱动/硬件不支持时",
                "                 按硬件实际能力采集（启动日志会打印真实值）\n"
                "   --economy   : 经济模式，采集 30fps→10fps 且分辨率减半（弱机降压）\n"
                "                   [--no-video] [--no-audio]\n"
                "                   [--fec none|ulpfec|flexfec|both]\n"
                "                   [--codec auto|h265|h264|vp8]\n");
            std::exit(0);
        } else {
            std::printf("未知参数: %s\n", k.c_str());
        }
    }
    if (a->peer.empty()) a->peer = DefaultPeerId();
}

}  // namespace

int main(int argc, char** argv) {
    vm::InitFileLog();

    Args args;
    ParseArgs(argc, argv, &args);

    LOGT("app", "server=%s room=%s peer=%s pattern=%d camera=%d fec=%s",
         args.server.c_str(), args.room.c_str(), args.peer.c_str(),
         (int)args.pattern, args.camera, args.fec.c_str());

    vm::ui::VideoWindow window;
    // 标题带上 peer 名：同机双开时两个窗口一眼能分清谁是谁。
    const std::wstring title =
        L"Win P2P 视频通话 Demo - " + std::wstring(args.peer.begin(), args.peer.end());
    if (!window.Create(title, args.width, args.height)) {
        LOGT("app", "创建窗口失败");
        return 1;
    }

    vm::p2p::SessionOptions opts;
    opts.server       = args.server;
    opts.room         = args.room;
    opts.peer         = args.peer;
    opts.iceServers   = args.ice;
    opts.enableVideo  = !args.noVideo;
    opts.enableAudio  = !args.noAudio;
    // --camera 未指定时 args.camera 是 -1（哨兵值），不能直接覆盖
    // SessionOptions 的默认 0，否则会把"自动选第 0 个"变成"序号 -1"，
    // 导致 GetDeviceName(-1) 必然失败、摄像头永远打不开、静默回落彩条。
    if (args.camera >= 0) opts.cameraIndex = args.camera;
    opts.forcePattern = args.pattern;
    opts.patternNoise = args.patternNoise;
    opts.economy      = args.economy;
    opts.width        = args.width;
    opts.height       = args.height;
    // FEC 策略进入会话配置，后续由 ApplyCodecPreferences() 转成
    // SetCodecPreferences 的 codec 列表（详见 SessionOptions::fec 注释）。
    opts.fec          = args.fec;
    // 编码器策略：决定注入哪个编解码器工厂，以及 SDP 里 codec 的先后顺序
    opts.codec        = args.codec;

    vm::p2p::P2pSession session;
    bool ok = session.Start(opts, [&window](const std::string& s) {
        window.SetStatus(s);
    });
    if (!ok) {
        LOGT("app", "会话启动失败");
        ::MessageBoxW(window.hwnd(), L"会话启动失败，请检查信令服务器地址。",
                      L"Win P2P", MB_OK | MB_ICONERROR);
        return 2;
    }

    // 本地预览：把本地视频源直接广播给窗口的本地小窗 sink
    if (auto src = session.localSource()) {
        src->AddOrUpdateSink(window.localSink(), webrtc::VideoSinkWants());
    }
    session.SetRemoteVideoSink(window.remoteSink());

    LOGT("app", "进入消息循环");
    window.Run();

    LOGT("app", "窗口关闭，退出");
    session.Stop();
    vm::media::P2pMedia::Instance().Shutdown();
    return 0;
}
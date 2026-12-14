// =============================================================================
// 信令客户端：WinHTTP 长轮询（零第三方依赖，只用系统自带 winhttp.dll）
//
// 为什么不用 WebSocket：
//   浏览器/Android 端只要实现同样的 4 个 HTTP 接口即可互通（fetch/OkHttp 都是
//   一行代码），Windows 端也不用引入 IXWebSocket 之类的第三方库，编译最省事。
//
// 协议（纯文本行协议，body 每行一个字段，避免 JSON 转义 SDP 换行）：
//   POST /join   body: room\npeer\n
//                resp: <n>\n<peer1>\n<peer2>\n...
//   POST /send   body: room\nfrom\nto\ntype\n<base64(data)>\n
//                resp: OK
//   GET  /poll?room=&peer=&since=N
//                resp: <count>\n 然后每条: <seq>\n<from>\n<type>\n<base64(data)>\n
//                （服务器最长 hold 8s，有消息立即返回）
//   to 取 "*" 表示广播；type ∈ offer/answer/candidate/bye/info
//
// data 一律 base64 单行传输（SDP 含换行，编码后协议保持纯行结构）。
// =============================================================================
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vm::net {

struct SignalMsg {
    int         seq = 0;
    std::string from;
    std::string type;
    std::string data;  // 已解码的原始内容（SDP / candidate / 文本）
};

class SignalClient {
public:
    using Handler = std::function<void(const SignalMsg&)>;

    ~SignalClient() { Stop(); }

    // 加入房间；existingPeers 返回"我加入之前已在房间里的人"
    // （为空 = 我是第一个，等待别人呼叫；非空 = 我后加入，由我发 offer）
    bool Start(const std::string& serverUrl,
               const std::string& room,
               const std::string& peerId,
               std::vector<std::string>* existingPeers,
               Handler onMsg);

    void Stop();

    // 发送一条消息（内部每次新建短连接，多线程安全）
    bool Send(const std::string& to, const std::string& type, const std::string& data);

private:
    void PollLoop();

    std::string  room_;
    std::string  peer_;
    Handler      handler_;
    std::thread  thread_;
    std::atomic<bool> running_{false};
    int          since_ = 0;
    void*        conn_ = nullptr;  // HINTERNET（仅 poll 线程使用）
    std::string  host_;
    int          port_ = 80;
};

// base64（供信令内部与 candidate 序列化复用）
std::string B64Encode(const std::string& in);
std::string B64Decode(const std::string& in);

}  // namespace vm::net
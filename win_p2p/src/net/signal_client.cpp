#include "signal_client.h"

#include "../util/log.h"

#include <windows.h>
#include <winhttp.h>

#include <cstdlib>
#include <cstring>

namespace vm::net {

static const char* TAG = "signal";

// ---------------------------------------------------------------------------
// base64（SDP / candidate 单行化）
// ---------------------------------------------------------------------------
std::string B64Encode(const std::string& in) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8 |
                     (unsigned char)in[i + 2];
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];
        out += tbl[v & 63];
    }
    if (i + 1 == in.size()) {
        unsigned v = (unsigned char)in[i] << 16;
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == in.size()) {
        unsigned v = (unsigned char)in[i] << 16 | (unsigned char)in[i + 1] << 8;
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += tbl[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string B64Decode(const std::string& in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    out.reserve(in.size() / 4 * 3);
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=') break;
        int v = val(c);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((buf >> bits) & 0xFF);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// WinHTTP 短连接请求封装
// ---------------------------------------------------------------------------
namespace {

std::wstring ToW(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

// 一次请求：新建 session/connect/request，读完响应后全部关闭
bool HttpRequest(const std::string& host, int port, const std::wstring& method,
                 const std::wstring& path, const std::string& body,
                 int receiveTimeoutMs, std::string* resp) {
    HINTERNET session = WinHttpOpen(L"win_p2p/1.0",
                                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    WinHttpSetTimeouts(session, 5000, 5000, 10000, receiveTimeoutMs);

    HINTERNET connect = WinHttpConnect(session, ToW(host).c_str(), (INTERNET_PORT)port, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET req = WinHttpOpenRequest(connect, method.c_str(), path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    const std::wstring headers = L"Content-Type: text/plain\r\n";
    BOOL ok;
    if (method == L"POST") {
        ok = WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L,
                                (LPVOID)body.data(), (DWORD)body.size(),
                                (DWORD)body.size(), 0);
    } else {
        ok = WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    }
    if (ok) ok = WinHttpReceiveResponse(req, nullptr);

    if (ok && resp) {
        std::string data;
        DWORD avail = 0;
        do {
            if (!WinHttpQueryDataAvailable(req, &avail)) break;
            if (avail == 0) break;
            std::string chunk(avail, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(req, chunk.data(), avail, &read)) break;
            chunk.resize(read);
            data += chunk;
        } while (avail > 0);
        *resp = std::move(data);
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok != 0;
}

// 解析 http://host:port 形式的服务器地址
bool ParseServer(const std::string& url, std::string* host, int* port) {
    std::string s = url;
    size_t p = s.find("://");
    if (p != std::string::npos) s = s.substr(p + 3);
    size_t slash = s.find('/');
    std::string hostport = (slash == std::string::npos) ? s : s.substr(0, slash);
    size_t colon = hostport.find(':');
    if (colon == std::string::npos) {
        *host = hostport;
        *port = 80;
    } else {
        *host = hostport.substr(0, colon);
        *port = std::atoi(hostport.substr(colon + 1).c_str());
        if (*port <= 0) *port = 80;
    }
    return !host->empty();
}

// 按 '\n' 切行（保留空行）
std::vector<std::string> SplitLines(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == '\n') {
            out.push_back(cur);
            cur.clear();
        } else if (c != '\r') {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// SignalClient
// ---------------------------------------------------------------------------
bool SignalClient::Start(const std::string& serverUrl, const std::string& room,
                         const std::string& peerId, std::vector<std::string>* existingPeers,
                         Handler onMsg) {
    if (running_) return true;
    room_ = room;
    peer_ = peerId;
    handler_ = std::move(onMsg);

    if (!ParseServer(serverUrl, &host_, &port_)) {
        LOGT(TAG, "服务器地址非法: %s", serverUrl.c_str());
        return false;
    }

    // /join：登记自己并拿到已在房间里的 peer 列表
    std::string resp;
    std::string body = room + "\n" + peer_ + "\n";
    if (!HttpRequest(host_, port_, L"POST", L"/join", body, 10000, &resp)) {
        LOGT(TAG, "加入房间失败（信令服务器不可达: %s:%d）", host_.c_str(), port_);
        return false;
    }
    auto lines = SplitLines(resp);
    int n = lines.empty() ? 0 : std::atoi(lines[0].c_str());
    if (existingPeers) {
        existingPeers->clear();
        for (int i = 0; i < n && (size_t)(i + 1) < lines.size(); ++i)
            existingPeers->push_back(lines[i + 1]);
    }
    LOGT(TAG, "已加入房间 %s（peer=%s，房间内已有 %d 人）", room.c_str(), peer_.c_str(), n);

    running_ = true;
    thread_ = std::thread(&SignalClient::PollLoop, this);
    return true;
}

void SignalClient::Stop() {
    if (!running_) return;
    running_ = false;
    if (thread_.joinable()) thread_.join();
    LOGT(TAG, "信令已停止");
}

void SignalClient::PollLoop() {
    LOGT(TAG, "长轮询启动");
    while (running_) {
        std::wstring path = L"/poll?room=" + ToW(room_) + L"&peer=" + ToW(peer_) +
                            L"&since=" + ToW(std::to_string(since_));
        std::string resp;
        // 服务器 hold 8s，这里给 15s 读超时
        if (!HttpRequest(host_, port_, L"GET", path, "", 15000, &resp)) {
            if (!running_) break;
            LOGT(TAG, "轮询失败，1s 后重试");
            Sleep(1000);
            continue;
        }

        auto lines = SplitLines(resp);
        if (lines.empty()) continue;
        int n = std::atoi(lines[0].c_str());
        size_t idx = 1;
        for (int i = 0; i < n; ++i) {
            if (idx + 3 >= lines.size()) break;
            SignalMsg m;
            m.seq  = std::atoi(lines[idx].c_str());
            m.from = lines[idx + 1];
            m.type = lines[idx + 2];
            m.data = B64Decode(lines[idx + 3]);
            idx += 4;
            if (m.seq > since_) since_ = m.seq;
            if (handler_) handler_(m);
        }
    }
    LOGT(TAG, "长轮询退出");
}

bool SignalClient::Send(const std::string& to, const std::string& type,
                        const std::string& data) {
    std::string body = room_ + "\n" + peer_ + "\n" + to + "\n" + type + "\n" +
                       B64Encode(data) + "\n";
    std::string resp;
    bool ok = HttpRequest(host_, port_, L"POST", L"/send", body, 10000, &resp);
    if (!ok) LOGT(TAG, "发送 %s 失败", type.c_str());
    return ok;
}

}  // namespace vm::net
// =============================================================================
// 极简日志：[HH:MM:SS][tag] message（控制台 + 黑匣子文件，避免引第三方日志库）
//
// 黑匣子：%APPDATA%\video_meeting\client_log.txt（追加写，逐行 fflush）。
// 用途：整机冻结/崩溃后取证——卡死时最后一行日志直接定位卡在哪一步
// （控制台缓冲在进程被杀时会丢，文件不会）。
// main() 最先调用 vm::InitFileLog() 启用。
// =============================================================================
#pragma once

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <ctime>
#include <direct.h>
#include <string>

#include <windows.h>

namespace vm {

inline FILE* g_logFile = nullptr;  // 黑匣子（main 启动时打开；多线程并发 fprintf 由 CRT 内部锁保护）

inline void InitFileLog() {
    // 控制台切到 UTF-8：日志本身是 UTF-8 字节流，而 cmd/PowerShell 默认
    // 代码页是 936(GBK)，不切码页时汉字会被按 GBK 解释成乱码。
    // 只影响控制台显示；写进文件的仍是 UTF-8，用 VSCode 打开正常。
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);

    const char* appdata = std::getenv("APPDATA");
    if (!appdata || !appdata[0]) return;
    std::string dir = std::string(appdata) + "\\video_meeting";
    _mkdir(dir.c_str());
    g_logFile = std::fopen((dir + "\\client_log.txt").c_str(), "ab");
    if (g_logFile) {
        std::time_t t = std::time(nullptr);
        struct tm lt;
        localtime_s(&lt, &t);
        char ts[32];
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &lt);
        std::fprintf(g_logFile, "\n===== 启动 %s (pid=%lu) =====\n", ts,
                     (unsigned long)GetCurrentProcessId());
        std::fflush(g_logFile);
    }
}

inline void Logf(const char* tag, const char* fmt, ...) {
  char ts[32];
  time_t     t  = time(nullptr);
  struct tm  lt;
  localtime_s(&lt, &t);
  strftime(ts, sizeof(ts), "%H:%M:%S", &lt);

  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);

  std::fprintf(stdout, "[%s][%s] %s\n", ts, tag, buf);
  std::fflush(stdout);

  if (g_logFile) {
    std::fprintf(g_logFile, "[%s][%s] %s\n", ts, tag, buf);
    std::fflush(g_logFile);
  }
}

// 常用标签：ws / protoo / room / codec / media / render / turn / audio / app / ui
#define LOGT(tag, ...) ::vm::Logf(tag, __VA_ARGS__)

}  // namespace vm

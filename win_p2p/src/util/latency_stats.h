// =============================================================================
// 分阶段耗时统计（微秒），用于定位"卡在哪一段"
//
// 为什么要做累计器而不是每帧打日志：
//   1) 每帧 5~6 行 fprintf 会淹没控制台，而 fprintf 本身（含 fflush）
//      在采集/编码线程上就是实打实的延迟，测量会污染被测对象；
//   2) 单帧样本抖动极大（首帧、关键帧、窗口尺寸变化），只有 1 秒窗口的
//      平均值 / 最大值 / 样本数才有诊断意义。
//
// 用法：链路各点调用 LatencyStats::Instance().Add("阶段名", 微秒)，
// 统计线程每秒调用一次 Dump() 输出一行后清空。
//
// 线程安全：Add 来自采集线程 / webrtc 解码线程 / UI 线程 / 统计线程，
// 统一用一把互斥锁保护；每秒 100 次左右的 lock 在整条链路里可以忽略。
// =============================================================================
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "log.h"

namespace vm {

// 最近一次「采集侧把帧分发给 webrtc」的时刻（steady_clock 微秒）。
// 编码侧用「进入编码器时刻 - 本值」得到帧龄：
//   帧龄 ≈ 入口排队 → 帧是新的，只是编码队列调度晚；
//   帧龄 ≪ 入口排队 → 送进编码器的已是旧帧，队列里压了至少一个帧间隔。
inline std::atomic<int64_t> gLastBroadcastUs{0};
inline std::atomic<int64_t> gBroadcastCount{0};

class LatencyStats {
public:
    struct Acc {
        uint64_t n   = 0;    // 样本数
        double   sum = 0.0;  // 微秒总和
        double   min = 0.0;
        double   max = 0.0;

        void Add(double us) {
            if (n == 0) {
                min = max = us;
            } else {
                min = std::min(min, us);
                max = std::max(max, us);
            }
            sum += us;
            ++n;
        }
    };

    static LatencyStats& Instance() {
        static LatencyStats s;
        return s;
    }

    // 记录一次耗时（微秒）。任意线程可调用。
    void Add(const char* stage, double us) {
        std::lock_guard<std::mutex> lock(m_);
        for (auto& kv : acc_) {
            if (kv.first == stage) {
                kv.second.Add(us);
                return;
            }
        }
        // 阶段数量 < 20，线性查找足够；用 vector 而非 map 是为了
        // 保持"采集->编码->发送->接收->解码->渲染"的注册顺序，
        // 日志读起来就是一条时间线，而不是字典序乱序。
        acc_.emplace_back(std::string(stage), Acc{});
        acc_.back().second.Add(us);
    }

    // 每秒调用一次：输出一行后清空。stats 线程独占调用。
    void Dump(const char* tag = "lat") {
        std::lock_guard<std::mutex> lock(m_);
        if (acc_.empty()) return;

        std::string line;
        for (auto& kv : acc_) {
            const Acc& a = kv.second;
            if (a.n == 0) continue;
            char b[128];
            std::snprintf(b, sizeof(b), "%s=%.2f/%.2fms(n=%llu) ", kv.first.c_str(),
                          a.sum / (double)a.n / 1000.0,  // 平均
                          a.max / 1000.0,                // 最大
                          (unsigned long long)a.n);
            line += b;
        }
        // 单向链路合计 = 采集 + 编码 + 发送排队 + jitter buffer + 解码 + 渲染排队。
        // 编码侧取「编码-端到端」（采集时间戳 → 码流交给上层），它已经把
        // 转换/喂入/取输出/驱动内部排队全部包含进去，不能再把分项叠加一次，
        // 否则同一段时间被算两遍，合计会虚高。
        // 解码侧同理取「解码-排队」（帧进入解码器 → 解出来交给上层）。
        static const char* kChain[] = {"采集-生成", "采集-回调", "编码-端到端",
                                       "发送-pacer排队", "接收-jitterbuffer",
                                       "解码-排队", "渲染-排队"};
        double chainUs = 0.0;
        for (const char* s : kChain) {
            for (const auto& kv : acc_) {
                if (kv.first == s && kv.second.n > 0) {
                    chainUs += kv.second.sum / (double)kv.second.n;
                    break;
                }
            }
        }
        if (!line.empty()) {
            LOGT(tag, "链路合计≈%.1fms | 各阶段(平均/最大) %s", chainUs / 1000.0, line.c_str());
        }
        acc_.clear();
    }

    // 连接重建时调用：清掉上一轮残留样本，避免跨会话混统计
    void Reset() {
        std::lock_guard<std::mutex> lock(m_);
        acc_.clear();
    }

private:
    std::mutex                               m_;
    std::vector<std::pair<std::string, Acc>> acc_;
};

// 作用域计时：析构时把耗时写入指定阶段
class ScopedTimer {
public:
    explicit ScopedTimer(const char* stage) : stage_(stage), t0_(Clock::now()) {}
    ~ScopedTimer() {
        const double us =
            std::chrono::duration<double, std::micro>(Clock::now() - t0_).count();
        LatencyStats::Instance().Add(stage_, us);
    }

    ScopedTimer(const ScopedTimer&)            = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    using Clock = std::chrono::steady_clock;
    const char*       stage_;
    Clock::time_point t0_;
};

}  // namespace vm
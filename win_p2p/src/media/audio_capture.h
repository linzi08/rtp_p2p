// =============================================================================
// 麦克风采集与 PCM 音频源（已接入 P2pSession）
//
// 本地音频发送链路（全程不经过 ADM 的录音通道）：
//   WasapiMicCapture 采集线程（WASAPI 共享模式，10ms/480 样本）
//     → PcmAudioSource::PushPcm
//     → 挂在 AudioTrack 上的 AudioTrackSinkInterface
//       （webrtc 内部就是 pc/rtp_sender.cc 的 LocalAudioSinkAdapter，
//         AudioRtpSender::AttachTrack 时通过 track->AddSink 挂上）
//     → AudioSendStream::SendAudioData → Opus 编码 → RTP 发送
//
// 为什么自实现采集（而不用 PCF 内建 ADM 录音）：
//   1) 可控：采样格式/重采样/攒包节奏都在本进程内，弱网测试要看的
//      「每 10ms 一块」时间戳连续性能自己保证；
//   2) 共享模式允许多客户端同时采集，同机双开不受影响；
//   3) 与 ADM 解耦：远端播放仍交给 ADM（库内 AudioState 混音），
//      本地采集换实现不影响播放。
//
// 关键约束（否则对端会听到双份音频）：
//   一旦用本文件采集，就必须关掉 ADM 录音——
//   P2pSession::CreatePeerConnection() 里调用 pc->SetAudioRecording(false)。
//   原因：ADM 录音数据经 AudioTransportImpl 也会投给同一条 AudioSendStream，
//   与 PushPcm 的数据叠加就是两路麦克风混在一起。
//
// 已知代价：本地 PCM 直接进发送流，绕过了 AudioProcessing（AEC/NS/AGC），
//   所以外放时会听到回声；需要 AEC 时得改走 ADM 录音通道。
// =============================================================================
#pragma once

#include <api/media_stream_interface.h>

#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace vm::media {

// ---------------------------------------------------------------------------
// PCM 音频源：采集线程 PushPcm → 所有挂到轨道上的 sink（编码发送通道）
// 注意 m140：AudioTrackSourceInterface 已移除，基类是 AudioSourceInterface
//
// 引用计数：本源只实现接口，不实现 AddRef/Release；
//   调用方必须用 webrtc::RefCountedObject 包装（见 P2pSession::StartMedia）。
// ---------------------------------------------------------------------------
class PcmAudioSource : public webrtc::AudioSourceInterface {
public:
    // —— AudioSourceInterface（基类有默认实现，这里覆盖为真实分发）——
    // 挂上来的 sink 是 webrtc 内部的 LocalAudioSinkAdapter，
    // 它把 OnData 转给 AudioSendStream（即真正编码发送的那一端）。
    void AddSink(webrtc::AudioTrackSinkInterface* sink) override {
        std::lock_guard<std::mutex> lock(m_);
        sinks_.insert(sink);
    }
    void RemoveSink(webrtc::AudioTrackSinkInterface* sink) override {
        std::lock_guard<std::mutex> lock(m_);
        sinks_.erase(sink);
    }

    // —— MediaSourceInterface + NotifierInterface（纯虚，必须实现）——
    webrtc::MediaSourceInterface::SourceState state() const override {
        return webrtc::MediaSourceInterface::kLive;
    }
    bool remote() const override { return false; }
    void RegisterObserver(webrtc::ObserverInterface*) override {}
    void UnregisterObserver(webrtc::ObserverInterface*) override {}

    // —— 采集线程推 PCM（16bit 有符号整型；固定 48kHz 单声道输出给轨道）——
    // 时间戳由 AudioSendStream 自己维护，这里只要保证「块大小恒定、节奏均匀」
    // （WasapiMicCapture 已按 480 样本整块推送），否则编码器会丢包/错位。
    void PushPcm(const int16_t* data, size_t frames, int sampleRate, int channels) {
        // 先在锁内拷一份 sink，再在锁外分发：OnData 会一路进到
        // AudioSendStream::SendAudioData（webrtc worker 线程上还有别的锁），
        // 不在自己的锁里调用外部代码，避免与 AddSink/RemoveSink 交叉死锁。
        std::vector<webrtc::AudioTrackSinkInterface*> sinks;
        {
            std::lock_guard<std::mutex> lock(m_);
            sinks.assign(sinks_.begin(), sinks_.end());
        }
        for (auto* sink : sinks) {
            sink->OnData(data, /*bits_per_sample=*/16, sampleRate,
                         /*number_of_channels=*/(size_t)channels, frames);
        }
    }

private:
    std::mutex m_;
    std::set<webrtc::AudioTrackSinkInterface*> sinks_;
};

// ---------------------------------------------------------------------------
// WASAPI 共享模式麦克风采集（默认采集设备，10ms 拉取节奏，输出 16bit/48k/单声道）
//
// 线程模型：Start 起一个采集线程；Stop 里 join。
// 生命周期：持有的是 PcmAudioSource 裸指针，调用方必须保证
//   Stop()（或析构）早于源对象释放，否则 PushPcm 会访问悬垂指针。
// ---------------------------------------------------------------------------
class WasapiMicCapture {
public:
    ~WasapiMicCapture() { Stop(); }

    bool Start(PcmAudioSource* sink);
    void Stop();

private:
    void Run();

    std::thread       thread_;
    std::atomic<bool> running_{false};
    PcmAudioSource*   sink_ = nullptr;
};

}  // namespace vm::media
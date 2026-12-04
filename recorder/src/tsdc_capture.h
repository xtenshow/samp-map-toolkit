#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// TSDC: Temporal-Spatial Deferred Capture for Direct3D 9.
// D3D9 calls are made only by the thread that calls OnPresent().
// The copy worker touches only locked system-memory bytes and never calls D3D9.

#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tsdc {

struct Config {
    UINT width = 1280;
    UINT height = 720;
    UINT fps = 60;
    UINT stripes = 4;             // 2..8; each stripe belongs to one immutable GPU snapshot.
    UINT jobs = 3;                 // fixed internal maximum is 3.
};

// The callback is invoked on TSDC's below-normal-priority copy thread.
// It must synchronously copy/consume the bytes before returning. It must not
// retain the pointer and must not call D3D9. Return false when the downstream
// video queue is full; TSDC will count the frame as dropped.
using SubmitFrameFn = bool (__stdcall *)(
    void* user,
    const std::uint8_t* bgra,
    std::size_t bytes,
    UINT width,
    UINT height,
    std::int64_t pts100ns);

// Zero-copy variant. The callback receives the TSDC frame buffer and must
// either swap it with an equally sized spare buffer (and return true) or leave
// it untouched (and return false = frame dropped). It runs on the copy thread,
// must not call D3D9, and must never block the game thread.
using SubmitFrameSwapFn = bool (__stdcall *)(
    void* user,
    std::vector<std::uint8_t>& frame,
    UINT width,
    UINT height,
    std::int64_t pts100ns);

struct InitFailure {
    UINT step = 0;     // 0 = none. See CreateResources()/Initialize() for the step ids.
    HRESULT hr = 0;
    UINT format = 0;   // backbuffer D3DFORMAT seen during the failing initialization
};

struct Stats {
    std::uint64_t presentCalls = 0;
    std::uint64_t snapshots = 0;
    std::uint64_t stripesIssued = 0;
    std::uint64_t framesSubmitted = 0;
    std::uint64_t framesDropped = 0;
    std::uint64_t queryErrors = 0;
    std::uint64_t lockErrors = 0;
    std::uint64_t copyQueueOverflows = 0;
    std::uint64_t readbackCallTicks = 0;
    std::uint64_t maxPresentWorkTicks = 0;
    std::uint64_t presentWorkTicks = 0;
    std::uint64_t snapshotStretchTicks = 0;
    std::uint64_t snapshotStretchCalls = 0;
    std::uint64_t stripeStretchTicks = 0;
    std::uint64_t stripeStretchCalls = 0;
    std::uint64_t getRenderTargetDataTicks = 0;
    std::uint64_t getRenderTargetDataCalls = 0;
    std::uint64_t queryPollTicks = 0;
    std::uint64_t queryPollCalls = 0;
    std::uint64_t lockRectTicks = 0;
    std::uint64_t lockRectCalls = 0;
    std::uint64_t unlockRectTicks = 0;
    std::uint64_t unlockRectCalls = 0;
    std::uint64_t cpuCopyTicks = 0;
    std::uint64_t cpuCopyCalls = 0;
    std::uint64_t submitCallbackTicks = 0;
    std::uint64_t submitCallbackCalls = 0;
};

class Capture final {
public:
    Capture() noexcept;
    ~Capture();

    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    // Call on the D3D9 device-owning/game thread. The class AddRefs device.
    bool Initialize(IDirect3DDevice9* device,
                    const Config& config,
                    SubmitFrameFn submit,
                    void* user) noexcept;

    // Optional: call before Initialize(). When set, frames are handed over by
    // buffer swap (no extra full-frame copy / allocation). Cleared by Shutdown().
    void SetSwapSubmit(SubmitFrameSwapFn submit) noexcept { m_submitSwap = submit; }

    // Call once per Present on the same thread used for Initialize().
    // sourceBackBuffer is borrowed for this call only. pts100ns must use the
    // same media timeline as the encoder (100-nanosecond units).
    void OnPresent(IDirect3DSurface9* sourceBackBuffer,
                   std::int64_t pts100ns) noexcept;

    // Drain all snapshots already accepted by TSDC. No new snapshots are created;
    // outstanding stripes are issued, GPU event queries are flushed/polled, and
    // completed readbacks are copied/submitted before the worker is stopped.
    // Must be called on the D3D9 device-owning thread.
    bool Drain(DWORD timeoutMs = 2500) noexcept;

    // Call on the device-owning thread before device reset or shutdown.
    // Performs a bounded Drain(), joins the CPU copy worker, then releases D3D9 resources.
    // Returns false only when the bounded GPU drain timed out (remaining frames are dropped).
    bool Shutdown(DWORD drainTimeoutMs = 2500) noexcept;

    Stats GetStats() const noexcept;
    InitFailure GetInitFailure() const noexcept { return m_initFailure; }
    bool IsInitialized() const noexcept { return m_initialized; }

private:
    static constexpr UINT kMaxJobs = 3;
    static constexpr UINT kMaxStripes = 8;
    static constexpr UINT kCopyQueueCapacity = 64;

    struct Stripe {
        IDirect3DSurface9* gpu = nullptr;
        IDirect3DSurface9* system = nullptr;
        IDirect3DQuery9* query = nullptr;
        UINT top = 0;
        UINT height = 0;
        bool issued = false;       // game thread only
        bool locked = false;       // game thread only
        bool done = false;         // game thread only
        bool noFence = false;      // query Issue failed after a GPU copy was queued
        std::atomic<bool> copyDone{false};
        D3DLOCKED_RECT lockedRect{}; // owned/locked by game thread; bytes read by worker
    };

    struct FrameJob {
        IDirect3DSurface9* snapshot = nullptr;
        Stripe stripes[kMaxStripes];
        std::vector<std::uint8_t>* pixelsPtr = nullptr; // points to storage owned by this job
        std::uint64_t serial = 0; // written by Present thread before publishing readySerial
        std::int64_t pts100ns = 0;
        UINT issuedCount = 0;      // game thread only
        UINT doneCount = 0;        // game thread only
        std::atomic<UINT> completedMask{0};
        std::atomic<bool> submitted{false};
        std::atomic<std::uint64_t> readySerial{0};
        std::atomic<bool> dropping{false};
        bool active = false;       // game thread only
        bool poisoned = false;     // retain resources if a transfer has no completion query
    };

    struct CopyTask {
        FrameJob* job = nullptr;
        Stripe* stripe = nullptr;
        const std::uint8_t* source = nullptr;
        INT pitch = 0;
    };

    bool CreateResources() noexcept;
    void ReleaseResources() noexcept;
    FrameJob* FindFreeJob() noexcept;
    void StartSnapshot(IDirect3DSurface9* sourceBackBuffer, std::int64_t pts100ns) noexcept;
    void PollQueriesAndCopies() noexcept;
    void IssueStripeBudget() noexcept;
    bool IssueStripe(FrameJob& job, UINT stripeIndex) noexcept;
    void RetireJobs() noexcept;
    void CancelUnissuedStripes(FrameJob& job) noexcept;
    bool PushCopyTask(const CopyTask& task) noexcept;
    bool PopCopyTask(CopyTask& task) noexcept;
    void WorkerLoop() noexcept;
    void CopyOne(const CopyTask& task) noexcept;
    void TrySubmitReadyFrames() noexcept; // worker thread; serializes encoder PTS
    void UpdatePresentAverage(std::uint64_t now) noexcept;
    std::uint64_t QpcNow() const noexcept;

private:
    IDirect3DDevice9* m_device = nullptr;
    Config m_config{};
    SubmitFrameFn m_submit = nullptr;
    SubmitFrameSwapFn m_submitSwap = nullptr;
    InitFailure m_initFailure{};
    void* m_user = nullptr;
    D3DFORMAT m_format = D3DFMT_UNKNOWN;
    FrameJob m_jobs[kMaxJobs];
    std::vector<std::uint8_t> m_frameStorage[kMaxJobs];

    HANDLE m_wakeEvent = nullptr;
    HANDLE m_workerThread = nullptr;
    DWORD m_workerThreadId = 0;
    std::atomic<bool> m_stopWorker{false};
    CopyTask m_copyQueue[kCopyQueueCapacity];
    std::atomic<UINT> m_queueHead{0}; // producer writes
    std::atomic<UINT> m_queueTail{0}; // consumer writes

    std::uint64_t m_qpcFrequency = 0;
    std::uint64_t m_captureIntervalTicks = 0;
    std::uint64_t m_lastCaptureTicks = 0;
    std::uint64_t m_lastPresentTicks = 0;
    double m_averagePresentTicks = 0.0;
    std::uint64_t m_nextSerial = 1;
    std::uint64_t m_nextSubmitSerial = 1; // worker-thread only
    UINT m_dispatchCursor = 0;
    bool m_initialized = false;
    bool m_draining = false;       // device-owner thread only

    std::atomic<std::uint64_t> m_presentCalls{0};
    std::atomic<std::uint64_t> m_snapshots{0};
    std::atomic<std::uint64_t> m_stripesIssued{0};
    std::atomic<std::uint64_t> m_framesSubmitted{0};
    std::atomic<std::uint64_t> m_framesDropped{0};
    std::atomic<std::uint64_t> m_queryErrors{0};
    std::atomic<std::uint64_t> m_lockErrors{0};
    std::atomic<std::uint64_t> m_copyQueueOverflows{0};
    std::atomic<std::uint64_t> m_readbackCallTicks{0};
    std::atomic<std::uint64_t> m_maxPresentWorkTicks{0};
    std::atomic<std::uint64_t> m_presentWorkTicks{0};
    std::atomic<std::uint64_t> m_snapshotStretchTicks{0};
    std::atomic<std::uint64_t> m_snapshotStretchCalls{0};
    std::atomic<std::uint64_t> m_stripeStretchTicks{0};
    std::atomic<std::uint64_t> m_stripeStretchCalls{0};
    std::atomic<std::uint64_t> m_getRenderTargetDataTicks{0};
    std::atomic<std::uint64_t> m_getRenderTargetDataCalls{0};
    std::atomic<std::uint64_t> m_queryPollTicks{0};
    std::atomic<std::uint64_t> m_queryPollCalls{0};
    std::atomic<std::uint64_t> m_lockRectTicks{0};
    std::atomic<std::uint64_t> m_lockRectCalls{0};
    std::atomic<std::uint64_t> m_unlockRectTicks{0};
    std::atomic<std::uint64_t> m_unlockRectCalls{0};
    std::atomic<std::uint64_t> m_cpuCopyTicks{0};
    std::atomic<std::uint64_t> m_cpuCopyCalls{0};
    std::atomic<std::uint64_t> m_submitCallbackTicks{0};
    std::atomic<std::uint64_t> m_submitCallbackCalls{0};
};

} // namespace tsdc
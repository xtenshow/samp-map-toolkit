#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0601

#include <windows.h>
#include <d3d9.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>
#include <MinHook.h>
#include "tsdc_capture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sstream>
#include <iomanip>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "avrt.lib")

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
static constexpr LONGLONG HNS_PER_SECOND = 10000000LL;

enum class PacketKind { Video, Audio };
struct Packet {
    PacketKind kind;
    LONGLONG time = 0;
    LONGLONG duration = 0;
    std::vector<BYTE> bytes;
};
struct Config {
    UINT width = 640;
    UINT height = 360;
    UINT fps = 15;
    UINT bitrate = 700;
    bool audio = true;
};
struct AudioFormat {
    UINT rate = 48000;
    UINT channels = 2;
    UINT bits = 32;
    UINT blockAlign = 8;
    bool isFloat = true;
    bool valid = false;
};

static HMODULE g_module = nullptr;
static std::wstring g_gameDirectory;
static std::atomic<bool> g_hookReady{false};
static std::atomic<bool> g_recording{false};
static std::atomic<bool> g_paused{false};
static std::atomic<bool> g_audioStop{false};
static std::atomic<bool> g_writerFailed{false};
static std::atomic<UINT> g_droppedFrames{0};
static std::atomic<UINT> g_writtenFrames{0};
static std::atomic<UINT> g_videoQueued{0};
static std::mutex g_errorMutex;
static std::string g_lastError;
static std::mutex g_queueMutex;
static std::condition_variable g_queueCv;
static std::deque<Packet> g_videoQueue;
static std::deque<Packet> g_audioQueue;
static std::thread g_writerThread;
static std::thread g_audioThread;
static HANDLE g_audioReadyEvent = nullptr;
static HANDLE g_audioGoEvent = nullptr;
static HANDLE g_writerReadyEvent = nullptr;
static HANDLE g_writerGoEvent = nullptr;
static std::atomic<bool> g_audioInitOk{false};
static std::atomic<bool> g_writerInitOk{false};
static Config g_cfg;
static AudioFormat g_audioFormat;
static LONGLONG g_startQpcHns = 0;
static LONGLONG g_pauseStartHns = 0;
static LONGLONG g_pauseAccumHns = 0;
static std::mutex g_pauseMutex;
static LARGE_INTEGER g_qpcFrequency{};
static LARGE_INTEGER g_lastCaptureQpc{};
static std::wstring g_outputPath;
static IDirect3DSurface9* g_renderSurface = nullptr;
static IDirect3DSurface9* g_systemSurface = nullptr;
static IDirect3DDevice9* g_surfaceDevice = nullptr;
static tsdc::Capture g_tsdcCapture;
static std::atomic<bool> g_tsdcActive{false};
static std::atomic<bool> g_tsdcAttempted{false};
static std::atomic<bool> g_stopRequested{false};
static std::atomic<DWORD> g_presentThreadId{0};
static std::atomic<UINT> g_tsdcDroppedFinal{0};
static std::atomic<UINT> g_tsdcLastMaxPresentUs{0};
static std::atomic<UINT> g_tsdcLastReadbackAvgUs{0};
static std::vector<BYTE> g_lastFrame;

struct ProfileMetric {
    std::atomic<std::uint64_t> count{0};
    std::atomic<std::uint64_t> totalTicks{0};
    std::atomic<std::uint64_t> maxTicks{0};
};
static ProfileMetric g_profilePresentInterval;
static ProfileMetric g_profileCaptureHook;
static ProfileMetric g_profileGamePresent;
static ProfileMetric g_profileLegacyStretch;
static ProfileMetric g_profileLegacyReadback;
static ProfileMetric g_profileLegacyLock;
static ProfileMetric g_profileLegacyCopy;
static ProfileMetric g_profileMakeSample;
static ProfileMetric g_profileWriteSample;
static ProfileMetric g_profileFinalize;
static ProfileMetric g_profileAudioQueueWait;
static std::atomic<bool> g_profileActive{false};
static std::atomic<std::uint64_t> g_profileLastPresentTicks{0};
static std::atomic<std::uint64_t> g_profileStartTicks{0};
static std::atomic<UINT> g_profileVideoQueuePeak{0};
static std::atomic<UINT> g_profileAudioQueuePeak{0};
static std::atomic<UINT> g_audioDropped{0};
static std::wstring g_profilePath;

static HRESULT (WINAPI* g_originalPresent)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*) = nullptr;
static HRESULT (WINAPI* g_originalReset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*) = nullptr;

static void SetError(const std::string& value) {
    std::lock_guard<std::mutex> lock(g_errorMutex);
    g_lastError = value;
}
static std::string GetError() {
    std::lock_guard<std::mutex> lock(g_errorMutex);
    return g_lastError;
}
static std::uint64_t ProfileQpcNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}
static void RecordProfile(ProfileMetric& metric, std::uint64_t ticks) {
    metric.count.fetch_add(1, std::memory_order_relaxed);
    metric.totalTicks.fetch_add(ticks, std::memory_order_relaxed);
    std::uint64_t current = metric.maxTicks.load(std::memory_order_relaxed);
    while (current < ticks && !metric.maxTicks.compare_exchange_weak(
        current, ticks, std::memory_order_relaxed, std::memory_order_relaxed)) {}
}
static void ResetProfileMetric(ProfileMetric& metric) {
    metric.count.store(0, std::memory_order_relaxed);
    metric.totalTicks.store(0, std::memory_order_relaxed);
    metric.maxTicks.store(0, std::memory_order_relaxed);
}
static void UpdateProfilePeak(std::atomic<UINT>& peak, UINT value) {
    UINT current = peak.load(std::memory_order_relaxed);
    while (current < value && !peak.compare_exchange_weak(
        current, value, std::memory_order_relaxed, std::memory_order_relaxed)) {}
}
static LONGLONG QpcHns() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!g_qpcFrequency.QuadPart) QueryPerformanceFrequency(&g_qpcFrequency);
    return (now.QuadPart * HNS_PER_SECOND) / g_qpcFrequency.QuadPart;
}
static LONGLONG TimelineHns(LONGLONG absoluteHns) {
    std::lock_guard<std::mutex> lock(g_pauseMutex);
    if (g_paused.load()) return -1;
    LONGLONG value = absoluteHns - g_startQpcHns - g_pauseAccumHns;
    return value < 0 ? 0 : value;
}
static std::wstring ModuleDirectory() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring value(path);
    const size_t slash = value.find_last_of(L"\\/");
    if (slash != std::wstring::npos) value.resize(slash + 1);
    return value;
}
static void ReleaseCaptureSurfaces() {
    if (g_systemSurface) { g_systemSurface->Release(); g_systemSurface = nullptr; }
    if (g_renderSurface) { g_renderSurface->Release(); g_renderSurface = nullptr; }
    g_surfaceDevice = nullptr;
}
static bool EnsureCaptureSurfaces(IDirect3DDevice9* device) {
    if (g_renderSurface && g_systemSurface && g_surfaceDevice == device) return true;
    ReleaseCaptureSurfaces();
    HRESULT hr = device->CreateRenderTarget(g_cfg.width, g_cfg.height, D3DFMT_A8R8G8B8,
        D3DMULTISAMPLE_NONE, 0, FALSE, &g_renderSurface, nullptr);
    if (FAILED(hr)) { SetError("Direct3D could not create the capture render target"); return false; }
    hr = device->CreateOffscreenPlainSurface(g_cfg.width, g_cfg.height, D3DFMT_A8R8G8B8,
        D3DPOOL_SYSTEMMEM, &g_systemSurface, nullptr);
    if (FAILED(hr)) {
        ReleaseCaptureSurfaces();
        SetError("Direct3D could not create the system-memory capture surface");
        return false;
    }
    g_surfaceDevice = device;
    return true;
}
static bool PushVideo(Packet&& packet) {
    std::lock_guard<std::mutex> lock(g_queueMutex);
    if (!g_recording.load()) return false;
    if (g_videoQueue.size() >= 3) {
        ++g_droppedFrames;
        return false;
    }
    g_videoQueue.emplace_back(std::move(packet));
    ++g_videoQueued;
    UpdateProfilePeak(g_profileVideoQueuePeak, static_cast<UINT>(g_videoQueue.size()));
    g_queueCv.notify_one();
    return true;
}
static bool __stdcall SubmitTSDCFrame(void*, const std::uint8_t* bgra,
                                         std::size_t bytes, UINT width, UINT height,
                                         std::int64_t pts100ns) {
    if (!bgra || width != g_cfg.width || height != g_cfg.height ||
        bytes != static_cast<std::size_t>(width) * height * 4u ||
        pts100ns < 0 || !g_recording.load()) {
        return false;
    }

    try {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (!g_recording.load() || g_videoQueue.size() >= 3)
            return false;

        Packet packet{};
        packet.kind = PacketKind::Video;
        packet.time = pts100ns;
        packet.duration = HNS_PER_SECOND / g_cfg.fps;
        packet.bytes.assign(bgra, bgra + bytes);
        g_videoQueue.emplace_back(std::move(packet));
        ++g_videoQueued;
        ++g_writtenFrames;
        UpdateProfilePeak(g_profileVideoQueuePeak, static_cast<UINT>(g_videoQueue.size()));
        g_queueCv.notify_one();
        return true;
    } catch (...) {
        return false;
    }
}

static bool PushAudio(Packet&& packet) {
    std::unique_lock<std::mutex> lock(g_queueMutex);
    const std::uint64_t waitStarted = ProfileQpcNow();
    g_queueCv.wait_for(lock, std::chrono::milliseconds(40), [] {
        return g_audioQueue.size() < 96 || !g_recording.load() || g_audioStop.load();
    });
    const std::uint64_t waitEnded = ProfileQpcNow();
    if (waitEnded >= waitStarted)
        RecordProfile(g_profileAudioQueueWait, waitEnded - waitStarted);
    if (!g_recording.load() || g_audioStop.load() || g_audioQueue.size() >= 96) {
        g_audioDropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_audioQueue.emplace_back(std::move(packet));
    UpdateProfilePeak(g_profileAudioQueuePeak, static_cast<UINT>(g_audioQueue.size()));
    g_queueCv.notify_one();
    return true;
}
static void CaptureFrame(IDirect3DDevice9* device) {
    if (!g_recording.load() || g_paused.load() || !device) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const LONGLONG interval = g_qpcFrequency.QuadPart / static_cast<LONGLONG>(g_cfg.fps);
    if (g_lastCaptureQpc.QuadPart && now.QuadPart - g_lastCaptureQpc.QuadPart < interval) return;
    g_lastCaptureQpc = now;

    if (!EnsureCaptureSurfaces(device)) return;
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) return;
    std::uint64_t stageStarted = ProfileQpcNow();
    HRESULT hr = device->StretchRect(backBuffer, nullptr, g_renderSurface, nullptr, D3DTEXF_LINEAR);
    std::uint64_t stageEnded = ProfileQpcNow();
    if (stageEnded >= stageStarted) RecordProfile(g_profileLegacyStretch, stageEnded - stageStarted);
    backBuffer->Release();
    if (FAILED(hr)) return;
    stageStarted = ProfileQpcNow();
    hr = device->GetRenderTargetData(g_renderSurface, g_systemSurface);
    stageEnded = ProfileQpcNow();
    if (stageEnded >= stageStarted) RecordProfile(g_profileLegacyReadback, stageEnded - stageStarted);
    if (FAILED(hr)) return;

    D3DLOCKED_RECT locked{};
    stageStarted = ProfileQpcNow();
    hr = g_systemSurface->LockRect(&locked, nullptr, D3DLOCK_READONLY);
    stageEnded = ProfileQpcNow();
    if (stageEnded >= stageStarted) RecordProfile(g_profileLegacyLock, stageEnded - stageStarted);
    if (FAILED(hr)) return;
    Packet packet{};
    packet.kind = PacketKind::Video;
    packet.time = TimelineHns(QpcHns());
    packet.duration = HNS_PER_SECOND / g_cfg.fps;
    if (packet.time < 0) {
        g_systemSurface->UnlockRect();
        return;
    }
    const size_t rowBytes = static_cast<size_t>(g_cfg.width) * 4;
    packet.bytes.resize(rowBytes * g_cfg.height);
    const BYTE* source = static_cast<const BYTE*>(locked.pBits);
    stageStarted = ProfileQpcNow();
    for (UINT y = 0; y < g_cfg.height; ++y) {
        memcpy(packet.bytes.data() + static_cast<size_t>(y) * rowBytes,
            source + static_cast<size_t>(y) * locked.Pitch, rowBytes);
    }
    stageEnded = ProfileQpcNow();
    if (stageEnded >= stageStarted) RecordProfile(g_profileLegacyCopy, stageEnded - stageStarted);
    g_systemSurface->UnlockRect();
    if (PushVideo(std::move(packet))) ++g_writtenFrames;
}
static UINT TicksToMicroseconds(std::uint64_t ticks) {
    const LONGLONG frequency = g_qpcFrequency.QuadPart;
    if (frequency <= 0) return 0;
    const long double value = static_cast<long double>(ticks) * 1000000.0L /
                              static_cast<long double>(frequency);
    return static_cast<UINT>(std::min<long double>(value, 4294967295.0L));
}
static double AverageUs(std::uint64_t ticks, std::uint64_t count) {
    if (!count || g_qpcFrequency.QuadPart <= 0) return 0.0;
    return static_cast<double>(ticks) * 1000000.0 /
        static_cast<double>(g_qpcFrequency.QuadPart) / static_cast<double>(count);
}
static double MaximumUs(std::uint64_t ticks) {
    if (g_qpcFrequency.QuadPart <= 0) return 0.0;
    return static_cast<double>(ticks) * 1000000.0 /
        static_cast<double>(g_qpcFrequency.QuadPart);
}
static void WriteProfileHeader(FILE* file) {
    if (!file) return;
    std::fprintf(file,
        "elapsed_s,present_calls,present_interval_avg_us,present_interval_max_us,present_fps_avg,"
        "capture_hook_avg_us,capture_hook_max_us,game_present_avg_us,game_present_max_us,"
        "tsdc_present_avg_us,tsdc_present_max_us,snapshot_stretch_avg_us,stripe_stretch_avg_us,"
        "getrendertargetdata_avg_us,query_getdata_avg_us,query_fence_latency_avg_us,lockrect_avg_us,unlockrect_avg_us,"
        "cpu_copy_avg_us,submit_callback_avg_us,legacy_stretch_avg_us,legacy_readback_avg_us,"
        "legacy_lockrect_avg_us,legacy_cpu_copy_avg_us,make_sample_avg_us,write_sample_avg_us,"
        "finalize_ms,audio_queue_wait_avg_us,video_queue_depth,audio_queue_depth,"
        "video_queue_peak,audio_queue_peak,video_dropped,audio_dropped,tsdc_frames_submitted,"
        "tsdc_frames_dropped\n");
    std::fflush(file);
}
static void WriteProfileRow(FILE* file) {
    if (!file) return;
    const std::uint64_t now = ProfileQpcNow();
    const std::uint64_t started = g_profileStartTicks.load(std::memory_order_relaxed);
    const double elapsed = (now >= started && started != 0)
        ? static_cast<double>(now - started) / static_cast<double>(g_qpcFrequency.QuadPart) : 0.0;
    const auto pCount = g_profilePresentInterval.count.load(std::memory_order_relaxed);
    const auto pTotal = g_profilePresentInterval.totalTicks.load(std::memory_order_relaxed);
    const double pAvg = AverageUs(pTotal, pCount);
    const tsdc::Stats t = g_tsdcCapture.GetStats();
    UINT videoDepth = 0, audioDepth = 0;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        videoDepth = static_cast<UINT>(g_videoQueue.size());
        audioDepth = static_cast<UINT>(g_audioQueue.size());
    }
    const double finalizeMs = AverageUs(
        g_profileFinalize.totalTicks.load(std::memory_order_relaxed),
        g_profileFinalize.count.load(std::memory_order_relaxed)) / 1000.0;
    std::fprintf(file,
        "%.3f,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
        "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
        "%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%u,%u,%u,%llu,%llu\n",
        elapsed,
        static_cast<unsigned long long>(pCount),
        pAvg,
        MaximumUs(g_profilePresentInterval.maxTicks.load(std::memory_order_relaxed)),
        pAvg > 0.0 ? 1000000.0 / pAvg : 0.0,
        AverageUs(g_profileCaptureHook.totalTicks.load(), g_profileCaptureHook.count.load()),
        MaximumUs(g_profileCaptureHook.maxTicks.load()),
        AverageUs(g_profileGamePresent.totalTicks.load(), g_profileGamePresent.count.load()),
        MaximumUs(g_profileGamePresent.maxTicks.load()),
        AverageUs(t.presentWorkTicks, t.presentCalls),
        MaximumUs(t.maxPresentWorkTicks),
        AverageUs(t.snapshotStretchTicks, t.snapshotStretchCalls),
        AverageUs(t.stripeStretchTicks, t.stripeStretchCalls),
        AverageUs(t.getRenderTargetDataTicks, t.getRenderTargetDataCalls),
        AverageUs(t.queryPollTicks, t.queryPollCalls),
        AverageUs(t.queryReadyLatencyTicks, t.queryReadyLatencyCalls),
        AverageUs(t.lockRectTicks, t.lockRectCalls),
        AverageUs(t.unlockRectTicks, t.unlockRectCalls),
        AverageUs(t.cpuCopyTicks, t.cpuCopyCalls),
        AverageUs(t.submitCallbackTicks, t.submitCallbackCalls),
        AverageUs(g_profileLegacyStretch.totalTicks.load(), g_profileLegacyStretch.count.load()),
        AverageUs(g_profileLegacyReadback.totalTicks.load(), g_profileLegacyReadback.count.load()),
        AverageUs(g_profileLegacyLock.totalTicks.load(), g_profileLegacyLock.count.load()),
        AverageUs(g_profileLegacyCopy.totalTicks.load(), g_profileLegacyCopy.count.load()),
        AverageUs(g_profileMakeSample.totalTicks.load(), g_profileMakeSample.count.load()),
        AverageUs(g_profileWriteSample.totalTicks.load(), g_profileWriteSample.count.load()),
        finalizeMs,
        AverageUs(g_profileAudioQueueWait.totalTicks.load(), g_profileAudioQueueWait.count.load()),
        videoDepth, audioDepth,
        g_profileVideoQueuePeak.load(std::memory_order_relaxed),
        g_profileAudioQueuePeak.load(std::memory_order_relaxed),
        g_droppedFrames.load(std::memory_order_relaxed),
        g_audioDropped.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(t.framesSubmitted),
        static_cast<unsigned long long>(t.framesDropped));
    std::fflush(file);
}

static void ShutdownCaptureOnGameThread() {
    if (g_tsdcActive.exchange(false)) {
        const tsdc::Stats stats = g_tsdcCapture.GetStats();
        g_tsdcDroppedFinal.fetch_add(
            static_cast<UINT>(std::min<std::uint64_t>(stats.framesDropped, 0xFFFFFFFFull)));
        g_tsdcLastMaxPresentUs.store(TicksToMicroseconds(stats.maxPresentWorkTicks));
        const std::uint64_t averageTicks = stats.stripesIssued
            ? stats.readbackCallTicks / stats.stripesIssued : 0;
        g_tsdcLastReadbackAvgUs.store(TicksToMicroseconds(averageTicks));
        // Shutdown is deliberately performed only from the D3D9-owning thread.
        // It drains the CPU-copy worker before releasing any locked surfaces.
        g_tsdcCapture.Shutdown();
    }
    ReleaseCaptureSurfaces();
    g_tsdcAttempted.store(false);
}

static void CaptureWithTSDC(IDirect3DDevice9* device) {
    if (!device || !g_recording.load() || g_paused.load()) return;

    if (!g_tsdcAttempted.exchange(true)) {
        tsdc::Config captureConfig{};
        captureConfig.width = g_cfg.width;
        captureConfig.height = g_cfg.height;
        captureConfig.fps = g_cfg.fps;
        captureConfig.stripes = 4;
        if (g_tsdcCapture.Initialize(device, captureConfig, &SubmitTSDCFrame, nullptr)) {
            g_tsdcActive.store(true);
            SetError("");
        } else {
            // Keep a compatibility route for devices lacking D3D9 event queries
            // or the required render-target/readback format support.
            SetError("TSDC initialization was unavailable; using legacy D3D9 capture fallback");
        }
    }

    if (g_tsdcActive.load()) {
        IDirect3DSurface9* backBuffer = nullptr;
        if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) {
            const LONGLONG pts = TimelineHns(QpcHns());
            if (pts >= 0)
                g_tsdcCapture.OnPresent(backBuffer, pts);
            backBuffer->Release();
        }
    } else {
        CaptureFrame(device);
    }
}

static void FinishStopOnGameThread() {
    ShutdownCaptureOnGameThread();
    g_paused.store(false);
    g_audioStop.store(true);
    g_recording.store(false);
    g_stopRequested.store(false);
    g_queueCv.notify_all();
}

static HRESULT WINAPI HookPresent(IDirect3DDevice9* device, const RECT* source, const RECT* target,
    HWND window, const RGNDATA* dirty) {
    const bool profile = g_profileActive.load(std::memory_order_relaxed);
    const std::uint64_t hookStarted = profile ? ProfileQpcNow() : 0;
    if (profile) {
        const std::uint64_t previous = g_profileLastPresentTicks.exchange(
            hookStarted, std::memory_order_relaxed);
        if (previous != 0 && hookStarted >= previous)
            RecordProfile(g_profilePresentInterval, hookStarted - previous);
    }

    DWORD noThread = 0;
    g_presentThreadId.compare_exchange_strong(noThread, GetCurrentThreadId());
    const bool stopRequested = g_stopRequested.load();
    const bool failedOrStopped = !g_recording.load() &&
        (g_tsdcActive.load() || g_tsdcAttempted.load() || g_surfaceDevice != nullptr);

    if (stopRequested || failedOrStopped) {
        FinishStopOnGameThread();
    } else if (g_recording.load() && !g_paused.load()) {
        const std::uint64_t captureStarted = profile ? ProfileQpcNow() : 0;
        CaptureWithTSDC(device);
        if (profile) {
            const std::uint64_t captureEnded = ProfileQpcNow();
            if (captureEnded >= captureStarted)
                RecordProfile(g_profileCaptureHook, captureEnded - captureStarted);
        }
    }
    const std::uint64_t presentStarted = profile ? ProfileQpcNow() : 0;
    const HRESULT result = g_originalPresent(device, source, target, window, dirty);
    if (profile) {
        const std::uint64_t presentEnded = ProfileQpcNow();
        if (presentEnded >= presentStarted)
            RecordProfile(g_profileGamePresent, presentEnded - presentStarted);
    }
    return result;
}

static HRESULT WINAPI HookReset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params) {
    DWORD noThread = 0;
    g_presentThreadId.compare_exchange_strong(noThread, GetCurrentThreadId());
    // All D3D9 resources are released on the thread that owns the device.
    ShutdownCaptureOnGameThread();
    return g_originalReset(device, params);
}
static DWORD WINAPI InitializeD3DHook(void*) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SAMPRecorderD3D9Init";
    RegisterClassW(&wc);
    HWND window = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPED,
        0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) { SetError("Could not create Direct3D initialization window"); return 0; }
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) { DestroyWindow(window); SetError("Direct3DCreate9 failed"); return 0; }
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = window;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    IDirect3DDevice9* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device);
    if (FAILED(hr)) hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device);
    if (FAILED(hr) || !device) {
        d3d->Release(); DestroyWindow(window);
        SetError("Could not create a Direct3D9 device for hook initialization");
        return 0;
    }
    void** vtable = *reinterpret_cast<void***>(device);
    MH_STATUS status = MH_Initialize();
    if (status == MH_OK || status == MH_ERROR_ALREADY_INITIALIZED) {
        status = MH_CreateHook(vtable[17], &HookPresent, reinterpret_cast<void**>(&g_originalPresent));
        if (status == MH_OK) status = MH_CreateHook(vtable[16], &HookReset, reinterpret_cast<void**>(&g_originalReset));
        if (status == MH_OK) status = MH_EnableHook(MH_ALL_HOOKS);
    }
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    if (status != MH_OK) { SetError("MinHook could not install the Direct3D9 hooks"); return 0; }
    QueryPerformanceFrequency(&g_qpcFrequency);
    g_hookReady = true;
    return 0;
}

static bool ReadWaveFormat(WAVEFORMATEX* format, AudioFormat& result) {
    if (!format) return false;
    bool isFloat = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    bool isPcm = format->wFormatTag == WAVE_FORMAT_PCM;
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
        isFloat = extended->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        isPcm = extended->SubFormat == KSDATAFORMAT_SUBTYPE_PCM;
    }
    if ((!isFloat && !isPcm) || (isFloat && format->wBitsPerSample != 32) ||
        (isPcm && format->wBitsPerSample != 16 && format->wBitsPerSample != 24 && format->wBitsPerSample != 32)) return false;
    if ((format->nSamplesPerSec != 44100 && format->nSamplesPerSec != 48000) ||
        format->nChannels < 1 || format->nChannels > 8 || !format->nBlockAlign) return false;
    result.rate = format->nSamplesPerSec;
    result.channels = format->nChannels;
    result.bits = format->wBitsPerSample;
    result.blockAlign = format->nBlockAlign;
    result.isFloat = isFloat;
    result.valid = true;
    return true;
}
static float ReadAudioValue(const BYTE* frame, UINT channel) {
    const BYTE* sample = frame + static_cast<size_t>(channel) * (g_audioFormat.bits / 8);
    if (g_audioFormat.isFloat) {
        float value = 0.0f;
        memcpy(&value, sample, sizeof(float));
        return std::max(-1.0f, std::min(1.0f, value));
    }
    if (g_audioFormat.bits == 16) {
        int16_t value = 0; memcpy(&value, sample, sizeof(value));
        return static_cast<float>(value) / 32768.0f;
    }
    if (g_audioFormat.bits == 24) {
        int32_t value = static_cast<int32_t>(sample[0]) |
            (static_cast<int32_t>(sample[1]) << 8) | (static_cast<int32_t>(sample[2]) << 16);
        if (value & 0x800000) value |= ~0xFFFFFF;
        return static_cast<float>(value) / 8388608.0f;
    }
    int32_t value = 0; memcpy(&value, sample, sizeof(value));
    return static_cast<float>(static_cast<double>(value) / 2147483648.0);
}
static int16_t ToPcm16(float value) {
    value = std::max(-1.0f, std::min(1.0f, value));
    const int scaled = static_cast<int>(std::lrint(value * 32767.0f));
    return static_cast<int16_t>(std::max(-32768, std::min(32767, scaled)));
}
static void AudioCaptureMain() {
    HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* endpoint = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint);
    if (SUCCEEDED(hr)) hr = endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(&client));
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mixFormat);
    if (SUCCEEDED(hr) && !ReadWaveFormat(mixFormat, g_audioFormat)) {
        hr = E_INVALIDARG;
        SetError("Windows audio format is unsupported. Use 44.1 or 48 kHz playback with PCM or 32-bit float.");
    }
    if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK, 10000000, 0, mixFormat, nullptr);
    if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioCaptureClient),
        reinterpret_cast<void**>(&capture));
    if (mixFormat) CoTaskMemFree(mixFormat);
    if (enumerator) enumerator->Release();
    if (endpoint) endpoint->Release();

    g_audioInitOk = SUCCEEDED(hr) && client && capture;
    if (!g_audioInitOk && GetError().empty()) SetError("WASAPI loopback could not initialize the default playback device");
    if (g_audioReadyEvent) SetEvent(g_audioReadyEvent);
    if (g_audioInitOk && g_audioGoEvent) WaitForSingleObject(g_audioGoEvent, INFINITE);
    if (g_audioInitOk && !g_audioStop.load() && g_recording.load()) {
        hr = client->Start();
        if (FAILED(hr)) { g_audioInitOk = false; SetError("WASAPI could not start audio capture"); }
    }

    while (g_audioInitOk && !g_audioStop.load() && g_recording.load() && capture) {
        UINT32 packetFrames = 0;
        if (FAILED(capture->GetNextPacketSize(&packetFrames))) break;
        if (!packetFrames) { Sleep(4); continue; }
        while (packetFrames && !g_audioStop.load() && g_recording.load()) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePosition = 0, qpcPosition = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
            if (FAILED(hr)) break;
            if (frames && !g_paused.load()) {
                Packet packet{};
                packet.kind = PacketKind::Audio;
                const LONGLONG absoluteTime = qpcPosition ? static_cast<LONGLONG>(qpcPosition) : QpcHns();
                packet.time = TimelineHns(absoluteTime);
                packet.duration = static_cast<LONGLONG>(frames) * HNS_PER_SECOND / g_audioFormat.rate;
                packet.bytes.resize(static_cast<size_t>(frames) * 4);
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    memset(packet.bytes.data(), 0, packet.bytes.size());
                } else if (data && packet.time >= 0) {
                    int16_t* output = reinterpret_cast<int16_t*>(packet.bytes.data());
                    for (UINT i = 0; i < frames; ++i) {
                        const BYTE* sourceFrame = data + static_cast<size_t>(i) * g_audioFormat.blockAlign;
                        const float left = ReadAudioValue(sourceFrame, 0);
                        const float right = g_audioFormat.channels == 1 ? left : ReadAudioValue(sourceFrame, 1);
                        output[i * 2] = ToPcm16(left);
                        output[i * 2 + 1] = ToPcm16(right);
                    }
                } else {
                    memset(packet.bytes.data(), 0, packet.bytes.size());
                }
                if (packet.time >= 0) PushAudio(std::move(packet));
            }
            capture->ReleaseBuffer(frames);
            if (FAILED(capture->GetNextPacketSize(&packetFrames))) break;
        }
    }
    if (client) { client->Stop(); client->Release(); }
    if (capture) capture->Release();
    if (SUCCEEDED(comResult)) CoUninitialize();
}

static HRESULT CreateVideoTypes(IMFSinkWriter* writer, DWORD& streamIndex) {
    ComPtr<IMFMediaType> outputType;
    HRESULT hr = MFCreateMediaType(&outputType);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video))) return hr;
    if (FAILED(hr = outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AVG_BITRATE, g_cfg.bitrate * 1000))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) return hr;
    if (FAILED(hr = MFSetAttributeSize(outputType.Get(), MF_MT_FRAME_SIZE, g_cfg.width, g_cfg.height))) return hr;
    if (FAILED(hr = MFSetAttributeRatio(outputType.Get(), MF_MT_FRAME_RATE, g_cfg.fps, 1))) return hr;
    if (FAILED(hr = MFSetAttributeRatio(outputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1))) return hr;
    if (FAILED(hr = writer->AddStream(outputType.Get(), &streamIndex))) return hr;

    ComPtr<IMFMediaType> inputType;
    if (FAILED(hr = MFCreateMediaType(&inputType))) return hr;
    if (FAILED(hr = inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video))) return hr;
    if (FAILED(hr = inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) return hr;
    if (FAILED(hr = MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, g_cfg.width, g_cfg.height))) return hr;
    if (FAILED(hr = MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, g_cfg.fps, 1))) return hr;
    if (FAILED(hr = MFSetAttributeRatio(inputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_DEFAULT_STRIDE, g_cfg.width * 4))) return hr;
    return writer->SetInputMediaType(streamIndex, inputType.Get(), nullptr);
}
static HRESULT CreateAudioTypes(IMFSinkWriter* writer, DWORD& streamIndex) {
    ComPtr<IMFMediaType> outputType;
    HRESULT hr = MFCreateMediaType(&outputType);
    if (FAILED(hr)) return hr;
    if (FAILED(hr = outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio))) return hr;
    if (FAILED(hr = outputType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, g_audioFormat.rate))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000))) return hr;
    if (FAILED(hr = outputType->SetUINT32(MF_MT_AVG_BITRATE, 128000))) return hr;
    outputType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (FAILED(hr = writer->AddStream(outputType.Get(), &streamIndex))) return hr;

    ComPtr<IMFMediaType> inputType;
    if (FAILED(hr = MFCreateMediaType(&inputType))) return hr;
    if (FAILED(hr = inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio))) return hr;
    if (FAILED(hr = inputType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, g_audioFormat.rate))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4))) return hr;
    if (FAILED(hr = inputType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, g_audioFormat.rate * 4))) return hr;
    inputType->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    inputType->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    return writer->SetInputMediaType(streamIndex, inputType.Get(), nullptr);
}
static HRESULT MakeSample(const Packet& packet, IMFSample** sampleOut) {
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(packet.bytes.size()), &buffer);
    if (FAILED(hr)) return hr;
    BYTE* destination = nullptr;
    DWORD maxLength = 0, currentLength = 0;
    if (FAILED(hr = buffer->Lock(&destination, &maxLength, &currentLength))) return hr;
    memcpy(destination, packet.bytes.data(), packet.bytes.size());
    buffer->Unlock();
    if (FAILED(hr = buffer->SetCurrentLength(static_cast<DWORD>(packet.bytes.size())))) return hr;
    ComPtr<IMFSample> sample;
    if (FAILED(hr = MFCreateSample(&sample))) return hr;
    if (FAILED(hr = sample->AddBuffer(buffer.Get()))) return hr;
    if (FAILED(hr = sample->SetSampleTime(packet.time))) return hr;
    if (FAILED(hr = sample->SetSampleDuration(packet.duration))) return hr;
    *sampleOut = sample.Detach();
    return S_OK;
}
static void WriterMain() {
    HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = MFStartup(MF_VERSION);
    const bool mfStarted = SUCCEEDED(hr);
    ComPtr<IMFSinkWriter> sinkWriter;
    DWORD videoStream = 0, audioStream = 0;
    bool ready = SUCCEEDED(hr);
    if (ready) {
        ComPtr<IMFAttributes> attributes;
        hr = MFCreateAttributes(&attributes, 1);
        if (SUCCEEDED(hr)) attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(g_outputPath.c_str(), nullptr, attributes.Get(), &sinkWriter);
        if (SUCCEEDED(hr)) hr = CreateVideoTypes(sinkWriter.Get(), videoStream);
        if (SUCCEEDED(hr) && g_cfg.audio) hr = CreateAudioTypes(sinkWriter.Get(), audioStream);
        if (SUCCEEDED(hr)) hr = sinkWriter->BeginWriting();
        ready = SUCCEEDED(hr);
    }
    g_writerInitOk = ready;
    if (!ready) SetError("Media Foundation could not initialize H.264/AAC MP4 encoding (HRESULT " + std::to_string(static_cast<unsigned long>(hr)) + ")");
    if (g_writerReadyEvent) SetEvent(g_writerReadyEvent);
    if (ready && g_writerGoEvent) WaitForSingleObject(g_writerGoEvent, INFINITE);

    FILE* profileFile = nullptr;
    if (ready && !g_profilePath.empty()) {
        _wfopen_s(&profileFile, g_profilePath.c_str(), L"wt");
        if (profileFile) WriteProfileHeader(profileFile);
    }
    auto nextProfileWrite = std::chrono::steady_clock::now() + std::chrono::seconds(1);

    if (ready) {
        for (;;) {
            Packet packet{};
            bool havePacket = false;
            {
                std::unique_lock<std::mutex> lock(g_queueMutex);
                g_queueCv.wait_until(lock, nextProfileWrite, [] {
                    return !g_videoQueue.empty() || !g_audioQueue.empty() || !g_recording.load();
                });
                if (g_videoQueue.empty() && g_audioQueue.empty() && !g_recording.load()) break;
                if (!g_videoQueue.empty() && !g_audioQueue.empty()) {
                    if (g_audioQueue.front().time <= g_videoQueue.front().time) {
                        packet = std::move(g_audioQueue.front()); g_audioQueue.pop_front();
                    } else {
                        packet = std::move(g_videoQueue.front()); g_videoQueue.pop_front(); --g_videoQueued;
                    }
                    havePacket = true;
                } else if (!g_audioQueue.empty()) {
                    packet = std::move(g_audioQueue.front()); g_audioQueue.pop_front();
                    havePacket = true;
                } else if (!g_videoQueue.empty()) {
                    packet = std::move(g_videoQueue.front()); g_videoQueue.pop_front(); --g_videoQueued;
                    havePacket = true;
                }
            }
            g_queueCv.notify_all();

            if (profileFile && std::chrono::steady_clock::now() >= nextProfileWrite) {
                WriteProfileRow(profileFile);
                nextProfileWrite = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
            if (!havePacket) continue;

            ComPtr<IMFSample> sample;
            std::uint64_t stageStarted = ProfileQpcNow();
            hr = MakeSample(packet, &sample);
            std::uint64_t stageEnded = ProfileQpcNow();
            if (stageEnded >= stageStarted) RecordProfile(g_profileMakeSample, stageEnded - stageStarted);
            if (SUCCEEDED(hr)) {
                const DWORD stream = packet.kind == PacketKind::Video ? videoStream : audioStream;
                stageStarted = ProfileQpcNow();
                hr = sinkWriter->WriteSample(stream, sample.Get());
                stageEnded = ProfileQpcNow();
                if (stageEnded >= stageStarted) RecordProfile(g_profileWriteSample, stageEnded - stageStarted);
            }
            if (FAILED(hr)) {
                SetError("Media Foundation failed while writing a sample (HRESULT " + std::to_string(static_cast<unsigned long>(hr)) + ")");
                g_writerFailed = true;
                g_recording = false;
                g_audioStop = true;
                g_queueCv.notify_all();
                break;
            }
        }
        const std::uint64_t finalizeStarted = ProfileQpcNow();
        HRESULT finishResult = sinkWriter->Finalize();
        const std::uint64_t finalizeEnded = ProfileQpcNow();
        if (finalizeEnded >= finalizeStarted)
            RecordProfile(g_profileFinalize, finalizeEnded - finalizeStarted);
        if (FAILED(finishResult)) SetError("MP4 finalization failed (HRESULT " + std::to_string(static_cast<unsigned long>(finishResult)) + ")");
    }
    if (profileFile) {
        WriteProfileRow(profileFile);
        std::fclose(profileFile);
    }
    g_profileActive.store(false, std::memory_order_relaxed);
    sinkWriter.Reset();
    if (mfStarted) MFShutdown();
    if (SUCCEEDED(comResult)) CoUninitialize();
}
static void CloseSyncEvents() {
    if (g_audioReadyEvent) { CloseHandle(g_audioReadyEvent); g_audioReadyEvent = nullptr; }
    if (g_audioGoEvent) { CloseHandle(g_audioGoEvent); g_audioGoEvent = nullptr; }
    if (g_writerReadyEvent) { CloseHandle(g_writerReadyEvent); g_writerReadyEvent = nullptr; }
    if (g_writerGoEvent) { CloseHandle(g_writerGoEvent); g_writerGoEvent = nullptr; }
}
static void FailedStartCleanup() {
    g_recording = false;
    g_profileActive.store(false, std::memory_order_relaxed);
    g_audioStop = true;
    g_stopRequested = false;
    g_tsdcAttempted = false;
    if (g_audioGoEvent) SetEvent(g_audioGoEvent);
    if (g_writerGoEvent) SetEvent(g_writerGoEvent);
    g_queueCv.notify_all();
    if (g_audioThread.joinable()) g_audioThread.join();
    if (g_writerThread.joinable()) g_writerThread.join();
    CloseSyncEvents();
    ReleaseCaptureSurfaces();
}
static bool StartRecorder(const Config& requested) {
    if (g_recording.load()) { SetError("Recorder is already running"); return false; }
    if (g_tsdcActive.load() || g_stopRequested.load()) {
        SetError("The previous capture session is still shutting down");
        return false;
    }
    if (g_audioThread.joinable()) g_audioThread.join();
    if (g_writerThread.joinable()) g_writerThread.join();
    CloseSyncEvents();
    g_tsdcAttempted.store(false);
    if (!g_hookReady.load()) { SetError("Direct3D9 capture hook is not ready yet"); return false; }
    g_cfg = requested;
    g_cfg.width = std::max<UINT>(320, std::min<UINT>(1920, g_cfg.width)) & ~1U;
    g_cfg.height = std::max<UINT>(240, std::min<UINT>(1080, g_cfg.height)) & ~1U;
    g_cfg.fps = std::max<UINT>(10, std::min<UINT>(60, g_cfg.fps));
    g_cfg.bitrate = std::max<UINT>(300, std::min<UINT>(20000, g_cfg.bitrate));
    g_droppedFrames = 0;
    g_writtenFrames = 0;
    g_videoQueued = 0;
    g_audioDropped.store(0, std::memory_order_relaxed);
    g_profileVideoQueuePeak.store(0, std::memory_order_relaxed);
    g_profileAudioQueuePeak.store(0, std::memory_order_relaxed);
    ResetProfileMetric(g_profilePresentInterval);
    ResetProfileMetric(g_profileCaptureHook);
    ResetProfileMetric(g_profileGamePresent);
    ResetProfileMetric(g_profileLegacyStretch);
    ResetProfileMetric(g_profileLegacyReadback);
    ResetProfileMetric(g_profileLegacyLock);
    ResetProfileMetric(g_profileLegacyCopy);
    ResetProfileMetric(g_profileMakeSample);
    ResetProfileMetric(g_profileWriteSample);
    ResetProfileMetric(g_profileFinalize);
    ResetProfileMetric(g_profileAudioQueueWait);
    g_profileLastPresentTicks.store(0, std::memory_order_relaxed);
    g_profileStartTicks.store(0, std::memory_order_relaxed);
    g_profileActive.store(false, std::memory_order_relaxed);
    g_tsdcDroppedFinal = 0;
    g_tsdcLastMaxPresentUs = 0;
    g_tsdcLastReadbackAvgUs = 0;
    g_stopRequested = false;
    g_tsdcAttempted = false;
    g_writerFailed = false;
    g_audioInitOk = false;
    g_writerInitOk = false;
    g_audioStop = false;
    g_paused = false;
    g_audioFormat = AudioFormat{};
    g_lastCaptureQpc.QuadPart = 0;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        g_videoQueue.clear();
        g_audioQueue.clear();
    }
    SetError("");

    SYSTEMTIME st{}; GetLocalTime(&st);
    std::wstringstream filename;
    filename << L"SA-MP_" << std::setfill(L'0') << std::setw(4) << st.wYear
        << std::setw(2) << st.wMonth << std::setw(2) << st.wDay << L"_"
        << std::setw(2) << st.wHour << std::setw(2) << st.wMinute << std::setw(2) << st.wSecond << L".mp4";
    g_outputPath = g_gameDirectory + L"Recordings\\" + filename.str();
    g_profilePath = g_outputPath;
    const size_t extension = g_profilePath.find_last_of(L'.');
    if (extension != std::wstring::npos) g_profilePath.resize(extension);
    g_profilePath += L".profile.csv";
    CreateDirectoryW((g_gameDirectory + L"Recordings").c_str(), nullptr);

    g_writerReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_writerGoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_writerReadyEvent || !g_writerGoEvent) { SetError("Could not create encoder synchronization events"); FailedStartCleanup(); return false; }
    if (g_cfg.audio) {
        g_audioReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_audioGoEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_audioReadyEvent || !g_audioGoEvent) { SetError("Could not create audio synchronization events"); FailedStartCleanup(); return false; }
        g_audioThread = std::thread(AudioCaptureMain);
        if (WaitForSingleObject(g_audioReadyEvent, 8000) != WAIT_OBJECT_0 || !g_audioInitOk.load()) {
            if (GetError().empty()) SetError("Audio capture initialization timed out");
            FailedStartCleanup(); return false;
        }
    }

    g_writerThread = std::thread(WriterMain);
    if (WaitForSingleObject(g_writerReadyEvent, 15000) != WAIT_OBJECT_0 || !g_writerInitOk.load()) {
        if (GetError().empty()) SetError("Media Foundation encoder initialization timed out");
        FailedStartCleanup(); return false;
    }

    LARGE_INTEGER qpf{}; QueryPerformanceFrequency(&qpf); g_qpcFrequency = qpf;
    g_startQpcHns = QpcHns();
    g_pauseAccumHns = 0;
    g_profileStartTicks.store(ProfileQpcNow(), std::memory_order_relaxed);
    g_profileLastPresentTicks.store(0, std::memory_order_relaxed);
    g_profileActive.store(true, std::memory_order_relaxed);
    g_recording = true;
    if (g_writerGoEvent) SetEvent(g_writerGoEvent);
    if (g_audioGoEvent) SetEvent(g_audioGoEvent);
    return true;
}
static void StopRecorder() {
    const DWORD ownerThread = g_presentThreadId.load();
    const bool onDeviceThread = ownerThread != 0 && ownerThread == GetCurrentThreadId();

    if (g_recording.load()) {
        g_stopRequested.store(true);
        if (!onDeviceThread)
            return;
        // The usual MoonLoader call is on the game's render thread. In that case
        // it is safe to drain and release D3D9 resources immediately here.
        FinishStopOnGameThread();
    } else if (onDeviceThread &&
               (g_tsdcActive.load() || g_tsdcAttempted.load() || g_surfaceDevice != nullptr)) {
        FinishStopOnGameThread();
    }

    // Stop requests made on a non-device thread are completed by the next Present;
    // their joinable threads are joined by the next StartRecorder call.
    if (onDeviceThread) {
        if (g_audioThread.joinable()) g_audioThread.join();
        g_queueCv.notify_all();
        if (g_writerThread.joinable()) g_writerThread.join();
        CloseSyncEvents();
    }
}

extern "C" __declspec(dllexport) int __cdecl Recorder_Start(int width, int height, int fps, int bitrate, int audio) {
    Config value{};
    value.width = static_cast<UINT>(width);
    value.height = static_cast<UINT>(height);
    value.fps = static_cast<UINT>(fps);
    value.bitrate = static_cast<UINT>(bitrate);
    value.audio = audio != 0;
    return StartRecorder(value) ? 1 : 0;
}
extern "C" __declspec(dllexport) void __cdecl Recorder_Stop() { StopRecorder(); }
extern "C" __declspec(dllexport) void __cdecl Recorder_Pause(int pause) {
    std::lock_guard<std::mutex> lock(g_pauseMutex);
    if (!g_recording.load()) return;
    if (pause && !g_paused.load()) {
        g_pauseStartHns = QpcHns();
        g_paused = true;
    } else if (!pause && g_paused.load()) {
        g_pauseAccumHns += QpcHns() - g_pauseStartHns;
        g_paused = false;
    }
}
extern "C" __declspec(dllexport) int __cdecl Recorder_IsReady() { return g_hookReady.load() ? 1 : 0; }
extern "C" __declspec(dllexport) int __cdecl Recorder_IsRecording() { return g_recording.load() ? 1 : 0; }
extern "C" __declspec(dllexport) int __cdecl Recorder_IsPaused() { return g_paused.load() ? 1 : 0; }
extern "C" __declspec(dllexport) unsigned int __cdecl Recorder_GetDropped() {
    UINT total = g_droppedFrames.load() + g_tsdcDroppedFinal.load();
    if (g_tsdcActive.load()) {
        const tsdc::Stats stats = g_tsdcCapture.GetStats();
        total += static_cast<UINT>(std::min<std::uint64_t>(stats.framesDropped, 0xFFFFFFFFull));
    }
    return total;
}
extern "C" __declspec(dllexport) int __cdecl Recorder_IsTSDC() {
    return g_tsdcActive.load() ? 1 : 0;
}
extern "C" __declspec(dllexport) unsigned int __cdecl Recorder_GetTSDCMaxPresentUs() {
    if (g_tsdcActive.load())
        return TicksToMicroseconds(g_tsdcCapture.GetStats().maxPresentWorkTicks);
    return g_tsdcLastMaxPresentUs.load();
}
extern "C" __declspec(dllexport) unsigned int __cdecl Recorder_GetTSDCReadbackAvgUs() {
    if (g_tsdcActive.load()) {
        const tsdc::Stats stats = g_tsdcCapture.GetStats();
        const std::uint64_t averageTicks = stats.stripesIssued
            ? stats.readbackCallTicks / stats.stripesIssued : 0;
        return TicksToMicroseconds(averageTicks);
    }
    return g_tsdcLastReadbackAvgUs.load();
}
extern "C" __declspec(dllexport) unsigned int __cdecl Recorder_GetWritten() { return g_writtenFrames.load(); }
extern "C" __declspec(dllexport) long long __cdecl Recorder_GetElapsedMs() {
    if (!g_recording.load()) return 0;
    std::lock_guard<std::mutex> lock(g_pauseMutex);
    const LONGLONG absolute = g_paused.load() ? g_pauseStartHns : QpcHns();
    const LONGLONG time = absolute - g_startQpcHns - g_pauseAccumHns;
    return time > 0 ? time / 10000 : 0;
}
extern "C" __declspec(dllexport) void __cdecl Recorder_GetLastError(char* output, int length) {
    if (!output || length <= 0) return;
    const std::string value = GetError();
    strncpy_s(output, static_cast<size_t>(length), value.c_str(), _TRUNCATE);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        g_gameDirectory = ModuleDirectory();
        DisableThreadLibraryCalls(instance);
        HANDLE thread = CreateThread(nullptr, 0, InitializeD3DHook, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_recording = false;
        g_audioStop = true;
        if (g_hookReady.load()) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
        }
    }
    return TRUE;
}
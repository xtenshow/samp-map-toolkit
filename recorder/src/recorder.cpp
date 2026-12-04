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
// Legacy/compatibility capture: a small ring of readback slots. A slot is filled
// (StretchRect + GetRenderTargetData + event query) on one Present and only
// locked on a later Present once the GPU has finished, so LockRect never has to wait.
static constexpr UINT kLegacySlots = 3;
struct LegacySlot {
    IDirect3DSurface9* render = nullptr;
    IDirect3DSurface9* system = nullptr;
    IDirect3DQuery9* query = nullptr;
    LONGLONG pts = 0;
};
static LegacySlot g_legacySlots[kLegacySlots];
static UINT g_legacyWrite = 0;
static UINT g_legacyRead = 0;
static UINT g_legacyPending = 0;
static IDirect3DDevice9* g_surfaceDevice = nullptr;
static std::atomic<bool> g_useTSDC{false};          // TSDC is opt-in (experimental)
static std::atomic<std::uint64_t> g_legacyNotReady{0};
static std::atomic<std::uint64_t> g_legacyRingFull{0};
static std::atomic<UINT> g_tsdcFailStep{0};
static std::atomic<UINT> g_tsdcFailHr{0};
static tsdc::Capture g_tsdcCapture;
static std::atomic<bool> g_tsdcActive{false};
static std::atomic<bool> g_tsdcAttempted{false};
static std::atomic<bool> g_stopRequested{false};
// Set only while the TSDC worker is draining at Stop/Reset. In that phase its
// callback may wait briefly for the writer to make queue/pool space; it never
// blocks the game's Present thread.
static std::atomic<bool> g_captureDrainMode{false};
static std::atomic<DWORD> g_presentThreadId{0};
static std::atomic<UINT> g_tsdcDroppedFinal{0};
static std::atomic<UINT> g_tsdcLastMaxPresentUs{0};
static std::atomic<UINT> g_tsdcLastReadbackAvgUs{0};
static std::vector<BYTE> g_lastFrame;
// Pre-allocated BGRA frame buffers recycled between TSDC, the video queue and the
// writer thread (guarded by g_queueMutex). Avoids a multi-MB allocation per frame.
static std::vector<std::vector<BYTE>> g_framePool;
static std::size_t g_frameBytes = 0;
static constexpr std::size_t kFramePoolSize = 6;
static constexpr std::size_t kVideoQueueCapacity = 3;
static std::atomic<UINT> g_audioDropped{0};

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
    for (UINT i = 0; i < kLegacySlots; ++i) {
        LegacySlot& slot = g_legacySlots[i];
        if (slot.query) { slot.query->Release(); slot.query = nullptr; }
        if (slot.system) { slot.system->Release(); slot.system = nullptr; }
        if (slot.render) { slot.render->Release(); slot.render = nullptr; }
        slot.pts = 0;
    }
    g_legacyWrite = g_legacyRead = g_legacyPending = 0;
    g_surfaceDevice = nullptr;
}
static bool EnsureCaptureSurfaces(IDirect3DDevice9* device) {
    if (g_legacySlots[0].render && g_legacySlots[0].system && g_surfaceDevice == device) return true;
    ReleaseCaptureSurfaces();
    for (UINT i = 0; i < kLegacySlots; ++i) {
        LegacySlot& slot = g_legacySlots[i];
        HRESULT hr = device->CreateRenderTarget(g_cfg.width, g_cfg.height, D3DFMT_A8R8G8B8,
            D3DMULTISAMPLE_NONE, 0, FALSE, &slot.render, nullptr);
        if (FAILED(hr)) { ReleaseCaptureSurfaces(); SetError("Direct3D could not create the capture render target"); return false; }
        hr = device->CreateOffscreenPlainSurface(g_cfg.width, g_cfg.height, D3DFMT_A8R8G8B8,
            D3DPOOL_SYSTEMMEM, &slot.system, nullptr);
        if (FAILED(hr)) { ReleaseCaptureSurfaces(); SetError("Direct3D could not create the system-memory capture surface"); return false; }
        // Optional: without an event query we still avoid blocking via D3DLOCK_DONOTWAIT.
        if (FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &slot.query))) slot.query = nullptr;
    }
    g_surfaceDevice = device;
    return true;
}
static bool PushVideo(Packet&& packet) {
    std::lock_guard<std::mutex> lock(g_queueMutex);
    if (!g_recording.load()) return false;
    if (g_videoQueue.size() >= kVideoQueueCapacity) {
        ++g_droppedFrames;
        return false;
    }
    g_videoQueue.emplace_back(std::move(packet));
    ++g_videoQueued;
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
        std::unique_lock<std::mutex> lock(g_queueMutex);
        auto hasRoom = [] {
            return g_videoQueue.size() < kVideoQueueCapacity ||
                   !g_recording.load() || g_writerFailed.load();
        };
        if (g_captureDrainMode.load(std::memory_order_acquire) && !hasRoom())
            g_queueCv.wait_for(lock, std::chrono::milliseconds(1800), hasRoom);
        if (!g_recording.load() || g_writerFailed.load() ||
            g_videoQueue.size() >= kVideoQueueCapacity)
            return false;

        Packet packet{};
        packet.kind = PacketKind::Video;
        packet.time = pts100ns;
        packet.duration = HNS_PER_SECOND / g_cfg.fps;
        packet.bytes.assign(bgra, bgra + bytes);
        g_videoQueue.emplace_back(std::move(packet));
        ++g_videoQueued;
        ++g_writtenFrames;
        g_queueCv.notify_one();
        return true;
    } catch (...) {
        return false;
    }
}

static void SeedFramePool() {
    std::lock_guard<std::mutex> lock(g_queueMutex);
    g_framePool.clear();
    g_frameBytes = static_cast<std::size_t>(g_cfg.width) * g_cfg.height * 4u;
    try {
        for (std::size_t i = 0; i < kFramePoolSize; ++i) {
            std::vector<BYTE> buffer;
            buffer.resize(g_frameBytes);
            g_framePool.emplace_back(std::move(buffer));
        }
    } catch (...) {
        g_framePool.clear(); // TSDC falls back to the copying callback
    }
}
static void RecycleFrameBuffer(std::vector<BYTE>&& bytes) {
    if (bytes.size() != g_frameBytes) return;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (g_framePool.size() < kFramePoolSize + 2)
            g_framePool.emplace_back(std::move(bytes));
    }
    // A draining TSDC swap callback may be waiting for a recycled spare buffer.
    g_queueCv.notify_all();
}
static bool __stdcall SubmitTSDCFrameSwap(void*, std::vector<std::uint8_t>& frame,
                                          UINT width, UINT height, std::int64_t pts100ns) {
    if (width != g_cfg.width || height != g_cfg.height || pts100ns < 0 ||
        frame.size() != static_cast<std::size_t>(width) * height * 4u ||
        !g_recording.load()) {
        return false;
    }
    try {
        std::unique_lock<std::mutex> lock(g_queueMutex);
        auto hasRoom = [] {
            return (g_videoQueue.size() < kVideoQueueCapacity && !g_framePool.empty()) ||
                   !g_recording.load() || g_writerFailed.load();
        };
        if (g_captureDrainMode.load(std::memory_order_acquire) && !hasRoom())
            g_queueCv.wait_for(lock, std::chrono::milliseconds(1800), hasRoom);
        if (!g_recording.load() || g_writerFailed.load() ||
            g_videoQueue.size() >= kVideoQueueCapacity || g_framePool.empty() ||
            g_framePool.back().size() != frame.size())
            return false;

        Packet packet{};
        packet.kind = PacketKind::Video;
        packet.time = pts100ns;
        packet.duration = HNS_PER_SECOND / g_cfg.fps;
        packet.bytes = std::move(frame);
        frame = std::move(g_framePool.back());
        g_framePool.pop_back();
        g_videoQueue.emplace_back(std::move(packet));
        ++g_videoQueued;
        ++g_writtenFrames;
        g_queueCv.notify_one();
        return true;
    } catch (...) {
        return false;
    }
}

static bool PushAudio(Packet&& packet) {
    std::unique_lock<std::mutex> lock(g_queueMutex);
    g_queueCv.wait_for(lock, std::chrono::milliseconds(40), [] {
        return g_audioQueue.size() < 96 || !g_recording.load() || g_audioStop.load();
    });
    if (!g_recording.load() || g_audioStop.load() || g_audioQueue.size() >= 96) {
        g_audioDropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_audioQueue.emplace_back(std::move(packet));
    g_queueCv.notify_one();
    return true;
}
static std::vector<BYTE> AcquireFrameBuffer() {
    const std::size_t bytes = static_cast<std::size_t>(g_cfg.width) * g_cfg.height * 4u;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (!g_framePool.empty() && g_framePool.back().size() == bytes) {
            std::vector<BYTE> buffer = std::move(g_framePool.back());
            g_framePool.pop_back();
            return buffer;
        }
    }
    std::vector<BYTE> buffer;
    buffer.resize(bytes);
    return buffer;
}
// Harvest finished readbacks in capture order. Never waits for the GPU.
static void LegacyHarvest() {
    for (UINT harvested = 0; harvested < 2 && g_legacyPending > 0; ) {
        LegacySlot& slot = g_legacySlots[g_legacyRead];
        auto advance = [&]() {
            g_legacyRead = (g_legacyRead + 1u) % kLegacySlots;
            --g_legacyPending;
        };
        if (slot.query) {
            const HRESULT queryHr = slot.query->GetData(nullptr, 0, 0);
            if (queryHr == S_FALSE) { g_legacyNotReady.fetch_add(1, std::memory_order_relaxed); return; }
            if (FAILED(queryHr)) { ++g_droppedFrames; advance(); continue; }
        }
        D3DLOCKED_RECT locked{};
        const HRESULT lockHr = slot.system->LockRect(&locked, nullptr, D3DLOCK_READONLY | D3DLOCK_DONOTWAIT);
        if (lockHr == D3DERR_WASSTILLDRAWING) { g_legacyNotReady.fetch_add(1, std::memory_order_relaxed); return; }
        if (FAILED(lockHr) || !locked.pBits) { ++g_droppedFrames; advance(); continue; }

        Packet packet{};
        packet.kind = PacketKind::Video;
        packet.time = slot.pts;
        packet.duration = HNS_PER_SECOND / g_cfg.fps;
        packet.bytes = AcquireFrameBuffer();
        const size_t rowBytes = static_cast<size_t>(g_cfg.width) * 4;
        const BYTE* source = static_cast<const BYTE*>(locked.pBits);
        for (UINT y = 0; y < g_cfg.height; ++y) {
            memcpy(packet.bytes.data() + static_cast<size_t>(y) * rowBytes,
                source + static_cast<size_t>(y) * locked.Pitch, rowBytes);
        }
        slot.system->UnlockRect();
        advance();
        ++harvested;
        if (PushVideo(std::move(packet))) ++g_writtenFrames;
    }
}
static void CaptureFrame(IDirect3DDevice9* device) {
    if (!g_recording.load() || g_paused.load() || !device) return;
    if (g_surfaceDevice == device) LegacyHarvest();

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const LONGLONG interval = g_qpcFrequency.QuadPart / static_cast<LONGLONG>(g_cfg.fps);
    if (g_lastCaptureQpc.QuadPart && now.QuadPart < g_lastCaptureQpc.QuadPart + interval) return;
    // Keep the capture grid exact (no drift below the requested FPS); resync after a long stall.
    if (!g_lastCaptureQpc.QuadPart || now.QuadPart > g_lastCaptureQpc.QuadPart + 2 * interval)
        g_lastCaptureQpc = now;
    else
        g_lastCaptureQpc.QuadPart += interval;

    if (!EnsureCaptureSurfaces(device)) return;
    if (g_legacyPending >= kLegacySlots) {   // ring full: drop, never block the game
        ++g_droppedFrames;
        g_legacyRingFull.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const LONGLONG pts = TimelineHns(QpcHns());
    if (pts < 0) return;

    LegacySlot& slot = g_legacySlots[g_legacyWrite];
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) return;
    HRESULT hr = device->StretchRect(backBuffer, nullptr, slot.render, nullptr, D3DTEXF_LINEAR);
    backBuffer->Release();
    if (FAILED(hr)) return;
    hr = device->GetRenderTargetData(slot.render, slot.system);
    if (FAILED(hr)) return;
    if (slot.query && FAILED(slot.query->Issue(D3DISSUE_END))) {
        // No fence for this transfer: stop using queries, rely on DONOTWAIT locking.
        slot.query->Release();
        slot.query = nullptr;
    }
    slot.pts = pts;
    g_legacyWrite = (g_legacyWrite + 1u) % kLegacySlots;
    ++g_legacyPending;
}
static UINT TicksToMicroseconds(std::uint64_t ticks) {
    const LONGLONG frequency = g_qpcFrequency.QuadPart;
    if (frequency <= 0) return 0;
    const long double value = static_cast<long double>(ticks) * 1000000.0L /
                              static_cast<long double>(frequency);
    return static_cast<UINT>(std::min<long double>(value, 4294967295.0L));
}
static void ShutdownCaptureOnGameThread() {
    // Flush legacy readbacks that are already ready. TSDC has its own bounded
    // drain below because it owns multiple in-flight GPU event queries.
    if (g_recording.load() && g_surfaceDevice) LegacyHarvest();
    if (g_tsdcActive.exchange(false)) {
        g_captureDrainMode.store(true, std::memory_order_release);
        const bool drained = g_tsdcCapture.Shutdown(2500);
        g_captureDrainMode.store(false, std::memory_order_release);

        // Read final counters after Shutdown: the drain itself can submit or
        // drop the last in-flight TSDC frames.
        const tsdc::Stats stats = g_tsdcCapture.GetStats();
        g_tsdcDroppedFinal.fetch_add(
            static_cast<UINT>(std::min<std::uint64_t>(stats.framesDropped, 0xFFFFFFFFull)));
        g_tsdcLastMaxPresentUs.store(TicksToMicroseconds(stats.maxPresentWorkTicks));
        const std::uint64_t averageTicks = stats.stripesIssued
            ? stats.readbackCallTicks / stats.stripesIssued : 0;
        g_tsdcLastReadbackAvgUs.store(TicksToMicroseconds(averageTicks));
        if (!drained) {
            SetError("TSDC stop drain timed out; unfinished capture frames were dropped safely");
        }
    }
    ReleaseCaptureSurfaces();
    g_tsdcAttempted.store(false);
}

static void CaptureWithTSDC(IDirect3DDevice9* device) {
    if (!device || !g_recording.load() || g_paused.load()) return;

    // TSDC is experimental and opt-in; the default is the async ring-buffer path.
    if (!g_useTSDC.load() && !g_tsdcActive.load()) {
        CaptureFrame(device);
        return;
    }

    if (!g_tsdcAttempted.exchange(true)) {
        tsdc::Config captureConfig{};
        captureConfig.width = g_cfg.width;
        captureConfig.height = g_cfg.height;
        captureConfig.fps = g_cfg.fps;
        captureConfig.stripes = 4;
        {
            std::lock_guard<std::mutex> lock(g_queueMutex);
            if (g_framePool.size() >= kFramePoolSize)
                g_tsdcCapture.SetSwapSubmit(&SubmitTSDCFrameSwap);
        }
        if (g_tsdcCapture.Initialize(device, captureConfig, &SubmitTSDCFrame, nullptr)) {
            g_tsdcActive.store(true);
            g_tsdcFailStep.store(0);
            g_tsdcFailHr.store(0);
            SetError("");
        } else {
            const tsdc::InitFailure failure = g_tsdcCapture.GetInitFailure();
            g_tsdcFailStep.store(failure.step);
            g_tsdcFailHr.store(static_cast<UINT>(failure.hr));
            char text[192];
            std::snprintf(text, sizeof(text),
                "TSDC unavailable (step %u, hr 0x%08X, backbuffer format %u); using async ring capture",
                failure.step, static_cast<unsigned>(failure.hr), failure.format);
            SetError(text);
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
    DWORD noThread = 0;
    g_presentThreadId.compare_exchange_strong(noThread, GetCurrentThreadId());
    const bool stopRequested = g_stopRequested.load();
    const bool failedOrStopped = !g_recording.load() &&
        (g_tsdcActive.load() || g_tsdcAttempted.load() || g_surfaceDevice != nullptr);

    if (stopRequested || failedOrStopped) {
        FinishStopOnGameThread();
    } else if (g_recording.load() && !g_paused.load()) {
        CaptureWithTSDC(device);
    }
    return g_originalPresent(device, source, target, window, dirty);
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
        int16_t value = 0; memcpy(&value, sample, sizeof(value));        return static_cast<float>(value) / 32768.0f;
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
    // Keep encoding work from competing with the game's own threads.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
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

    if (ready) {
        for (;;) {
            Packet packet{};
            bool havePacket = false;
            {
                std::unique_lock<std::mutex> lock(g_queueMutex);
                g_queueCv.wait(lock, [] {
                    return !g_videoQueue.empty() || !g_audioQueue.empty() || !g_recording.load();
                });
                if (g_videoQueue.empty() && g_audioQueue.empty() && !g_recording.load()) break;
                if (!g_videoQueue.empty() && !g_audioQueue.empty()) {
                    if (g_audioQueue.front().time <= g_videoQueue.front().time) {
                        packet = std::move(g_audioQueue.front()); g_audioQueue.pop_front();
                    } else {
                        packet = std::move(g_videoQueue.front()); g_videoQueue.pop_front(); --g_videoQueued;
                    }
                } else if (!g_audioQueue.empty()) {
                    packet = std::move(g_audioQueue.front()); g_audioQueue.pop_front();
                } else if (!g_videoQueue.empty()) {
                    packet = std::move(g_videoQueue.front()); g_videoQueue.pop_front(); --g_videoQueued;
                }
                havePacket = packet.kind == PacketKind::Video
                    ? (!packet.bytes.empty() && packet.duration > 0)
                    : (!packet.bytes.empty() && packet.duration > 0);
            }
            g_queueCv.notify_all();

            if (!havePacket) continue;

            ComPtr<IMFSample> sample;
            hr = MakeSample(packet, &sample);
            if (packet.kind == PacketKind::Video)
                RecycleFrameBuffer(std::move(packet.bytes)); // the MF sample holds its own copy
            if (SUCCEEDED(hr)) {
                const DWORD stream = packet.kind == PacketKind::Video ? videoStream : audioStream;
                hr = sinkWriter->WriteSample(stream, sample.Get());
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
        HRESULT finishResult = sinkWriter->Finalize();
        if (FAILED(finishResult)) SetError("MP4 finalization failed (HRESULT " + std::to_string(static_cast<unsigned long>(finishResult)) + ")");
    }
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
    g_audioStop = true;
    g_stopRequested = false;
    g_captureDrainMode.store(false, std::memory_order_relaxed);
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
    SeedFramePool();
    g_legacyNotReady.store(0);
    g_legacyRingFull.store(0);
    g_tsdcFailStep.store(0);
    g_tsdcFailHr.store(0);
    g_droppedFrames = 0;
    g_writtenFrames = 0;
    g_videoQueued = 0;
    g_audioDropped.store(0, std::memory_order_relaxed);
    g_tsdcDroppedFinal = 0;
    g_tsdcLastMaxPresentUs = 0;
    g_tsdcLastReadbackAvgUs = 0;
    g_stopRequested = false;
    g_captureDrainMode.store(false, std::memory_order_release);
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
extern "C" __declspec(dllexport) void __cdecl Recorder_SetUseTSDC(int enable) {
    // Takes effect at the next Recorder_Start (never switches mid-recording).
    if (!g_recording.load()) g_useTSDC.store(enable != 0);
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
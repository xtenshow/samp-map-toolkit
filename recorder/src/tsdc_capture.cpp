#include "tsdc_capture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <vector>

namespace tsdc {
namespace {

inline bool Failed(HRESULT hr) noexcept { return FAILED(hr); }

inline void AtomicMax(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept {
    std::uint64_t current = target.load(std::memory_order_relaxed);
    while (current < value &&
           !target.compare_exchange_weak(current, value,
                                         std::memory_order_relaxed,
                                         std::memory_order_relaxed)) {
    }
}

} // namespace

Capture::Capture() noexcept {
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0)
        m_qpcFrequency = static_cast<std::uint64_t>(frequency.QuadPart);
}

Capture::~Capture() {
    // Shutdown() must be called explicitly on the device-owning thread.
    // This destructor may run under the loader lock (DLL unload / process exit),
    // so it must not join threads or touch D3D9. It only asks the worker to stop.
    if (m_initialized) {
        m_stopWorker.store(true, std::memory_order_release);
        if (m_wakeEvent)
            SetEvent(m_wakeEvent);
    }
}

std::uint64_t Capture::QpcNow() const noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<std::uint64_t>(value.QuadPart);
}

bool Capture::Initialize(IDirect3DDevice9* device,
                         const Config& config,
                         SubmitFrameFn submit,
                         void* user) noexcept {
    m_initFailure = InitFailure{};
    if (m_initialized || !device || !submit || config.width == 0 || config.height == 0 ||
        config.fps == 0 || config.fps > 240 ||
        config.width > 7680 || config.height > 4320) {
        m_initFailure.step = 10;
        return false;
    }

    m_config = config;
    m_config.stripes = std::clamp(config.stripes, 2u, kMaxStripes);
    m_config.jobs = kMaxJobs;
    m_submit = submit;
    m_user = user;
    m_device = device;
    // A re-initialization after Reset starts a fresh diagnostic/session epoch.
    m_presentCalls.store(0, std::memory_order_relaxed);
    m_snapshots.store(0, std::memory_order_relaxed);
    m_stripesIssued.store(0, std::memory_order_relaxed);
    m_framesSubmitted.store(0, std::memory_order_relaxed);
    m_framesDropped.store(0, std::memory_order_relaxed);
    m_queryErrors.store(0, std::memory_order_relaxed);
    m_lockErrors.store(0, std::memory_order_relaxed);
    m_copyQueueOverflows.store(0, std::memory_order_relaxed);
    m_readbackCallTicks.store(0, std::memory_order_relaxed);
    m_maxPresentWorkTicks.store(0, std::memory_order_relaxed);
    m_presentWorkTicks.store(0, std::memory_order_relaxed);
    m_snapshotStretchTicks.store(0, std::memory_order_relaxed);
    m_snapshotStretchCalls.store(0, std::memory_order_relaxed);
    m_stripeStretchTicks.store(0, std::memory_order_relaxed);
    m_stripeStretchCalls.store(0, std::memory_order_relaxed);
    m_getRenderTargetDataTicks.store(0, std::memory_order_relaxed);
    m_getRenderTargetDataCalls.store(0, std::memory_order_relaxed);
    m_queryPollTicks.store(0, std::memory_order_relaxed);
    m_queryPollCalls.store(0, std::memory_order_relaxed);
    m_lockRectTicks.store(0, std::memory_order_relaxed);
    m_lockRectCalls.store(0, std::memory_order_relaxed);
    m_unlockRectTicks.store(0, std::memory_order_relaxed);
    m_unlockRectCalls.store(0, std::memory_order_relaxed);
    m_cpuCopyTicks.store(0, std::memory_order_relaxed);
    m_cpuCopyCalls.store(0, std::memory_order_relaxed);
    m_submitCallbackTicks.store(0, std::memory_order_relaxed);
    m_submitCallbackCalls.store(0, std::memory_order_relaxed);
    m_queueHead.store(0, std::memory_order_relaxed);
    m_queueTail.store(0, std::memory_order_relaxed);
    m_nextSerial = 1;
    m_nextSubmitSerial = 1;
    m_dispatchCursor = 0;
    m_draining = false;
    m_device->AddRef();
    m_captureIntervalTicks = m_qpcFrequency / m_config.fps;
    if (m_captureIntervalTicks == 0)
        m_captureIntervalTicks = 1;

    if (!CreateResources()) {
        Shutdown();
        return false;
    }

    m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_wakeEvent) {
        m_initFailure = {9, 0, 0};
        Shutdown();
        return false;
    }

    m_stopWorker.store(false, std::memory_order_release);
    m_workerThread = CreateThread(nullptr, 0,
        [](LPVOID context) -> DWORD {
            static_cast<Capture*>(context)->WorkerLoop();
            return 0;
        }, this, 0, &m_workerThreadId);
    if (!m_workerThread) {
        m_initFailure = {9, 0, 1};
        Shutdown();
        return false;
    }
    SetThreadPriority(m_workerThread, THREAD_PRIORITY_BELOW_NORMAL);

    m_lastCaptureTicks = 0;
    m_lastPresentTicks = 0;
    m_averagePresentTicks = 0.0;
    m_initialized = true;
    return true;
}

bool Capture::CreateResources() noexcept {
    // Read the real swap-chain backbuffer format (display mode can differ in windowed mode).
    IDirect3DSurface9* backBuffer = nullptr;
    {
        const HRESULT bbHr = m_device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
        if (Failed(bbHr)) { m_initFailure = {1, bbHr, 0}; return false; }
    }
    D3DSURFACE_DESC backBufferDesc{};
    const HRESULT descHr = backBuffer->GetDesc(&backBufferDesc);
    backBuffer->Release();
    if (Failed(descHr)) { m_initFailure = {2, descHr, 0}; return false; }

    // GTA SA/SA-MP commonly uses X8R8G8B8. A8R8G8B8 is also supported.
    // Keep the actual backbuffer format to avoid format conversion during capture.
    m_format = backBufferDesc.Format;
    if (m_format != D3DFMT_X8R8G8B8 && m_format != D3DFMT_A8R8G8B8) {
        m_initFailure = {3, 0, static_cast<UINT>(m_format)};
        return false;
    }

    const UINT stripeCount = m_config.stripes;
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        try {
            const std::uint64_t frameBytes = static_cast<std::uint64_t>(m_config.width) *
                                             static_cast<std::uint64_t>(m_config.height) * 4ull;
            if (frameBytes > static_cast<std::uint64_t>(SIZE_MAX))
                return false;
            m_frameStorage[j].resize(static_cast<std::size_t>(frameBytes));
        } catch (...) {
            m_initFailure = {8, 0, static_cast<UINT>(m_format)};
            return false;
        }
        job.pixelsPtr = &m_frameStorage[j];

        {
            const HRESULT hr = m_device->CreateRenderTarget(
                m_config.width, m_config.height, m_format,
                D3DMULTISAMPLE_NONE, 0, FALSE, &job.snapshot, nullptr);
            if (Failed(hr)) { m_initFailure = {4, hr, static_cast<UINT>(m_format)}; return false; }
        }

        for (UINT s = 0; s < stripeCount; ++s) {
            Stripe& stripe = job.stripes[s];
            stripe.top = (m_config.height * s) / stripeCount;
            const UINT bottom = (m_config.height * (s + 1u)) / stripeCount;
            stripe.height = bottom - stripe.top;
            if (stripe.height == 0)
                return false;

            {
                const HRESULT hr = m_device->CreateRenderTarget(
                    m_config.width, stripe.height, m_format,
                    D3DMULTISAMPLE_NONE, 0, FALSE, &stripe.gpu, nullptr);
                if (Failed(hr)) { m_initFailure = {5, hr, static_cast<UINT>(m_format)}; return false; }
            }
            {
                const HRESULT hr = m_device->CreateOffscreenPlainSurface(
                    m_config.width, stripe.height, m_format,
                    D3DPOOL_SYSTEMMEM, &stripe.system, nullptr);
                if (Failed(hr)) { m_initFailure = {6, hr, static_cast<UINT>(m_format)}; return false; }
            }
            {
                const HRESULT hr = m_device->CreateQuery(D3DQUERYTYPE_EVENT, &stripe.query);
                if (Failed(hr)) { m_initFailure = {7, hr, static_cast<UINT>(m_format)}; return false; }
            }
        }
    }
    return true;
}

void Capture::ReleaseResources() noexcept {
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        for (UINT s = 0; s < kMaxStripes; ++s) {
            Stripe& stripe = job.stripes[s];
            if (stripe.locked && stripe.system) {
                stripe.system->UnlockRect();
                stripe.locked = false;
            }
            if (stripe.query) { stripe.query->Release(); stripe.query = nullptr; }
            if (stripe.system) { stripe.system->Release(); stripe.system = nullptr; }
            if (stripe.gpu) { stripe.gpu->Release(); stripe.gpu = nullptr; }
            stripe.issued = stripe.done = false;
            stripe.noFence = false;
            stripe.copyDone.store(false, std::memory_order_relaxed);
            stripe.lockedRect = {};
        }
        if (job.snapshot) { job.snapshot->Release(); job.snapshot = nullptr; }
        job.active = false;
        job.poisoned = false;
        job.issuedCount = job.doneCount = 0;
        job.completedMask.store(0, std::memory_order_relaxed);
        job.submitted.store(false, std::memory_order_relaxed);
        job.readySerial.store(0, std::memory_order_relaxed);
        job.dropping.store(false, std::memory_order_relaxed);
        job.pixelsPtr = nullptr;
        m_frameStorage[j].clear();
    }
}

Capture::FrameJob* Capture::FindFreeJob() noexcept {
    for (UINT i = 0; i < kMaxJobs; ++i) {
        FrameJob& job = m_jobs[i];
        if (!job.active)
            return &job;
    }
    return nullptr;
}

void Capture::UpdatePresentAverage(std::uint64_t now) noexcept {
    if (m_lastPresentTicks != 0 && now > m_lastPresentTicks) {
        const double sample = static_cast<double>(now - m_lastPresentTicks);
        // A slow EWMA avoids oscillating the stripe budget on individual hitches.
        if (m_averagePresentTicks <= 0.0)
            m_averagePresentTicks = sample;
        else
            m_averagePresentTicks = (m_averagePresentTicks * 0.90) + (sample * 0.10);
    }
    m_lastPresentTicks = now;
}

void Capture::StartSnapshot(IDirect3DSurface9* sourceBackBuffer,
                            std::int64_t pts100ns) noexcept {
    FrameJob* job = FindFreeJob();
    if (!job) {
        m_framesDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    D3DSURFACE_DESC sourceDesc{};
    if (Failed(sourceBackBuffer->GetDesc(&sourceDesc)) || sourceDesc.Format != m_format ||
        (sourceDesc.Format != D3DFMT_X8R8G8B8 && sourceDesc.Format != D3DFMT_A8R8G8B8)) {
        m_framesDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // One immutable full-frame GPU snapshot. It stays alive until all stripes
    // from this exact snapshot have been scheduled and copied.
    const std::uint64_t stretchStarted = QpcNow();
    // Scaling on the GPU: use linear filtering when the snapshot is smaller/larger
    // than the backbuffer; a 1:1 copy needs no filter.
    const bool sameSize = sourceDesc.Width == m_config.width &&
                          sourceDesc.Height == m_config.height;
    HRESULT copyHr = m_device->StretchRect(
        sourceBackBuffer, nullptr, job->snapshot, nullptr,
        sameSize ? D3DTEXF_NONE : D3DTEXF_LINEAR);
    if (Failed(copyHr) && !sameSize) {
        copyHr = m_device->StretchRect(
            sourceBackBuffer, nullptr, job->snapshot, nullptr, D3DTEXF_POINT);
    }
    const std::uint64_t stretchEnded = QpcNow();
    if (stretchEnded >= stretchStarted)
        m_snapshotStretchTicks.fetch_add(stretchEnded - stretchStarted, std::memory_order_relaxed);
    m_snapshotStretchCalls.fetch_add(1, std::memory_order_relaxed);
    if (Failed(copyHr)) {
        m_framesDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    job->serial = m_nextSerial++;
    job->pts100ns = pts100ns;
    job->issuedCount = 0;
    job->doneCount = 0;
    job->completedMask.store(0, std::memory_order_relaxed);
    job->submitted.store(false, std::memory_order_relaxed);
    job->readySerial.store(0, std::memory_order_relaxed);
    job->dropping.store(false, std::memory_order_relaxed);
    for (UINT s = 0; s < m_config.stripes; ++s) {
        Stripe& stripe = job->stripes[s];
        stripe.issued = false;
        stripe.locked = false;
        stripe.done = false;
        stripe.noFence = false;
        stripe.copyDone.store(false, std::memory_order_relaxed);
        stripe.lockedRect = {};
    }
    job->poisoned = false;
    job->active = true;
    {
        // Accumulate on the ideal grid so the real capture rate does not drift
        // below the requested FPS; resync if we fell more than two frames behind.
        const std::uint64_t now = QpcNow();
        if (m_lastCaptureTicks == 0 ||
            now > m_lastCaptureTicks + 2u * m_captureIntervalTicks)
            m_lastCaptureTicks = now;
        else
            m_lastCaptureTicks += m_captureIntervalTicks;
    }
    m_snapshots.fetch_add(1, std::memory_order_relaxed);
}

bool Capture::IssueStripe(FrameJob& job, UINT stripeIndex) noexcept {
    Stripe& stripe = job.stripes[stripeIndex];
    RECT sourceRect{};
    sourceRect.left = 0;
    sourceRect.top = static_cast<LONG>(stripe.top);
    sourceRect.right = static_cast<LONG>(m_config.width);
    sourceRect.bottom = static_cast<LONG>(stripe.top + stripe.height);

    const std::uint64_t stretchStarted = QpcNow();
    HRESULT hr = m_device->StretchRect(job.snapshot, &sourceRect,
                                      stripe.gpu, nullptr, D3DTEXF_NONE);
    const std::uint64_t stretchEnded = QpcNow();
    if (stretchEnded >= stretchStarted)
        m_stripeStretchTicks.fetch_add(stretchEnded - stretchStarted, std::memory_order_relaxed);
    m_stripeStretchCalls.fetch_add(1, std::memory_order_relaxed);

    const std::uint64_t readbackStarted = QpcNow();
    if (SUCCEEDED(hr)) {
        hr = m_device->GetRenderTargetData(stripe.gpu, stripe.system);
        const std::uint64_t readbackEnded = QpcNow();
        if (readbackEnded >= readbackStarted)
            m_getRenderTargetDataTicks.fetch_add(readbackEnded - readbackStarted, std::memory_order_relaxed);
        m_getRenderTargetDataCalls.fetch_add(1, std::memory_order_relaxed);
    }
    const std::uint64_t ended = QpcNow();
    if (ended >= stretchStarted)
        m_readbackCallTicks.fetch_add(ended - stretchStarted, std::memory_order_relaxed);

    if (Failed(hr)) {
        job.dropping.store(true, std::memory_order_release);
        stripe.issued = true;
        stripe.done = true;
        ++job.issuedCount;
        ++job.doneCount;
        // Mark never-issued stripes complete too; already-issued queries are drained normally.
        for (UINT s = stripeIndex + 1; s < m_config.stripes; ++s) {
            Stripe& rest = job.stripes[s];
            if (!rest.issued) {
                rest.issued = true;
                rest.done = true;
                ++job.issuedCount;
                ++job.doneCount;
            }
        }
        return false;
    }

    hr = stripe.query->Issue(D3DISSUE_END);
    if (Failed(hr)) {
        // GetRenderTargetData was already submitted but this stripe has no valid
        // completion fence. Quarantine this job until Shutdown; never recycle its
        // snapshot or staging resources while the GPU might still reference them.
        job.dropping.store(true, std::memory_order_release);
        job.poisoned = true;
        job.readySerial.store(job.serial, std::memory_order_release);
        SetEvent(m_wakeEvent);
        m_framesDropped.fetch_add(1, std::memory_order_relaxed);
        stripe.issued = true;
        stripe.noFence = true;
        ++job.issuedCount;
        return false;
    }

    stripe.issued = true;
    ++job.issuedCount;
    m_stripesIssued.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Capture::CancelUnissuedStripes(FrameJob& job) noexcept {
    for (UINT s = 0; s < m_config.stripes; ++s) {
        Stripe& stripe = job.stripes[s];
        if (!stripe.issued) {
            stripe.issued = true;
            stripe.done = true;
            ++job.issuedCount;
            ++job.doneCount;
        }
    }
}

void Capture::PollQueriesAndCopies() noexcept {
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        if (!job.active)
            continue;

        for (UINT s = 0; s < m_config.stripes; ++s) {
            Stripe& stripe = job.stripes[s];

            if (stripe.locked && stripe.copyDone.load(std::memory_order_acquire)) {
                const std::uint64_t unlockStarted = QpcNow();
                stripe.system->UnlockRect();
                const std::uint64_t unlockEnded = QpcNow();
                if (unlockEnded >= unlockStarted)
                    m_unlockRectTicks.fetch_add(unlockEnded - unlockStarted, std::memory_order_relaxed);
                m_unlockRectCalls.fetch_add(1, std::memory_order_relaxed);
                stripe.locked = false;
                stripe.done = true;
                ++job.doneCount;
                continue;
            }

            if (!stripe.issued || stripe.done || stripe.locked || stripe.noFence)
                continue;

            const std::uint64_t queryStarted = QpcNow();
            const HRESULT queryResult = stripe.query->GetData(nullptr, 0, 0);
            const std::uint64_t queryEnded = QpcNow();
            if (queryEnded >= queryStarted)
                m_queryPollTicks.fetch_add(queryEnded - queryStarted, std::memory_order_relaxed);
            m_queryPollCalls.fetch_add(1, std::memory_order_relaxed);
            if (queryResult == S_FALSE)
                continue; // never flush/wait in Present
            if (FAILED(queryResult)) {
                job.dropping.store(true, std::memory_order_release);
                stripe.done = true;
                ++job.doneCount;
                CancelUnissuedStripes(job);
                m_queryErrors.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            if (job.dropping.load(std::memory_order_acquire)) {
                stripe.done = true;
                ++job.doneCount;
                continue;
            }

            D3DLOCKED_RECT locked{};
            const std::uint64_t lockStarted = QpcNow();
            const HRESULT lockHr = stripe.system->LockRect(&locked, nullptr, D3DLOCK_READONLY);
            const std::uint64_t lockEnded = QpcNow();
            if (lockEnded >= lockStarted)
                m_lockRectTicks.fetch_add(lockEnded - lockStarted, std::memory_order_relaxed);
            m_lockRectCalls.fetch_add(1, std::memory_order_relaxed);
            if (Failed(lockHr) || !locked.pBits || locked.Pitch < static_cast<INT>(m_config.width * 4u)) {
                if (SUCCEEDED(lockHr)) {
                    const std::uint64_t unlockStarted = QpcNow();
                    stripe.system->UnlockRect();
                    const std::uint64_t unlockEnded = QpcNow();
                    if (unlockEnded >= unlockStarted)
                        m_unlockRectTicks.fetch_add(unlockEnded - unlockStarted, std::memory_order_relaxed);
                    m_unlockRectCalls.fetch_add(1, std::memory_order_relaxed);
                }
                job.dropping.store(true, std::memory_order_release);
                stripe.done = true;
                ++job.doneCount;
                CancelUnissuedStripes(job);
                m_lockErrors.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            stripe.lockedRect = locked;
            stripe.copyDone.store(false, std::memory_order_relaxed);
            CopyTask task{};
            task.job = &job;
            task.stripe = &stripe;
            task.source = static_cast<const std::uint8_t*>(locked.pBits);
            task.pitch = locked.Pitch;

            if (!PushCopyTask(task)) {
                const std::uint64_t unlockStarted = QpcNow();
                stripe.system->UnlockRect();
                const std::uint64_t unlockEnded = QpcNow();
                if (unlockEnded >= unlockStarted)
                    m_unlockRectTicks.fetch_add(unlockEnded - unlockStarted, std::memory_order_relaxed);
                m_unlockRectCalls.fetch_add(1, std::memory_order_relaxed);
                stripe.lockedRect = {};
                stripe.done = true;
                ++job.doneCount;
                job.dropping.store(true, std::memory_order_release);
                CancelUnissuedStripes(job);
                m_copyQueueOverflows.fetch_add(1, std::memory_order_relaxed);
            } else {
                stripe.locked = true;
            }
        }

        if (job.dropping.load(std::memory_order_acquire) &&
            job.doneCount == m_config.stripes && job.issuedCount == m_config.stripes) {
            // Publish even dropped jobs to the ordered worker so later PTS values
            // cannot pass an earlier frame that has been discarded.
            job.readySerial.store(job.serial, std::memory_order_release);
            SetEvent(m_wakeEvent);
        }
    }
}

void Capture::IssueStripeBudget() noexcept {
    if (m_config.stripes == 0)
        return;

    UINT budget = 1;
    if (m_averagePresentTicks > 0.0 && m_captureIntervalTicks > 0) {
        const double presentsPerCapture =
            static_cast<double>(m_captureIntervalTicks) / m_averagePresentTicks;
        if (presentsPerCapture < static_cast<double>(m_config.stripes)) {
            budget = static_cast<UINT>(std::ceil(
                static_cast<double>(m_config.stripes) / std::max(0.25, presentsPerCapture)));
        }
    }
    budget = std::clamp(budget, 1u, m_config.stripes);

    for (UINT issued = 0; issued < budget; ++issued) {
        FrameJob* selected = nullptr;
        UINT selectedIndex = 0;
        std::uint64_t bestSerial = UINT64_MAX;

        for (UINT j = 0; j < kMaxJobs; ++j) {
            FrameJob& job = m_jobs[(m_dispatchCursor + j) % kMaxJobs];
            if (!job.active || job.dropping.load(std::memory_order_acquire))
                continue;
            for (UINT s = 0; s < m_config.stripes; ++s) {
                if (!job.stripes[s].issued && job.serial < bestSerial) {
                    bestSerial = job.serial;
                    selected = &job;
                    selectedIndex = s;
                }
            }
        }

        if (!selected)
            break;
        (void)IssueStripe(*selected, selectedIndex);
        m_dispatchCursor = (m_dispatchCursor + 1u) % kMaxJobs;
    }
}

void Capture::RetireJobs() noexcept {
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        if (!job.active)
            continue;
        if (!job.poisoned &&
            job.issuedCount == m_config.stripes &&
            job.doneCount == m_config.stripes &&
            job.submitted.load(std::memory_order_acquire)) {
            if (job.dropping.load(std::memory_order_acquire))
                m_framesDropped.fetch_add(1, std::memory_order_relaxed);
            job.active = false;
        }
    }
}

bool Capture::PushCopyTask(const CopyTask& task) noexcept {
    const UINT head = m_queueHead.load(std::memory_order_relaxed);
    const UINT next = (head + 1u) % kCopyQueueCapacity;
    if (next == m_queueTail.load(std::memory_order_acquire))
        return false;
    m_copyQueue[head] = task;
    m_queueHead.store(next, std::memory_order_release);
    SetEvent(m_wakeEvent);
    return true;
}

bool Capture::PopCopyTask(CopyTask& task) noexcept {
    const UINT tail = m_queueTail.load(std::memory_order_relaxed);
    if (tail == m_queueHead.load(std::memory_order_acquire))
        return false;
    task = m_copyQueue[tail];
    m_queueTail.store((tail + 1u) % kCopyQueueCapacity, std::memory_order_release);
    return true;
}

void Capture::CopyOne(const CopyTask& task) noexcept {
    if (!task.job || !task.stripe || !task.source || !task.job->pixelsPtr) {
        if (task.job)
            task.job->dropping.store(true, std::memory_order_release);
        if (task.stripe)
            task.stripe->copyDone.store(true, std::memory_order_release);
        return;
    }

    const std::uint64_t copyStarted = QpcNow();
    FrameJob& job = *task.job;
    Stripe& stripe = *task.stripe;
    std::vector<std::uint8_t>& output = *job.pixelsPtr;
    const std::size_t rowBytes = static_cast<std::size_t>(m_config.width) * 4u;
    const auto* source = task.source;

    if (output.size() < rowBytes * static_cast<std::size_t>(m_config.height)) {
        job.dropping.store(true, std::memory_order_release);
        stripe.copyDone.store(true, std::memory_order_release);
        return;
    }

    for (UINT y = 0; y < stripe.height; ++y) {
        const std::size_t destinationOffset =
            (static_cast<std::size_t>(stripe.top + y) * m_config.width) * 4u;
        std::memcpy(output.data() + destinationOffset,
                    source + static_cast<std::ptrdiff_t>(y) * task.pitch,
                    rowBytes);
    }

    const UINT bit = 1u << static_cast<UINT>(&stripe - &job.stripes[0]);
    const UINT completed = job.completedMask.fetch_or(bit, std::memory_order_acq_rel) | bit;
    const UINT allMask = (1u << m_config.stripes) - 1u;

    if (completed == allMask)
        job.readySerial.store(job.serial, std::memory_order_release);

    stripe.copyDone.store(true, std::memory_order_release);
    const std::uint64_t copyEnded = QpcNow();
    if (copyEnded >= copyStarted)
        m_cpuCopyTicks.fetch_add(copyEnded - copyStarted, std::memory_order_relaxed);
    m_cpuCopyCalls.fetch_add(1, std::memory_order_relaxed);
}

void Capture::TrySubmitReadyFrames() noexcept {
    for (;;) {
        FrameJob* expected = nullptr;
        for (UINT j = 0; j < kMaxJobs; ++j) {
            FrameJob& candidate = m_jobs[j];
            const std::uint64_t ready = candidate.readySerial.load(std::memory_order_acquire);
            if (ready != 0 && ready == m_nextSubmitSerial) {
                expected = &candidate;
                break;
            }
        }
        if (!expected)
            return;

        if (!expected->dropping.load(std::memory_order_acquire)) {
            std::vector<std::uint8_t>& output = *expected->pixelsPtr;
            const std::uint64_t submitStarted = QpcNow();
            bool accepted = false;
            if (m_submitSwap) {
                accepted = m_submitSwap(m_user, output, m_config.width,
                                        m_config.height, expected->pts100ns);
            } else if (m_submit) {
                accepted = m_submit(m_user, output.data(), output.size(),
                                    m_config.width, m_config.height,
                                    expected->pts100ns);
            }
            const std::uint64_t submitEnded = QpcNow();
            if (submitEnded >= submitStarted)
                m_submitCallbackTicks.fetch_add(submitEnded - submitStarted, std::memory_order_relaxed);
            m_submitCallbackCalls.fetch_add(1, std::memory_order_relaxed);
            if (accepted)
                m_framesSubmitted.fetch_add(1, std::memory_order_relaxed);
            else
                expected->dropping.store(true, std::memory_order_release);
        }

        expected->submitted.store(true, std::memory_order_release);
        ++m_nextSubmitSerial;
    }
}

void Capture::WorkerLoop() noexcept {
    for (;;) {
        CopyTask task{};
        bool didWork = false;
        while (PopCopyTask(task)) {
            didWork = true;
            CopyOne(task);
        }

        TrySubmitReadyFrames();

        if (m_stopWorker.load(std::memory_order_acquire)) {
            // The producer is stopped before this flag is set; an empty queue is final.
            if (m_queueTail.load(std::memory_order_acquire) ==
                m_queueHead.load(std::memory_order_acquire))
                break;
        }

        if (!didWork)
            WaitForSingleObject(m_wakeEvent, INFINITE);
    }
}

void Capture::OnPresent(IDirect3DSurface9* sourceBackBuffer,
                        std::int64_t pts100ns) noexcept {
    if (!m_initialized || m_draining || !sourceBackBuffer)
        return;

    const std::uint64_t started = QpcNow();
    m_presentCalls.fetch_add(1, std::memory_order_relaxed);
    UpdatePresentAverage(started);

    PollQueriesAndCopies();
    RetireJobs();

    if (m_lastCaptureTicks == 0 ||
        started >= m_lastCaptureTicks + m_captureIntervalTicks)
        StartSnapshot(sourceBackBuffer, pts100ns);

    IssueStripeBudget();
    PollQueriesAndCopies(); // allows a fast-completing driver to make progress without waiting
    RetireJobs();

    const std::uint64_t ended = QpcNow();
    if (ended >= started) {
        m_presentWorkTicks.fetch_add(ended - started, std::memory_order_relaxed);
        AtomicMax(m_maxPresentWorkTicks, ended - started);
    }
}

Stats Capture::GetStats() const noexcept {
    Stats s{};
    s.presentCalls = m_presentCalls.load(std::memory_order_relaxed);
    s.snapshots = m_snapshots.load(std::memory_order_relaxed);
    s.stripesIssued = m_stripesIssued.load(std::memory_order_relaxed);
    s.framesSubmitted = m_framesSubmitted.load(std::memory_order_relaxed);
    s.framesDropped = m_framesDropped.load(std::memory_order_relaxed);
    s.queryErrors = m_queryErrors.load(std::memory_order_relaxed);
    s.lockErrors = m_lockErrors.load(std::memory_order_relaxed);
    s.copyQueueOverflows = m_copyQueueOverflows.load(std::memory_order_relaxed);
    s.readbackCallTicks = m_readbackCallTicks.load(std::memory_order_relaxed);
    s.maxPresentWorkTicks = m_maxPresentWorkTicks.load(std::memory_order_relaxed);
    s.presentWorkTicks = m_presentWorkTicks.load(std::memory_order_relaxed);
    s.snapshotStretchTicks = m_snapshotStretchTicks.load(std::memory_order_relaxed);
    s.snapshotStretchCalls = m_snapshotStretchCalls.load(std::memory_order_relaxed);
    s.stripeStretchTicks = m_stripeStretchTicks.load(std::memory_order_relaxed);
    s.stripeStretchCalls = m_stripeStretchCalls.load(std::memory_order_relaxed);
    s.getRenderTargetDataTicks = m_getRenderTargetDataTicks.load(std::memory_order_relaxed);
    s.getRenderTargetDataCalls = m_getRenderTargetDataCalls.load(std::memory_order_relaxed);
    s.queryPollTicks = m_queryPollTicks.load(std::memory_order_relaxed);
    s.queryPollCalls = m_queryPollCalls.load(std::memory_order_relaxed);
    s.lockRectTicks = m_lockRectTicks.load(std::memory_order_relaxed);
    s.lockRectCalls = m_lockRectCalls.load(std::memory_order_relaxed);
    s.unlockRectTicks = m_unlockRectTicks.load(std::memory_order_relaxed);
    s.unlockRectCalls = m_unlockRectCalls.load(std::memory_order_relaxed);
    s.cpuCopyTicks = m_cpuCopyTicks.load(std::memory_order_relaxed);
    s.cpuCopyCalls = m_cpuCopyCalls.load(std::memory_order_relaxed);
    s.submitCallbackTicks = m_submitCallbackTicks.load(std::memory_order_relaxed);
    s.submitCallbackCalls = m_submitCallbackCalls.load(std::memory_order_relaxed);
    return s;
}

bool Capture::Drain(DWORD timeoutMs) noexcept {
    if (!m_initialized)
        return true;

    // Drain runs on the same thread as OnPresent, so no new GPU work can be
    // submitted concurrently. Finish issuing the remaining stripes of each
    // accepted snapshot before polling the event queries.
    m_draining = true;

    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        if (!job.active)
            continue;

        if (job.dropping.load(std::memory_order_acquire)) {
            CancelUnissuedStripes(job);
            continue;
        }

        for (UINT s = 0; s < m_config.stripes; ++s) {
            if (job.stripes[s].issued)
                continue;
            if (!IssueStripe(job, s)) {
                job.dropping.store(true, std::memory_order_release);
                CancelUnissuedStripes(job);
                break;
            }
        }
    }

    // Present normally polls without D3DGETDATA_FLUSH to avoid forcing work.
    // Stop is different: explicitly flush each outstanding query once so the
    // GPU can finish even though no more Present calls will arrive.
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        if (!job.active)
            continue;
        for (UINT s = 0; s < m_config.stripes; ++s) {
            Stripe& stripe = job.stripes[s];
            if (stripe.issued && !stripe.done && !stripe.locked &&
                !stripe.noFence && stripe.query) {
                (void)stripe.query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
            }
        }
    }

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    for (;;) {
        PollQueriesAndCopies();
        RetireJobs();

        bool allDrained = true;
        for (UINT j = 0; j < kMaxJobs && allDrained; ++j) {
            FrameJob& job = m_jobs[j];
            if (!job.active)
                continue;

            // A failed Issue() has no completion fence. It is already a dropped
            // frame, and no CPU worker owns its pixels. Mark only that stripe as
            // abandoned; the job remains quarantined until Shutdown releases it.
            for (UINT s = 0; s < m_config.stripes; ++s) {
                Stripe& stripe = job.stripes[s];
                if (stripe.noFence && !stripe.done) {
                    stripe.done = true;
                    ++job.doneCount;
                }
            }

            bool anyLocked = false;
            for (UINT s = 0; s < m_config.stripes; ++s)
                anyLocked = anyLocked || job.stripes[s].locked;

            if (job.poisoned ||
                job.issuedCount != m_config.stripes ||
                job.doneCount != m_config.stripes || anyLocked ||
                !job.submitted.load(std::memory_order_acquire)) {
                allDrained = false;
            }
        }

        if (allDrained)
            return true;

        if (GetTickCount64() >= deadline)
            break;

        Sleep(1);
    }

    // The GPU/driver did not signal every fence within the bounded stop window.
    // Drop the unfinished snapshots rather than hang the game indefinitely.
    // Already-queued CPU copy tasks are still drained by WorkerLoop before it
    // exits; ReleaseResources() runs only after that worker has joined.
    for (UINT j = 0; j < kMaxJobs; ++j) {
        FrameJob& job = m_jobs[j];
        if (!job.active)
            continue;

        job.dropping.store(true, std::memory_order_release);
        // RetireJobs cannot count timed-out jobs because they remain quarantined
        // until ReleaseResources(); account for each one exactly once here.
        m_framesDropped.fetch_add(1, std::memory_order_relaxed);
        job.poisoned = true;
        CancelUnissuedStripes(job);
        for (UINT s = 0; s < m_config.stripes; ++s) {
            Stripe& stripe = job.stripes[s];
            if (!stripe.locked && !stripe.done) {
                stripe.done = true;
                ++job.doneCount;
            }
        }
        // Publish the dropped serial so later frames are not blocked behind it.
        job.readySerial.store(job.serial, std::memory_order_release);
    }
    if (m_wakeEvent)
        SetEvent(m_wakeEvent);
    return false;
}

bool Capture::Shutdown(DWORD drainTimeoutMs) noexcept {
    // Caller must be the device-owning thread. Complete queued work before
    // stopping the worker or releasing resources it may still be reading.
    const bool drained = Drain(drainTimeoutMs);
    if (m_workerThread) {
        m_stopWorker.store(true, std::memory_order_release);
        if (m_wakeEvent)
            SetEvent(m_wakeEvent);
        WaitForSingleObject(m_workerThread, INFINITE);
        CloseHandle(m_workerThread);
        m_workerThread = nullptr;
        m_workerThreadId = 0;
    }

    ReleaseResources();

    if (m_wakeEvent) {
        CloseHandle(m_wakeEvent);
        m_wakeEvent = nullptr;
    }
    if (m_device) {
        m_device->Release();
        m_device = nullptr;
    }

    m_submit = nullptr;
    m_submitSwap = nullptr;
    m_user = nullptr;
    m_initialized = false;
    m_draining = false;
    m_queueHead.store(0, std::memory_order_relaxed);
    m_queueTail.store(0, std::memory_order_relaxed);
    m_stopWorker.store(false, std::memory_order_relaxed);
    return drained;
}

} // namespace tsdc
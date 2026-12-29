#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "ps2_profiler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <type_traits>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
    extern std::atomic<uint64_t> g_triJoined;
    extern std::atomic<uint64_t> g_triLists;
    std::vector<GSVertex> takeTriBuffer(size_t count);
    void recycleTriBuffer(std::vector<GSVertex> &&buffer);

    // Bounds how far the producer may run ahead so latency and memory stay small.
    constexpr uint64_t kMaxInFlight = 32768u;
    // How long the worker polls for the next command before it sleeps. A
    // scene sends a primitive every few microseconds; sleeping between them
    // made each one cost the producer a wake syscall.
    // VU1 spends longer than a few primitives between kicks. A 200us spin let
    // the worker sleep in those gaps, and each following kick paid a wake.
    constexpr std::chrono::microseconds kWorkerSpin{1500};
}

bool GSThreadedBackend::EnabledByEnvironment()
{
    const char *value = std::getenv("PS2X_GS_THREAD");
    return !(value && value[0] == '0');
}

GSThreadedBackend::GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner)
    : m_inner(std::move(inner))
{
    if (auto *cpu = dynamic_cast<GSCpuBackend *>(m_inner.get()))
    {
        const char *defer = std::getenv("PS2X_GS_DEFER");
        cpu->SetDeferTriangles(!(defer && defer[0] == '0'));
    }
    m_worker = std::thread([this] { WorkerLoop(); });
#if defined(_WIN32)
    SetThreadDescription(m_worker.native_handle(), L"GSThread");
#endif
}

GSThreadedBackend::~GSThreadedBackend()
{
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stop = true;
    }
    m_workAvailable.notify_all();
    if (m_worker.joinable())
        m_worker.join();
    if (std::getenv("PS2X_GS_REPLAY"))
        std::fprintf(stderr, "[gs:replay] triangle lists %llu, joined triangles %llu\n",
                     static_cast<unsigned long long>(g_triLists.load()), static_cast<unsigned long long>(g_triJoined.load()));
}


void GSThreadedBackend::Push(Command &&command)
{
    std::unique_lock<std::mutex> lock(m_queueMutex);
    if (m_submitted - m_completed >= kMaxInFlight)
        m_progress.wait(lock, [this] { return m_submitted - m_completed < kMaxInFlight / 2u; });
    m_pending.push_back(std::move(command));
    ++m_submitted;
    m_pendingCount.store(static_cast<uint32_t>(m_pending.size()), std::memory_order_release);
    lock.unlock();
    if (m_workerWaiting.load(std::memory_order_acquire))
        m_workAvailable.notify_one();
}

void GSThreadedBackend::Drain() const
{
    std::unique_lock<std::mutex> lock(m_queueMutex);
    const uint64_t target = m_submitted;
    m_progress.wait(lock, [this, target] { return m_completed >= target; });
}

void GSThreadedBackend::WorkerLoop()
{
    ps2xperf::registerThread(ps2xperf::kGsDraw);
    std::vector<Command> batch;
    for (;;)
    {
        const uint64_t spinStart = __rdtsc();
        if (m_pendingCount.load(std::memory_order_acquire) == 0u)
        {
            const auto spinEnd = std::chrono::steady_clock::now() + kWorkerSpin;
            for (uint32_t spin = 0;; ++spin)
            {
                if (m_pendingCount.load(std::memory_order_acquire) != 0u)
                    break;
                _mm_pause();
                if ((spin & 63u) == 63u && std::chrono::steady_clock::now() >= spinEnd)
                    break;
            }
        }
        ps2xperf::addSpin(__rdtsc() - spinStart);
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            if (m_pending.empty() && !m_stop)
            {
                // The flag is set with the mutex held, before the predicate is
                // checked, so a push either is already visible here or sees
                // the flag after it unlocks.
                m_workerWaiting.store(true, std::memory_order_release);
                m_workAvailable.wait(lock, [this] { return m_stop || !m_pending.empty(); });
                m_workerWaiting.store(false, std::memory_order_release);
            }
            if (m_pending.empty())
                return;
            batch.swap(m_pending);
            m_pendingCount.store(0u, std::memory_order_release);
        }

        for (Command &command : batch)
        {
            try
            {
                Execute(command);
            }
            catch (...)
            {
            }
        }

        const size_t count = batch.size();
        batch.clear();
        bool idle = false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            idle = m_pending.empty();
        }
        // The inner backend may hold queued draws; finish them before anyone
        // waiting on m_completed can observe VRAM.
        if (idle)
        {
            std::lock_guard<std::mutex> execution(m_executeMutex);
            try
            {
                m_inner->Flush();
            }
            catch (...)
            {
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_completed += count;
        }
        m_progress.notify_all();
    }
}

void GSThreadedBackend::Execute(Command &command)
{
    std::lock_guard<std::mutex> execution(m_executeMutex);
    std::visit(
        [this](auto &cmd)
        {
            using T = std::decay_t<decltype(cmd)>;
            if constexpr (std::is_same_v<T, GSPrimitiveBatch>)
                m_inner->Submit(cmd);
            else if constexpr (std::is_same_v<T, TriListCmd>)
            {
                if (auto *cpu = dynamic_cast<GSCpuBackend *>(m_inner.get()))
                {
                    cpu->SubmitTriangles(cmd.state, cmd.verts.data(), static_cast<uint32_t>(cmd.verts.size()));
                    recycleTriBuffer(std::move(cmd.verts));
                    return;
                }
                GSPrimitiveBatch batch;
                batch.state = cmd.state;
                batch.vertexCount = 3u;
                for (size_t i = 0; i + 2u < cmd.verts.size(); i += 3u)
                {
                    batch.vertices[0] = cmd.verts[i];
                    batch.vertices[1] = cmd.verts[i + 1u];
                    batch.vertices[2] = cmd.verts[i + 2u];
                    m_inner->Submit(batch);
                }
                recycleTriBuffer(std::move(cmd.verts));
            }
            else if constexpr (std::is_same_v<T, LoadClutCmd>)
                m_inner->LoadClut(cmd.tex0, cmd.texclut);
            else if constexpr (std::is_same_v<T, GSTransferCommand>)
                m_inner->BeginTransfer(cmd);
            else if constexpr (std::is_same_v<T, UploadCmd>)
                m_inner->UploadImage(cmd.data.data(), static_cast<uint32_t>(cmd.data.size()));
            else if constexpr (std::is_same_v<T, FlushCmd>)
                m_inner->Flush();
            else if constexpr (std::is_same_v<T, TextureFlushCmd>)
                m_inner->TextureFlush();
            else if constexpr (std::is_same_v<T, LatchPresentCmd>)
                m_inner->LatchPresent(cmd.fbp);
            else if constexpr (std::is_same_v<T, SyncCmd>)
                m_inner->Sync(cmd.reason);
            else if constexpr (std::is_same_v<T, ClearCmd>)
                (void)m_inner->ClearFramebuffer(cmd.context, cmd.rgba);
            else if constexpr (std::is_same_v<T, WriteVramCmd>)
                m_inner->WriteVram(cmd.psm, cmd.base, cmd.bw, cmd.x, cmd.y, cmd.value);
            else if constexpr (std::is_same_v<T, PresentCmd>)
            {
                m_inner->Sync(GSSyncReason::Presentation);
                PresentationFrame frame = m_inner->Present(cmd.request);
                if (frame)
                {
                    std::lock_guard<std::mutex> present(m_presentMutex);
                    m_lastPresent = std::move(frame);
                }
            }
        },
        command);
}

void GSThreadedBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    m_inner->Initialize(vram, vramSize);
}

void GSThreadedBackend::Reset()
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    m_inner->Reset();
}

void GSThreadedBackend::LatchPresent(uint32_t fbp)
{
    Push(LatchPresentCmd{fbp});
}

namespace
{
    // Triangles joined to a waiting list, and lists started (PS2X_GS_REPLAY
    // prints them, to show the list path was exercised).
    std::atomic<uint64_t> g_triJoined{0};
    std::atomic<uint64_t> g_triLists{0};
    constexpr size_t kMaxListVerts = 288u;

    std::mutex g_triPoolMutex;
    std::vector<std::vector<GSVertex>> g_triPool;

    std::vector<GSVertex> takeTriBuffer(size_t count)
    {
        std::vector<GSVertex> buffer;
        {
            std::lock_guard<std::mutex> lock(g_triPoolMutex);
            if (!g_triPool.empty())
            {
                buffer = std::move(g_triPool.back());
                g_triPool.pop_back();
            }
        }
        buffer.clear();
        if (buffer.capacity() < count)
            buffer.reserve(count);
        return buffer;
    }

    void recycleTriBuffer(std::vector<GSVertex> &&buffer)
    {
        buffer.clear();
        std::lock_guard<std::mutex> lock(g_triPoolMutex);
        if (g_triPool.size() < 4096u)
            g_triPool.push_back(std::move(buffer));
    }
}

void GSThreadedBackend::Submit(const GSPrimitiveBatch &batch)
{
    static const bool s_join = []()
    {
        const char *value = std::getenv("PS2X_GS_JOIN"); // =0: one command per primitive
        return !(value && value[0] == '0');
    }();
    const uint8_t type = batch.state.prim.type;
    if (!s_join || batch.vertexCount != 3u ||
        (type != GS_PRIM_TRIANGLE && type != GS_PRIM_TRISTRIP && type != GS_PRIM_TRIFAN))
    {
        Push(batch);
        return;
    }
    // A triangle with the state of the last command still waiting joins it.
    // It is the last one, so the order of the stream does not change, and it
    // only happens while the worker is behind. Padding bytes can differ
    // between equal states; that costs a join, never a wrong one.
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (!m_pending.empty())
        {
            TriListCmd *last = std::get_if<TriListCmd>(&m_pending.back());
            if (last && last->verts.size() < kMaxListVerts &&
                std::memcmp(&last->state, &batch.state, sizeof(GSDrawState)) == 0)
            {
                last->verts.insert(last->verts.end(), batch.vertices.begin(), batch.vertices.end());
                g_triJoined.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        }
    }
    TriListCmd cmd;
    std::memcpy(&cmd.state, &batch.state, sizeof(GSDrawState));
    cmd.verts = takeTriBuffer(3u);
    cmd.verts.insert(cmd.verts.end(), batch.vertices.begin(), batch.vertices.end());
    g_triLists.fetch_add(1u, std::memory_order_relaxed);
    Push(std::move(cmd));
}

void GSThreadedBackend::SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count)
{
    uint32_t offset = 0u;
    while (offset + 2u < count)
    {
        uint32_t tris = (count - offset) / 3u;
        {
            // Joins the last waiting list, like Submit().
            std::lock_guard<std::mutex> lock(m_queueMutex);
            TriListCmd *last = m_pending.empty() ? nullptr : std::get_if<TriListCmd>(&m_pending.back());
            if (last && last->verts.size() < kMaxListVerts &&
                std::memcmp(&last->state, &state, sizeof(GSDrawState)) == 0)
            {
                const uint32_t join = std::min<uint32_t>(tris, static_cast<uint32_t>((kMaxListVerts - last->verts.size()) / 3u));
                last->verts.insert(last->verts.end(), vertices + offset, vertices + offset + join * 3u);
                offset += join * 3u;
                g_triJoined.fetch_add(join, std::memory_order_relaxed);
                continue;
            }
        }
        tris = std::min<uint32_t>(tris, static_cast<uint32_t>(kMaxListVerts / 3u));
        g_triLists.fetch_add(1u, std::memory_order_relaxed);
        TriListCmd cmd;
        std::memcpy(&cmd.state, &state, sizeof(GSDrawState));
        cmd.verts = takeTriBuffer(static_cast<size_t>(tris) * 3u);
        cmd.verts.insert(cmd.verts.end(), vertices + offset, vertices + offset + tris * 3u);
        Push(std::move(cmd));
        offset += tris * 3u;
    }
}

void GSThreadedBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    Push(LoadClutCmd{tex0, texclut});
}

void GSThreadedBackend::BeginTransfer(const GSTransferCommand &command)
{
    Push(command);
}

void GSThreadedBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    UploadCmd upload;
    if (data && sizeBytes)
        upload.data.assign(data, data + sizeBytes);
    Push(std::move(upload));
}

void GSThreadedBackend::Flush()
{
    Push(FlushCmd{});
}

void GSThreadedBackend::TextureFlush()
{
    Push(TextureFlushCmd{});
}

void GSThreadedBackend::Sync(GSSyncReason reason)
{
    Push(SyncCmd{reason});
    // The window thread and the game thread both call these while a lock the
    // raster thread must not wait on is held. Waiting here deadlocks that window.
    if (reason == GSSyncReason::Finish || reason == GSSyncReason::Presentation)
        return;
    Drain();
}

void GSThreadedBackend::WaitIdle()
{
    Drain();
}

PresentationFrame GSThreadedBackend::Present(const GSPresentationRequest &request)
{
    // Never wait on the worker here. A busy splash keeps m_executeMutex for whole
    // sprites; waiting on it left the window on the magenta placeholder forever.
    // The frame returned is the newest one the worker has finished, so it lags
    // the request by the queue depth but always matches its own registers.
    Push(PresentCmd{request});
    std::lock_guard<std::mutex> present(m_presentMutex);
    return m_lastPresent;
}

bool GSThreadedBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    Push(ClearCmd{context, rgba});
    return context.frame.fbw != 0u;
}

uint32_t GSThreadedBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    return m_inner->ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSThreadedBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    return m_inner->ReadVram(psm, base, bw, x, y);
}

void GSThreadedBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    Push(WriteVramCmd{psm, base, bw, x, y, value});
}

void GSThreadedBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    m_inner->SnapshotVram(out);
}

GSTransferSnapshot GSThreadedBackend::GetTransferSnapshot() const
{
    Drain();
    std::lock_guard<std::mutex> execution(m_executeMutex);
    return m_inner->GetTransferSnapshot();
}

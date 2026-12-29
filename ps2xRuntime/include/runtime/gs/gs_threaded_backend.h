#pragma once

#include "runtime/gs/gs_backend.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

// Runs another backend on a dedicated thread. Commands without results are
// queued in order; anything that returns data waits for every command queued
// before it, so callers observe the same VRAM as the synchronous backend.
class GSThreadedBackend final : public GSRasterBackend
{
public:
    explicit GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner);
    ~GSThreadedBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    // One queue item for a run of triangles that share a draw state. The
    // worker expands them into the inner backend's submits.
    void SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count);
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void LatchPresent(uint32_t fbp) override;
    void Sync(GSSyncReason reason) override;
    void WaitIdle() override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    static bool EnabledByEnvironment();

private:
    struct TriListCmd
    {
        GSDrawState state{};
        std::vector<GSVertex> verts;
    };
    struct LoadClutCmd
    {
        GSTex0Reg tex0;
        GSTexClutReg texclut;
    };
    struct UploadCmd
    {
        std::vector<uint8_t> data;
    };
    struct FlushCmd
    {
    };
    struct TextureFlushCmd
    {
    };
    struct SyncCmd
    {
        GSSyncReason reason;
    };
    struct ClearCmd
    {
        GSContext context;
        uint32_t rgba;
    };
    struct WriteVramCmd
    {
        uint32_t psm, base, bw, x, y, value;
    };
    // Display registers must be resolved against VRAM at the same point in the
    // command stream; pairing them with older VRAM shows half-drawn buffers.
    struct PresentCmd
    {
        GSPresentationRequest request;
    };
    struct LatchPresentCmd
    {
        uint32_t fbp;
    };
    using Command = std::variant<GSPrimitiveBatch, TriListCmd, LoadClutCmd, GSTransferCommand, UploadCmd,
                                 FlushCmd, TextureFlushCmd, SyncCmd, ClearCmd, WriteVramCmd, PresentCmd,
                                 LatchPresentCmd>;

    void Push(Command &&command);
    void Drain() const;
    void WorkerLoop();
    void Execute(Command &command);

    std::unique_ptr<GSRasterBackend> m_inner;
    // Held for the whole of one command and for any call that reads VRAM back,
    // so a snapshot cannot observe a primitive that is half written.
    mutable std::mutex m_executeMutex;
    mutable std::mutex m_queueMutex;
    mutable std::mutex m_presentMutex;
    mutable std::condition_variable m_workAvailable;
    mutable std::condition_variable m_progress;
    std::vector<Command> m_pending;
    // Mirrors m_pending.size() so the worker can poll without the mutex.
    std::atomic<uint32_t> m_pendingCount{0};
    // Set while the worker sleeps on m_workAvailable; a producer only pays
    // for a wake when it is.
    std::atomic<bool> m_workerWaiting{false};
    uint64_t m_submitted = 0;
    uint64_t m_completed = 0;
    PresentationFrame m_lastPresent;
    bool m_stop = false;
    std::thread m_worker;
};

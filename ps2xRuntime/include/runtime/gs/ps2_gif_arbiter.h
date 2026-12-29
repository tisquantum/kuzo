#ifndef PS2_GIF_ARBITER_H
#define PS2_GIF_ARBITER_H

#include <cstdint>
#include <functional>
#include <vector>

enum class GifPathId : uint8_t
{
    Path1 = 1,
    Path2 = 2,
    Path3 = 3,
};

struct GifArbiterPacket
{
    GifPathId pathId;
    bool path2DirectHl = false;
    bool path3Image = false;
    std::vector<uint8_t> data;
};

class GifArbiter
{
public:
    using ProcessPacketFn = std::function<void(const uint8_t *, uint32_t)>;
    // Takes each drained batch, already in arbitration order, instead of
    // processing it here (the async GS stage).
    using BatchSinkFn = std::function<void(std::vector<GifArbiterPacket> &&)>;

    GifArbiter() = default;
    explicit GifArbiter(ProcessPacketFn processFn);

    void setProcessPacketFn(ProcessPacketFn fn) { m_processFn = std::move(fn); }
    void setBatchSink(BatchSinkFn fn) { m_batchSink = std::move(fn); }
    void process(const uint8_t *data, uint32_t sizeBytes) const
    {
        if (m_processFn)
            m_processFn(data, sizeBytes);
    }

    void submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl = false);

    void drain();
    bool empty() const { return m_queue.empty(); }

    // Hands a processed batch's packet buffers back for reuse; submit() takes
    // from them, so steady-state packets do not touch the heap.
    static void recycle(std::vector<GifArbiterPacket> &batch);

private:
    ProcessPacketFn m_processFn;
    BatchSinkFn m_batchSink;
    std::vector<GifArbiterPacket> m_queue;

    static bool isImagePacket(const uint8_t *data, uint32_t sizeBytes);
    static uint8_t pathPriority(GifPathId id);
};

#endif

#include "runtime/gs/ps2_gif_arbiter.h"
#include <algorithm>
#include <cstring>
#include <mutex>

namespace
{
    // Packet buffers already sized by earlier packets. The GS stage returns a
    // batch's buffers in one go; a submitting thread takes them in bulk.
    constexpr size_t kMaxPooled = 16384u;
    std::mutex g_poolMutex;
    std::vector<std::vector<uint8_t>> g_pool;
    thread_local std::vector<std::vector<uint8_t>> t_pool;

    std::vector<uint8_t> takeBuffer()
    {
        if (t_pool.empty())
        {
            std::lock_guard<std::mutex> lock(g_poolMutex);
            t_pool.swap(g_pool);
        }
        if (t_pool.empty())
            return {};
        std::vector<uint8_t> buffer = std::move(t_pool.back());
        t_pool.pop_back();
        return buffer;
    }
}

void GifArbiter::recycle(std::vector<GifArbiterPacket> &batch)
{
    std::lock_guard<std::mutex> lock(g_poolMutex);
    for (GifArbiterPacket &packet : batch)
    {
        if (g_pool.size() >= kMaxPooled)
            break;
        if (packet.data.capacity() != 0u)
            g_pool.push_back(std::move(packet.data));
    }
    batch.clear();
}

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
    return flg == 2u || flg == 3u;
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    pkt.data = takeBuffer();
    pkt.data.assign(data, data + sizeBytes);
    m_queue.push_back(std::move(pkt));
}

void GifArbiter::drain()
{
    if (!m_processFn)
        return;

    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [](const GifArbiterPacket &a, const GifArbiterPacket &b)
                     {
                         // DIRECTHL cannot preempt PATH3 IMAGE transfers.
                         if (a.path2DirectHl != b.path2DirectHl || a.path3Image != b.path3Image)
                         {
                             if (a.path3Image && b.path2DirectHl)
                                 return true;
                             if (a.path2DirectHl && b.path3Image)
                                 return false;
                         }
                         return pathPriority(a.pathId) < pathPriority(b.pathId);
                     });

    if (m_batchSink)
    {
        if (!m_queue.empty())
        {
            // The sink usually moves the packets out and leaves the vector
            // with its capacity, so the queue does not regrow every batch.
            m_batchSink(std::move(m_queue));
            m_queue.clear();
        }
        return;
    }

    for (size_t i = 0; i < m_queue.size(); ++i)
    {
        auto &pkt = m_queue[i];
        if (!pkt.data.empty())
        {
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
        }
    }
    m_queue.clear();
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}

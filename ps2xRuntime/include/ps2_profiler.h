#ifndef PS2_PROFILER_H
#define PS2_PROFILER_H

#include <cstdint>

// Sampling profiler enabled with PS2X_PROFILE=1. Writes a per-thread report to
// PS2X_PROFILE_OUT (default ps2_profile.txt) every few seconds and on stop.
// frameSignature is polled each sample; every change counts as one guest frame.
void ps2xProfilerStart(uint64_t (*frameSignature)(void *), void *userData);
void ps2xProfilerStop();

// Live frame statistics for the on-screen counter (F3) and ps2x_perf.csv.
// Thread times are CPU time per game frame, so waiting does not count.
namespace ps2xperf
{
    enum Stage
    {
        kGame,    // EE thread: the recompiled game
        kVif,     // DMA/VIF decoding
        kVu1,     // VU1 programs
        kGsParse, // GIF packets
        kGsDraw,  // GS backend, Vulkan recording
        kStages
    };

    struct Snapshot
    {
        double fps = 0.0;
        double ms = 0.0;      // average frame time of the last half second
        double worstMs = 0.0; // slowest frame of the last two seconds
        double stageMs[kStages] = {};
        double gpuMs = 0.0;
    };

    void registerThread(Stage stage); // the calling thread does this stage's work
    void addSpin(uint64_t tsc);       // GS draw thread: polling, not work
    void addGpu(double ns);
    void frame(uint64_t draws);       // GS draw thread, once per game frame
    Snapshot get();
}

#endif

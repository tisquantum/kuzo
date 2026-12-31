#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Optional ray tracing with NVIDIA's RTX Remix runtime. (ps2_remix.cpp)
//
// Remix replaces Direct3D 9 and ray traces what a program draws with it. So
// this draws the game's scene a second time, with Direct3D 9: every triangle
// that reaches the GS is put back into the level's space with the camera it
// was drawn with, and everything flat (the hud, text, fades) goes on top. The
// Vulkan renderer keeps running below at the original resolution, and is what
// shows during movies, loading, and while the options menu is open.
//
// The runtime isn't part of Kuzo. The launcher gets it from NVIDIA's releases,
// checks it, and puts it in <data folder>/rtx-remix.
//
// Testing: PS2X_REMIX_D3D9=<dll> uses that library instead, such as Windows'
// own d3d9.dll, which draws the same scene without ray tracing.
// PS2X_REMIX_LOG=1 writes what a frame was made of every few seconds, and
// PS2X_REMIX_SHOT=<name> a picture of it, <name>_1.bmp and on.
namespace ps2x::remix
{
    // tCamera::Build's numbers. A point (x, y, z) in view space is on screen at
    // centre + scale * (x, y) / z, with depth depthC + depthD / z.
    struct Camera
    {
        float scale[2] = {};
        float centre[2] = {};
        float depthC = 0.0f, depthD = 0.0f;
        float nearest = 0.0f, farthest = 0.0f;
        float toWorld[16] = {}; // rows: right, down or up, forward, position
        bool valid = false;
    };

    struct Pixels
    {
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> rgba; // alpha 128 is opaque, as on the GS
    };

    // The distance ahead of a GS vertex by its depth; 0 when the depth can't be
    // from this camera. A vertex with a texture also has 1 / distance (q), and
    // that is exact, where the depth has 16 bits.
    float distanceOf(const Camera &camera, float depth);
    // The point in the level of a GS vertex at that distance.
    void unproject(const Camera &camera, float x, float y, float distance, float *world);

    // Whether the runtime is there, and the folder it belongs in.
    std::filesystem::path runtimeFolder();
    bool installed();

    // On: wanted in the settings, installed, and it hasn't failed.
    bool active();
    std::string problem(); // why it isn't running, when it should be

    // Game thread: a camera of the frame being built (it makes one for shadows
    // too, and the right one is found by its depths); and that the frame is
    // complete, which is when it is numbered.
    void setCamera(const Camera &camera);
    void frameBuilt(uint64_t frame);
    // GS thread, in drawing order.
    void draw(const GSDrawState &state, const GSVertex *vertices, uint32_t count, const std::shared_ptr<const Pixels> &texture,
              bool fromTarget);
    void frameDrawn(uint64_t frame);
    // Presenting thread: true when the ray traced picture is what shows.
    bool present(void *parentWindow, bool hidden);
    // The player closed the game: Remix didn't end it, however early this is.
    void closing();
    void stop();
}

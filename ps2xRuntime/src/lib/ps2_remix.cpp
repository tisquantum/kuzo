#include "runtime/ps2_remix.h"

#include "runtime/ps2_settings.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ps2x::remix
{
    float distanceOf(const Camera &camera, float depth)
    {
        // depth = depthC + depthD / distance
        const float over = (depth - camera.depthC) / camera.depthD;
        if (!(over > 1.0e-6f))
            return 0.0f;
        const float distance = 1.0f / over;
        return distance < camera.nearest * 0.5f || distance > camera.farthest * 1.05f ? 0.0f : distance;
    }

    void unproject(const Camera &camera, float x, float y, float distance, float *world)
    {
        const float across = (x - camera.centre[0]) * distance / camera.scale[0];
        const float down = (y - camera.centre[1]) * distance / camera.scale[1];
        const float *m = camera.toWorld;
        for (int i = 0; i < 3; ++i)
            world[i] = across * m[i] + down * m[4 + i] + distance * m[8 + i] + m[12 + i];
    }

    std::filesystem::path runtimeFolder() { return std::filesystem::current_path() / "rtx-remix"; }
}

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ps2x::remix
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr uint32_t kFrames = 8;

        struct Vertex // as the GS has it, without the drawing offset
        {
            float x, y, z, s, t, q;
            uint32_t rgba, fog; // 255 is none
        };

        struct State
        {
            float offset[2];
            uint32_t width, height; // of the scissor
            uint32_t alpha;         // A, B, C, D, FIX when blending
            uint8_t blend, depthTest, depthWrite, alphaTest, alphaRef, sprite, fst, clampU, clampV, noTextureAlpha, decal, linear, fog, pad[3];
        };
        static_assert(sizeof(State) == 36, "compared as bytes");

        struct Batch
        {
            State state{};
            std::shared_ptr<const Pixels> texture;
            uint32_t first = 0, count = 0;
        };

        struct Frame
        {
            std::vector<Vertex> vertices;
            std::vector<Batch> batches;
            uint32_t fogColour = 0; // as Direct3D has it
            Camera camera;
            std::vector<Camera> cameras; // all that were built for it
            void clear()
            {
                vertices.clear();
                batches.clear();
                camera = {};
                cameras.clear();
            }
        };

        // Shared between the game, GS and presenting threads.
        std::mutex g_mutex;
        std::vector<Camera> g_cameras;                        // game thread
        std::array<std::vector<Camera>, kFrames + 1> g_built; // by frame number
        Frame g_collecting;                      // GS thread
        std::unique_ptr<Frame> g_waiting, g_spare;
        std::string g_problem;

        std::atomic<bool> g_failed{false}, g_showing{false}, g_quit{false}, g_hidden{true};
        std::atomic<HWND> g_parent{nullptr};
        HANDLE g_wake = nullptr;
        std::thread g_thread;

        const char *testLibrary()
        {
            static const char *const value = std::getenv("PS2X_REMIX_D3D9");
            return value && *value ? value : nullptr;
        }

        void fail(const std::string &why)
        {
            std::fprintf(stderr, "[remix] %s\n", why.c_str());
            std::lock_guard<std::mutex> lock(g_mutex);
            g_problem = why;
            g_failed = true;
            g_showing = false;
        }

        fs::path startingFile() { return runtimeFolder() / "starting.txt"; }

        struct SceneVertex
        {
            float x, y, z, nx, ny, nz;
            D3DCOLOR colour;
            float u, v;
        };
        constexpr DWORD kSceneFormat = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1;

        D3DCOLOR colourOf(uint32_t rgba, float scale)
        {
            const auto channel = [&](int shift)
            { return static_cast<uint32_t>(std::min(255.0f, static_cast<float>((rgba >> shift) & 255u) * scale)); };
            return D3DCOLOR_ARGB(std::min(255u, (rgba >> 24) * 2u), channel(0), channel(8), channel(16));
        }

        class Renderer
        {
        public:
            ~Renderer()
            {
                for (auto &[key, entry] : m_textures)
                    entry.texture->Release();
                if (m_buffer)
                    m_buffer->Release();
                if (m_device)
                    m_device->Release();
                if (m_d3d)
                    m_d3d->Release();
                if (m_window)
                    DestroyWindow(m_window);
                // The library stays: Remix isn't made to be unloaded.
            }

            bool start()
            {
                m_parent = g_parent;
                WNDCLASSW wc{};
                wc.lpfnWndProc = DefWindowProcW;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"KuzoRemix";
                wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
                RegisterClassW(&wc);
                place();
                m_window = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_CLIPSIBLINGS, m_x, m_y, m_width, m_height, m_parent,
                                           nullptr, wc.hInstance, nullptr);
                if (!m_window)
                    return refuse("no window for ray tracing");
                const fs::path library = testLibrary() ? fs::path(testLibrary()) : runtimeFolder() / ".trex" / "d3d9.dll";
                if (!testLibrary())
                {
                    // Remix ends the program when it can't go on. If that
                    // happened the last time, it gets a second try with as
                    // little as possible, and then the game comes without it.
                    std::string last;
                    if (std::ifstream in(startingFile()); in)
                        std::getline(in, last);
                    const bool safe = !last.empty();
                    if (last == kSafely)
                    {
                        std::error_code ec;
                        fs::remove(startingFile(), ec);
                        ps2x::settings::Values values = ps2x::settings::get();
                        values.rayTracing = false;
                        ps2x::settings::set(values);
                        return refuse("Ray tracing is off again: RTX Remix ended the game twice while it was starting. "
                                      "It needs a graphics card with ray tracing and a current driver.");
                    }
                    std::ofstream(startingFile()) << (safe ? kSafely : "RTX Remix is starting") << '\n';
                    if (safe)
                        std::fprintf(stderr, "[remix] it ended the game the last time, so it starts with less\n");
                    configure(safe);
                    SetDllDirectoryW((runtimeFolder() / ".trex").c_str()); // the libraries it loads later
                }
                const HMODULE module = LoadLibraryExW(library.c_str(), nullptr, library.is_absolute() ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
                if (!module)
                    return refuse("RTX Remix couldn't be loaded (error " + std::to_string(GetLastError()) + ")");
                using Create = IDirect3D9 *(WINAPI *)(UINT);
                const auto create = reinterpret_cast<Create>(reinterpret_cast<void *>(GetProcAddress(module, "Direct3DCreate9")));
                m_d3d = create ? create(D3D_SDK_VERSION) : nullptr;
                if (!m_d3d)
                    return refuse("RTX Remix didn't start. It needs a graphics card with ray tracing and a current driver.");
                D3DPRESENT_PARAMETERS present = parameters();
                const HRESULT made = m_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_window,
                                                         D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, &m_device);
                if (FAILED(made))
                    return refuse("RTX Remix couldn't use this graphics card. It needs one with ray tracing and a current driver.");
                std::fprintf(stderr, "[remix] running at %dx%d\n", m_width, m_height);
                return true;
            }

            void show(bool visible)
            {
                if (visible == m_visible)
                    return;
                m_visible = visible;
                SetWindowPos(m_window, HWND_TOP, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
                g_showing = visible;
            }

            // False when the device is gone for good.
            bool draw(Frame &frame)
            {
                chooseCamera(frame);
                m_unplaced += !frame.camera.valid;
                if (m_lost && !reset())
                    return true;
                if (place())
                {
                    SetWindowPos(m_window, HWND_TOP, m_x, m_y, m_width, m_height, SWP_NOACTIVATE);
                    if (!reset())
                        return true;
                }
                log(frame);
                if (!frame.camera.valid || !hasScene(frame))
                {
                    // A few frames, so that a cut doesn't flash the other picture.
                    if (++m_flat > 3)
                        show(false);
                    if (m_flat > 60)
                        m_cells.clear(); // another level comes
                    return true;
                }
                m_flat = 0;
                m_device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
                if (FAILED(m_device->BeginScene()))
                    return true;
                setCamera(frame);
                measureFog(frame);
                // What is flat goes on top, except what the scene covers: the
                // game clears the picture and its depth with sprites.
                m_flats.clear();
                bool begun = false;
                m_sky = 0;
                for (const Batch &batch : frame.batches)
                {
                    if (inSky(frame, batch))
                    {
                        m_sky += batch.count;
                        drawScene(frame, batch, true);
                    }
                    else if (inScene(frame, batch))
                    {
                        begun = true;
                        drawScene(frame, batch, false);
                    }
                    else if (begun && !(batch.state.sprite && batch.state.depthWrite && batch.state.depthTest == 1u && !batch.state.blend && !batch.texture))
                        m_flats.push_back(&batch);
                }
                for (const Batch *batch : m_flats)
                    drawFlat(frame, *batch);
                addLights();
                m_device->EndScene();
                if (testLibrary())
                    shoot(true); // Windows' own front buffer would be the screen
                const HRESULT shown = m_device->Present(nullptr, nullptr, nullptr, nullptr);
                if (shown == D3DERR_DEVICELOST || shown == D3DERR_DEVICENOTRESET)
                    m_lost = true;
                else if (FAILED(shown))
                    return refuse("RTX Remix stopped working");
                if (!testLibrary())
                    shoot(false);
                if (!m_started && !testLibrary() && m_frames > 600u)
                {
                    m_started = true;
                    std::error_code ec;
                    fs::remove(startingFile(), ec);
                }
                show(!g_hidden);
                forgetTextures();
                return true;
            }

        private:
            struct Entry
            {
                IDirect3DTexture9 *texture = nullptr;
                std::weak_ptr<const Pixels> pixels;
            };

            bool refuse(const std::string &why)
            {
                fail(why);
                if (std::error_code ec; !testLibrary())
                    fs::remove(startingFile(), ec); // it said no, but didn't end the game
                return false;
            }

            // Starting values. What the player changes in Remix's own menu is
            // saved in rtx.conf in the data folder, which this never touches.
            static constexpr const char *kSafely = "RTX Remix is starting safely";

            void configure(bool safe)
            {
                const fs::path file = runtimeFolder() / "kuzo.conf";
                std::ofstream(file) << "# Written by Kuzo each time ray tracing starts.\n"
                                       "rtx.zUp = False\n"
                                       "rtx.skyBrightness = 1.7\n"
                                       "rtx.lightConversionDistantLightFixedIntensity = 2.5\n"
                                       "d3d9.maxEnabledLights = 256\n" // it has room for 8 otherwise
                                       // Frame generation is made for whole windows, and
                                       // cards of the 40 and 50 series would have it on.
                                       "rtx.dlfg.enable = False\n"
                                       "rtx.leftHandedCoordinateSystem = True\n"
                                       "rtx.sceneScale = 0.0167\n" // Rau is 2.8 units tall
                                       "rtx.uniqueObjectDistance = 5\n"
                                       // A little light around the camera; the rest is addLights().
                                       "rtx.fallbackLightMode = 2\n"
                                       "rtx.fallbackLightType = 1\n"
                                       "rtx.fallbackLightRadius = 0.3\n"
                                       "rtx.fallbackLightRadiance = 0.5, 0.5, 0.5\n"
                                       // The same light all the time, or shade would be lifted until
                                       // what is lit burns out.
                                       "rtx.autoExposure.enabled = False\n"
                                       "rtx.volumetrics.enable = False\n" // the game's own fog instead
                                       "rtx.fogColorScale = 1.6\n"
                                       "rtx.fallbackLightPositionOffset = 0, 0.8, 0\n"
                                       "rtx.lightConversionSphereLightFixedRadius = 0.15\n"
                                       "rtx.orthographicIsUI = True\n"
                                    << (safe ? "rtx.graphicsPreset = 3\n"
                                               "rtx.isShaderExecutionReorderingSupported = False\n"
                                               "rtx.opacityMicromap.enable = False\n"
                                             : "")
                                    << (std::getenv("PS2X_REMIX_CONF") ? std::getenv("PS2X_REMIX_CONF") : "") << '\n'; // tests only
                SetEnvironmentVariableW(L"DXVK_RTX_CONFIG_FILE", file.c_str());
                SetEnvironmentVariableW(L"RTX_DLFG_ENABLE", L"0"); // counts for more than what Remix has saved
            }

            // The part of the window with the game's picture. True when it changed.
            bool place()
            {
                RECT rect{};
                GetClientRect(m_parent, &rect);
                const double aspect = ps2x::settings::get().aspect;
                int width = std::max(64L, rect.right), height = std::max(64L, rect.bottom);
                const int fullWidth = width, fullHeight = height;
                if (width > height * aspect)
                    width = static_cast<int>(height * aspect + 0.5);
                else
                    height = static_cast<int>(width / aspect + 0.5);
                const int x = (fullWidth - width) / 2, y = (fullHeight - height) / 2;
                const bool changed = x != m_x || y != m_y || width != m_width || height != m_height;
                m_x = x;
                m_y = y;
                m_width = width;
                m_height = height;
                return changed;
            }

            D3DPRESENT_PARAMETERS parameters() const
            {
                D3DPRESENT_PARAMETERS present{};
                present.BackBufferWidth = static_cast<UINT>(m_width);
                present.BackBufferHeight = static_cast<UINT>(m_height);
                present.BackBufferFormat = D3DFMT_X8R8G8B8;
                present.BackBufferCount = 1;
                present.SwapEffect = D3DSWAPEFFECT_DISCARD;
                present.hDeviceWindow = m_window;
                present.Windowed = TRUE;
                present.EnableAutoDepthStencil = TRUE;
                present.AutoDepthStencilFormat = D3DFMT_D24S8;
                present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
                return present;
            }

            bool reset()
            {
                D3DPRESENT_PARAMETERS present = parameters();
                m_lost = FAILED(m_device->Reset(&present)); // managed textures survive this
                return !m_lost;
            }

            // The sky and what is on the horizon: a small dome around the
            // camera, at the depth of nothing.
            static bool inSky(const Frame &frame, const Batch &batch)
            {
                const Vertex &v = frame.vertices[batch.first];
                if (batch.state.sprite || batch.state.depthTest < 2u || v.z >= 1.0f)
                    return false;
                // A backdrop without a picture is a sky too: the mist of the forest.
                return !batch.texture || (!batch.state.fst && v.q > 1.0e-6f && v.q * frame.camera.farthest > 2.0f);
            }

            static bool inScene(const Frame &frame, const Batch &batch)
            {
                if (batch.state.sprite)
                    return false;
                const Vertex *v = frame.vertices.data() + batch.first;
                const float distance = distanceOf(frame.camera, v->z);
                if (distance <= 0.0f)
                    return false;
                // The game's own 1/distance, where a texture needs it.
                if (!batch.state.fst && batch.texture)
                    return std::fabs(v->q * distance - 1.0f) < 0.05f;
                return batch.state.depthTest >= 2u;
            }

            // A vertex's own distance is exact, so it tells which camera gives
            // the same one; the last of those, as the game draws with it.
            void chooseCamera(Frame &frame)
            {
                uint32_t best = 0;
                frame.camera = {};
                const auto matches = [&](const Camera &camera)
                {
                    uint32_t count = 0;
                    for (const Batch &batch : frame.batches)
                    {
                        const Vertex &v = frame.vertices[batch.first];
                        if (!batch.state.sprite && !batch.state.fst && batch.texture && batch.state.depthTest >= 2u &&
                            std::fabs(v.q * distanceOf(camera, v.z) - 1.0f) < 0.05f)
                            count += batch.count;
                    }
                    return count;
                };
                for (const Camera &camera : frame.cameras)
                {
                    if (const uint32_t count = camera.valid ? matches(camera) : 0u; count && count >= best)
                    {
                        best = count;
                        frame.camera = camera;
                    }
                }
                // A view that stands still isn't built again: while a scroll with
                // a hint is up, only the scroll's own camera is.
                if (m_camera.valid && matches(m_camera) > best)
                    frame.camera = m_camera;
                else if (best)
                    m_camera = frame.camera;
            }

            // Tests only: the picture, from this device's own buffer.
            void shoot(bool back)
            {
                static const char *const name = std::getenv("PS2X_REMIX_SHOT");
                const auto now = std::chrono::steady_clock::now();
                if (!name || now - m_shot < std::chrono::seconds(3))
                    return;
                m_shot = now;
                IDirect3DSurface9 *from = nullptr, *to = nullptr;
                const D3DFORMAT format = back ? D3DFMT_X8R8G8B8 : D3DFMT_A8R8G8B8;
                D3DLOCKED_RECT locked{};
                if (SUCCEEDED(m_device->CreateOffscreenPlainSurface(static_cast<UINT>(m_width), static_cast<UINT>(m_height), format, D3DPOOL_SYSTEMMEM, &to, nullptr)) &&
                    (back ? SUCCEEDED(m_device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &from)) && SUCCEEDED(m_device->GetRenderTargetData(from, to))
                          : SUCCEEDED(m_device->GetFrontBufferData(0, to))) &&
                    SUCCEEDED(to->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
                {
                    BITMAPINFOHEADER info{sizeof(info), m_width, -m_height, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
                    BITMAPFILEHEADER file{0x4D42, 0, 0, 0, sizeof(file) + sizeof(info)};
                    std::ofstream out(std::string(name) + "_" + std::to_string(++m_shots) + ".bmp", std::ios::binary);
                    out.write(reinterpret_cast<const char *>(&file), sizeof(file));
                    out.write(reinterpret_cast<const char *>(&info), sizeof(info));
                    for (int y = 0; y < m_height; ++y)
                        out.write(static_cast<const char *>(locked.pBits) + static_cast<ptrdiff_t>(y) * locked.Pitch, static_cast<std::streamsize>(m_width) * 4);
                    to->UnlockRect();
                }
                else
                    std::fprintf(stderr, "[remix] no picture\n");
                if (from)
                    from->Release();
                if (to)
                    to->Release();
            }

            static bool hasScene(const Frame &frame)
            {
                uint32_t count = 0;
                for (const Batch &batch : frame.batches)
                {
                    if (batch.state.depthWrite && inScene(frame, batch))
                        count += batch.count;
                }
                return count > 300u;
            }

            void setCamera(const Frame &frame)
            {
                const Camera &camera = frame.camera;
                // Direct3D wants x to the right, y up and z ahead, and no
                // mirroring: if the game's axes mirror, the level is mirrored
                // here, and the view mirrors it back.
                const float sx = camera.scale[0] < 0.0f ? -1.0f : 1.0f, sy = camera.scale[1] < 0.0f ? 1.0f : -1.0f;
                float right[3], up[3], ahead[3];
                for (int i = 0; i < 3; ++i)
                {
                    right[i] = camera.toWorld[i] * sx;
                    up[i] = camera.toWorld[4 + i] * sy;
                    ahead[i] = camera.toWorld[8 + i];
                }
                const float turn = (up[1] * ahead[2] - up[2] * ahead[1]) * right[0] + (up[2] * ahead[0] - up[0] * ahead[2]) * right[1] +
                                   (up[0] * ahead[1] - up[1] * ahead[0]) * right[2];
                m_mirror = turn < 0.0f ? -1.0f : 1.0f;
                right[0] *= m_mirror;
                up[0] *= m_mirror;
                ahead[0] *= m_mirror;
                m_eye[0] = camera.toWorld[12] * m_mirror;
                m_eye[1] = camera.toWorld[13];
                m_eye[2] = camera.toWorld[14];
                D3DMATRIX view{};
                for (int i = 0; i < 3; ++i)
                {
                    view.m[i][0] = right[i];
                    view.m[i][1] = up[i];
                    view.m[i][2] = ahead[i];
                    view.m[3][0] -= m_eye[i] * right[i];
                    view.m[3][1] -= m_eye[i] * up[i];
                    view.m[3][2] -= m_eye[i] * ahead[i];
                }
                view.m[3][3] = 1.0f;
                const State &state = frame.batches.front().state;
                const float nearest = std::max(camera.nearest, 0.01f), farthest = camera.farthest;
                D3DMATRIX projection{};
                projection.m[0][0] = std::fabs(camera.scale[0]) * 2.0f / static_cast<float>(state.width);
                projection.m[1][1] = std::fabs(camera.scale[1]) * 2.0f / static_cast<float>(state.height);
                projection.m[2][2] = farthest / (farthest - nearest);
                projection.m[2][3] = 1.0f;
                projection.m[3][2] = -nearest * projection.m[2][2];
                m_view = view;
                m_projection = projection;
            }

            IDirect3DTexture9 *texture(const std::shared_ptr<const Pixels> &pixels)
            {
                if (!pixels)
                    return nullptr;
                Entry &entry = m_textures[pixels.get()];
                if (entry.texture && entry.pixels.lock() == pixels)
                    return entry.texture;
                if (entry.texture)
                    entry.texture->Release();
                entry = {};
                if (FAILED(m_device->CreateTexture(pixels->width, pixels->height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &entry.texture, nullptr)))
                {
                    m_textures.erase(pixels.get());
                    return nullptr;
                }
                D3DLOCKED_RECT locked{};
                if (SUCCEEDED(entry.texture->LockRect(0, &locked, nullptr, 0)))
                {
                    for (uint32_t y = 0; y < pixels->height; ++y)
                    {
                        uint32_t *row = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(locked.pBits) + static_cast<size_t>(y) * locked.Pitch);
                        for (uint32_t x = 0; x < pixels->width; ++x)
                        {
                            const uint32_t p = pixels->rgba[static_cast<size_t>(y) * pixels->width + x];
                            row[x] = D3DCOLOR_ARGB(std::min(255u, (p >> 24) * 2u), p & 255u, (p >> 8) & 255u, (p >> 16) & 255u);
                        }
                    }
                    entry.texture->UnlockRect(0);
                }
                entry.pixels = pixels;
                return entry.texture;
            }

            void forgetTextures()
            {
                if (++m_frames % 60u != 0u)
                    return;
                for (auto it = m_textures.begin(); it != m_textures.end();)
                {
                    if (it->second.pixels.expired())
                    {
                        it->second.texture->Release();
                        it = m_textures.erase(it);
                    }
                    else
                        ++it;
                }
            }

            // False when this blend has no counterpart, or none worth having.
            bool setState(const Batch &batch, bool scene, bool sky = false)
            {
                const State &state = batch.state;
                const auto set = [&](D3DRENDERSTATETYPE type, DWORD value) { m_device->SetRenderState(type, value); };
                set(D3DRS_LIGHTING, FALSE);
                set(D3DRS_CULLMODE, D3DCULL_NONE);
                set(D3DRS_ZENABLE, scene && !sky ? D3DZB_TRUE : D3DZB_FALSE);
                set(D3DRS_ZWRITEENABLE, scene && !sky && state.depthWrite);
                set(D3DRS_ZFUNC, state.depthTest >= 2u ? D3DCMP_LESSEQUAL : D3DCMP_ALWAYS);
                set(D3DRS_ALPHATESTENABLE, state.alphaTest != 0u);
                set(D3DRS_ALPHAFUNC, state.alphaTest == 7u ? D3DCMP_GREATER : D3DCMP_GREATEREQUAL);
                set(D3DRS_ALPHAREF, std::min(255u, state.alphaRef * 2u));

                // The game blends everything, to fade it into the distance. A
                // surface with depth is solid, with holes where its picture has them.
                const bool solid = scene && !sky && state.depthWrite && (state.alpha & 0xFFu) == 0x44u;
                if (solid)
                {
                    set(D3DRS_ALPHATESTENABLE, batch.texture && !state.noTextureAlpha);
                    set(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
                    set(D3DRS_ALPHAREF, 100);
                }
                set(D3DRS_ALPHABLENDENABLE, state.blend && !solid);
                if (state.blend && !solid)
                {
                    const uint32_t a = state.alpha & 3u, b = (state.alpha >> 2) & 3u, c = (state.alpha >> 4) & 3u, d = (state.alpha >> 6) & 3u;
                    const uint32_t fix = std::min(255u, (state.alpha >> 8) * 2u);
                    if (c == 1u)
                        return false; // by the picture's own alpha, which holds something else here
                    set(D3DRS_BLENDFACTOR, D3DCOLOR_ARGB(fix, fix, fix, fix));
                    const DWORD by = c == 2u ? D3DBLEND_BLENDFACTOR : D3DBLEND_SRCALPHA;
                    const DWORD rest = c == 2u ? D3DBLEND_INVBLENDFACTOR : D3DBLEND_INVSRCALPHA;
                    set(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                    if (a == 0u && b == 1u && d == 1u) // over
                    {
                        set(D3DRS_SRCBLEND, by);
                        set(D3DRS_DESTBLEND, rest);
                    }
                    else if (a == 0u && b == 2u && d == 1u) // light
                    {
                        set(D3DRS_SRCBLEND, by);
                        set(D3DRS_DESTBLEND, D3DBLEND_ONE);
                    }
                    else if (a == 2u && b == 0u && d == 1u) // shade: ray tracing has its own in the scene
                    {
                        if (scene)
                            return false;
                        set(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT);
                        set(D3DRS_SRCBLEND, by);
                        set(D3DRS_DESTBLEND, D3DBLEND_ONE);
                    }
                    else if (a == 1u && b == 2u && d == 2u) // dim what is there
                    {
                        set(D3DRS_SRCBLEND, D3DBLEND_ZERO);
                        set(D3DRS_DESTBLEND, by);
                    }
                    else if ((a == b && d == 0u) || (a == 0u && b == 2u && d == 2u))
                    {
                        set(D3DRS_SRCBLEND, a == b ? D3DBLEND_ONE : by);
                        set(D3DRS_DESTBLEND, D3DBLEND_ZERO);
                    }
                    else
                        return false;
                }

                IDirect3DTexture9 *const image = texture(batch.texture);
                m_device->SetTexture(0, image);
                const auto stage = [&](D3DTEXTURESTAGESTATETYPE type, DWORD value) { m_device->SetTextureStageState(0, type, value); };
                stage(D3DTSS_COLORARG1, image ? D3DTA_TEXTURE : D3DTA_DIFFUSE);
                stage(D3DTSS_COLORARG2, D3DTA_DIFFUSE);
                stage(D3DTSS_COLOROP, !image || state.decal ? D3DTOP_SELECTARG1 : scene ? D3DTOP_MODULATE : D3DTOP_MODULATE2X);
                stage(D3DTSS_ALPHAARG1, image && !state.noTextureAlpha ? D3DTA_TEXTURE : D3DTA_DIFFUSE);
                stage(D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
                stage(D3DTSS_ALPHAOP, !image || state.noTextureAlpha || state.decal ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE);
                m_device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
                m_device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
                m_device->SetSamplerState(0, D3DSAMP_ADDRESSU, state.clampU ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
                m_device->SetSamplerState(0, D3DSAMP_ADDRESSV, state.clampV ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP);
                m_device->SetSamplerState(0, D3DSAMP_MINFILTER, state.linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
                m_device->SetSamplerState(0, D3DSAMP_MAGFILTER, state.linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
                return true;
            }

            static void textureAt(const Batch &batch, const Vertex &v, float &u, float &t)
            {
                u = t = 0.0f;
                if (!batch.texture)
                    return;
                if (batch.state.fst)
                {
                    u = v.s / static_cast<float>(batch.texture->width);
                    t = v.t / static_cast<float>(batch.texture->height);
                }
                else if (std::fabs(v.q) > 1.0e-8f)
                {
                    u = v.s / v.q;
                    t = v.t / v.q;
                }
            }

            // The game gives each vertex its fog. Remix wants to know where the
            // fog starts and ends, so that is the line through all of them.
            void measureFog(const Frame &frame)
            {
                double n = 0.0, sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
                for (const Batch &batch : frame.batches)
                {
                    if (!batch.state.fog || !batch.texture || batch.state.fst || !inScene(frame, batch))
                        continue;
                    for (uint32_t i = 0; i < batch.count; ++i)
                    {
                        const Vertex &v = frame.vertices[batch.first + i];
                        if (v.fog == 0u || v.fog >= 254u || v.q < 1.0e-6f)
                            continue;
                        const double x = 1.0 / v.q, y = v.fog / 255.0;
                        n += 1.0;
                        sumX += x;
                        sumY += y;
                        sumXX += x * x;
                        sumXY += x * y;
                    }
                }
                const double spread = n * sumXX - sumX * sumX;
                const double slope = n > 50.0 && spread > 1.0e-3 ? (n * sumXY - sumX * sumY) / spread : 0.0;
                m_fogged = slope < -1.0e-5;
                if (!m_fogged)
                    return;
                const float start = static_cast<float>((1.0 - (sumY - slope * sumX) / n) / slope), end = static_cast<float>(-(sumY - slope * sumX) / n / slope);
                // It is mixed with light, not with the colours of a screen.
                const auto light = [&](int shift) { return static_cast<int>(std::pow(static_cast<float>((frame.fogColour >> shift) & 255u) / 255.0f, 2.2f) * 255.0f + 0.5f); };
                m_device->SetRenderState(D3DRS_FOGCOLOR, D3DCOLOR_XRGB(light(16), light(8), light(0)));
                m_device->SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_LINEAR);
                m_device->SetRenderState(D3DRS_FOGSTART, std::bit_cast<DWORD>(start));
                m_device->SetRenderState(D3DRS_FOGEND, std::bit_cast<DWORD>(end));
                m_fogStart = start;
                m_fogEnd = end;
            }

            void drawScene(const Frame &frame, const Batch &batch, bool sky)
            {
                if (!setState(batch, true, sky))
                    return;
                m_device->SetRenderState(D3DRS_FOGENABLE, m_fogged && !sky);
                m_points.clear();
                m_fading.clear();
                for (uint32_t i = 0; i + 2u < batch.count; i += 3u)
                {
                    SceneVertex out[3];
                    bool good = true;
                    for (uint32_t k = 0; k < 3u && good; ++k)
                    {
                        const Vertex &v = frame.vertices[batch.first + i + k];
                        float world[3] = {};
                        const float distance = batch.texture && !batch.state.fst && v.q > 1.0e-6f ? 1.0f / v.q : distanceOf(frame.camera, v.z);
                        good = distance > 0.0f;
                        unproject(frame.camera, v.x, v.y, distance, world);
                        out[k].x = world[0] * m_mirror;
                        out[k].y = world[1];
                        out[k].z = world[2];
                        // 128 is full brightness on the GS.
                        out[k].colour = colourOf(v.rgba, batch.texture ? 2.0f : 1.0f);
                        textureAt(batch, v, out[k].u, out[k].v);
                    }
                    // Solid ones ignore how far they have faded, except entirely.
                    if (batch.state.blend && batch.state.depthWrite && good && !sky)
                    {
                        uint32_t most = 0, least = 255;
                        for (uint32_t k = 0; k < 3u; ++k)
                        {
                            const uint32_t alpha = frame.vertices[batch.first + i + k].rgba >> 24;
                            most = std::max(most, alpha);
                            least = std::min(least, alpha);
                        }
                        good = most > 2u;
                        if ((batch.state.alpha & 0xFFu) == 0x44u)
                        {
                            // On its way out of view: what is behind shows
                            // through, which is the mist of the forest.
                            if (good && least < 112u)
                            {
                                m_fading.insert(m_fading.end(), out, out + 3);
                                continue;
                            }
                            for (SceneVertex &p : out)
                                p.colour |= 0xFF000000u;
                        }
                    }
                    if (good)
                        m_points.insert(m_points.end(), out, out + 3);
                }
                finishScene(batch, sky);
                if (m_fading.empty())
                    return;
                m_points.swap(m_fading);
                m_device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
                m_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
                m_device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                m_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
                m_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
                m_device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
                finishScene(batch, false);
            }

            void finishScene(const Batch &batch, bool sky)
            {
                if (m_points.empty())
                    return;
                addNormals();
                if (batch.state.depthWrite && batch.texture && !sky)
                    noteLight();
                m_device->SetTransform(D3DTS_VIEW, &m_view);
                m_device->SetTransform(D3DTS_PROJECTION, &m_projection);
                // This depth range is how Remix knows a sky.
                D3DVIEWPORT9 port{0, 0, static_cast<DWORD>(m_width), static_cast<DWORD>(m_height), sky ? 1.0f : 0.0f, 1.0f};
                m_device->SetViewport(&port);
                submit(sky);
                port.MinZ = 0.0f;
                m_device->SetViewport(&port);
            }

            // Smooth across edges the model shares, up to about 60 degrees.
            // Everything on screen faces the camera, so that decides the side.
            void addNormals()
            {
                struct Near
                {
                    size_t operator()(const std::array<int32_t, 3> &p) const
                    {
                        return static_cast<size_t>(p[0]) * 73856093u ^ static_cast<size_t>(p[1]) * 19349663u ^ static_cast<size_t>(p[2]) * 83492791u;
                    }
                };
                static thread_local std::unordered_map<std::array<int32_t, 3>, std::array<float, 3>, Near> sums;
                sums.clear();
                const auto place = [&](const SceneVertex &p)
                {
                    return std::array<int32_t, 3>{static_cast<int32_t>(std::lround(p.x * 64.0f)), static_cast<int32_t>(std::lround(p.y * 64.0f)),
                                                  static_cast<int32_t>(std::lround(p.z * 64.0f))};
                };
                for (size_t i = 0; i < m_points.size(); i += 3)
                {
                    SceneVertex *p = m_points.data() + i;
                    const float a[3] = {p[1].x - p[0].x, p[1].y - p[0].y, p[1].z - p[0].z};
                    const float b[3] = {p[2].x - p[0].x, p[2].y - p[0].y, p[2].z - p[0].z};
                    float n[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                    const float facing = n[0] * (m_eye[0] - p->x) + n[1] * (m_eye[1] - p->y) + n[2] * (m_eye[2] - p->z);
                    if (facing < 0.0f)
                    {
                        for (float &value : n)
                            value = -value;
                    }
                    else
                        std::swap(p[1], p[2]); // clockwise from the camera, as Direct3D has it
                    for (int k = 0; k < 3; ++k)
                    {
                        p[k].nx = n[0];
                        p[k].ny = n[1];
                        p[k].nz = n[2];
                        auto &sum = sums[place(p[k])];
                        for (int c = 0; c < 3; ++c)
                            sum[static_cast<size_t>(c)] += n[c]; // larger faces count for more
                    }
                }
                for (SceneVertex &p : m_points)
                {
                    const auto unit = [](float *n)
                    {
                        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                        for (int c = 0; c < 3; ++c)
                            n[c] = length > 1.0e-12f ? n[c] / length : (c == 1 ? 1.0f : 0.0f);
                    };
                    std::array<float, 3> smooth = sums[place(p)];
                    float flat[3] = {p.nx, p.ny, p.nz};
                    unit(smooth.data());
                    unit(flat);
                    const bool same = smooth[0] * flat[0] + smooth[1] * flat[1] + smooth[2] * flat[2] > 0.5f;
                    p.nx = same ? smooth[0] : flat[0];
                    p.ny = same ? smooth[1] : flat[1];
                    p.nz = same ? smooth[2] : flat[2];
                }
            }

            // Flat pictures with a place in the level (the marks over people
            // and things) are drawn over it, so whether something is in front
            // of them is found out here, by their middle.
            static bool hidden(const Frame &frame, const Batch &batch, uint32_t sprite)
            {
                if (batch.state.depthTest < 2u || !batch.state.sprite)
                    return false;
                const Vertex *v = frame.vertices.data() + batch.first + sprite;
                const float x = (v[0].x + v[5].x) * 0.5f, y = (v[0].y + v[5].y) * 0.5f, z = v[0].z;
                for (const Batch &other : frame.batches)
                {
                    if (!other.state.depthWrite || !other.texture || (other.state.blend && (other.state.alpha & 0xFFu) != 0x44u) || !inScene(frame, other))
                        continue;
                    for (uint32_t i = 0; i + 2u < other.count; i += 3u)
                    {
                        const Vertex *t = frame.vertices.data() + other.first + i;
                        const float area = (t[1].x - t[0].x) * (t[2].y - t[0].y) - (t[2].x - t[0].x) * (t[1].y - t[0].y);
                        if (std::fabs(area) < 0.001f)
                            continue;
                        const float b = ((x - t[0].x) * (t[2].y - t[0].y) - (t[2].x - t[0].x) * (y - t[0].y)) / area;
                        const float c = ((t[1].x - t[0].x) * (y - t[0].y) - (x - t[0].x) * (t[1].y - t[0].y)) / area;
                        if (b >= 0.0f && c >= 0.0f && b + c <= 1.0f && t[0].z + b * (t[1].z - t[0].z) + c * (t[2].z - t[0].z) > z + 1.0f)
                            return true;
                    }
                }
                return false;
            }

            void drawFlat(const Frame &frame, const Batch &batch)
            {
                if (!setState(batch, false))
                    return;
                m_device->SetRenderState(D3DRS_FOGENABLE, FALSE);
                m_points.clear();
                const float width = static_cast<float>(batch.state.width), height = static_cast<float>(batch.state.height);
                bool skip = false;
                for (uint32_t i = 0; i < batch.count; ++i)
                {
                    if (i % 6u == 0u)
                        skip = hidden(frame, batch, i);
                    if (skip)
                        continue;
                    const Vertex &v = frame.vertices[batch.first + i];
                    SceneVertex p{};
                    p.x = (v.x - batch.state.offset[0]) / width * 2.0f - 1.0f;
                    p.y = 1.0f - (v.y - batch.state.offset[1]) / height * 2.0f;
                    p.z = 0.5f;
                    p.nz = -1.0f;
                    p.colour = colourOf(v.rgba, 1.0f);
                    textureAt(batch, v, p.u, p.v);
                    m_points.push_back(p);
                }
                if (m_points.empty())
                    return;
                D3DMATRIX identity{};
                for (int i = 0; i < 4; ++i)
                    identity.m[i][i] = 1.0f;
                m_device->SetTransform(D3DTS_VIEW, &identity);
                m_device->SetTransform(D3DTS_PROJECTION, &identity);
                submit();
            }

            // The game has no lights to pass on: its levels have light and
            // shade painted into their colours. So where a surface is painted
            // bright, a light was near, and gets put back there in that colour:
            // some everywhere, more where it is brighter than all around it.
            // Remix takes the paint out of the surfaces itself. The level is kept as cells of a grid, seen
            // or not, since a light behind the camera shines all the same.
            static constexpr float kCell = 5.0f;
            static constexpr float kKeep = 90.0f; // from the camera
            static constexpr size_t kLights = 250;
            static constexpr float kReach = 70.0f;
            static constexpr float kNear = 25.0f;
            static constexpr float kSkylight = 0.25f; // reaches every place, painted dark or not

            struct Cell
            {
                float weight = 0.0f, area = 0.0f, sum[9] = {}; // of this frame: colour, place, normal
                float colour[3] = {}, place[3] = {};           // over time
                float level = -1.0f;                           // brightness; below 0 before it was seen
                float shining = 0.0f;                          // what its light is at now
            };
            using CellKey = std::array<int32_t, 3>;

            void noteLight()
            {
                for (size_t i = 0; i < m_points.size(); i += 3)
                {
                    const SceneVertex *p = m_points.data() + i;
                    const float a[3] = {p[1].x - p[0].x, p[1].y - p[0].y, p[1].z - p[0].z};
                    const float b[3] = {p[2].x - p[0].x, p[2].y - p[0].y, p[2].z - p[0].z};
                    const float n[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                    const float area = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]) * 0.5f;
                    float place[3], normal[3], colour[3];
                    for (int c = 0; c < 3; ++c)
                    {
                        place[c] = ((&p[0].x)[c] + (&p[1].x)[c] + (&p[2].x)[c]) / 3.0f;
                        normal[c] = ((&p[0].nx)[c] + (&p[1].nx)[c] + (&p[2].nx)[c]) / 3.0f;
                        const int shift = 16 - c * 8;
                        colour[c] = static_cast<float>(((p[0].colour >> shift) & 255u) + ((p[1].colour >> shift) & 255u) + ((p[2].colour >> shift) & 255u)) / 765.0f;
                    }
                    const float bright = std::max(colour[0], std::max(colour[1], colour[2]));
                    const CellKey key{static_cast<int32_t>(std::floor(place[0] / kCell)), static_cast<int32_t>(std::floor(place[1] / kCell)),
                                      static_cast<int32_t>(std::floor(place[2] / kCell))};
                    Cell &cell = m_cells[key];
                    // The brightest part says where in the cell.
                    const float weight = area * bright * bright;
                    cell.area += area;
                    cell.weight += weight;
                    for (int c = 0; c < 3; ++c)
                    {
                        cell.sum[c] += colour[c] * weight;
                        cell.sum[3 + c] += place[c] * weight;
                        cell.sum[6 + c] += normal[c] * weight;
                    }
                }
            }

            // The surfaces have the painted colour too, so the light has less of it.
            static float tint(float colour) { return 0.65f + 0.35f * colour; }

            void addLights()
            {
                for (auto it = m_cells.begin(); it != m_cells.end();)
                {
                    Cell &cell = it->second;
                    float away = 0.0f;
                    for (size_t c = 0; c < 3; ++c)
                        away = std::max(away, std::fabs((static_cast<float>(it->first[c]) + 0.5f) * kCell - m_eye[c]));
                    if (away > kKeep)
                    {
                        it = m_cells.erase(it);
                        continue;
                    }
                    if (cell.area > 0.5f && cell.weight > 1.0e-6f)
                    {
                        const float now = cell.level < 0.0f ? 1.0f : 0.05f; // people pass by, the level stays
                        float length = 0.0f;
                        for (int c = 0; c < 3; ++c)
                            length += cell.sum[6 + c] * cell.sum[6 + c];
                        length = std::max(std::sqrt(length), 1.0e-6f);
                        for (int c = 0; c < 3; ++c)
                        {
                            cell.colour[c] += (cell.sum[c] / cell.weight - cell.colour[c]) * now;
                            cell.place[c] += (cell.sum[3 + c] / cell.weight + cell.sum[6 + c] / length * 2.2f - cell.place[c]) * now;
                        }
                        cell.level = std::max(cell.colour[0], std::max(cell.colour[1], cell.colour[2]));
                    }
                    cell.weight = cell.area = 0.0f;
                    std::fill(std::begin(cell.sum), std::end(cell.sum), 0.0f);
                    ++it;
                }
                // Under the sky there is a sun, and what shines besides stands out.
                m_outside += ((m_sky > 60u ? 1.0f : 0.0f) - m_outside) * 0.05f;
                const bool outside = m_outside > 0.5f;
                float sum[3] = {}, count = 0.0f;
                for (const auto &[key, cell] : m_cells)
                {
                    if (cell.level <= 0.0f)
                        continue;
                    count += 1.0f;
                    for (int c = 0; c < 3; ++c)
                        sum[c] += cell.colour[c];
                }
                const float average = std::max(sum[0], std::max(sum[1], sum[2])) / std::max(count, 1.0f);
                const float least = outside ? std::max(0.35f, average * 1.8f) : 0.08f;
                struct Found
                {
                    Cell *cell;
                    float worth, power; // squared
                };
                std::vector<Found> found;
                std::map<CellKey, size_t> groups;
                for (auto &[key, cell] : m_cells)
                {
                    bool peak = cell.level > least;
                    for (int32_t n = 0; n < 27 && peak; ++n)
                    {
                        const CellKey by{key[0] + n % 3 - 1, key[1] + n / 3 % 3 - 1, key[2] + n / 9 - 1};
                        const auto other = n == 13 ? m_cells.end() : m_cells.find(by);
                        peak = other == m_cells.end() || other->second.level < cell.level || (other->second.level == cell.level && by < key);
                    }
                    const float wanted = cell.level > 0.0f ? kSkylight + (peak ? 0.6f : 0.4f) * cell.level : 0.0f;
                    cell.shining += (wanted - cell.shining) * 0.08f;
                    if (cell.shining < 0.01f)
                        continue;
                    float away = 1.0f;
                    for (int c = 0; c < 3; ++c)
                        away += (cell.place[c] - m_eye[c]) * (cell.place[c] - m_eye[c]);
                    const float power = cell.shining * cell.shining;
                    if (away < kNear * kNear)
                    {
                        found.push_back({&cell, power / away, power});
                        continue;
                    }
                    // Far away, one light does for the eight cells of a larger one.
                    const auto [group, first] = groups.try_emplace(CellKey{key[0] >> 1, key[1] >> 1, key[2] >> 1}, found.size());
                    if (first)
                    {
                        found.push_back({&cell, power / away, power});
                        continue;
                    }
                    Found &one = found[group->second];
                    if (cell.shining > one.cell->shining)
                        one.cell = &cell;
                    one.power += power;
                    one.worth += power / away;
                }
                std::sort(found.begin(), found.end(), [](const Found &a, const Found &b) { return a.worth > b.worth; });
                found.resize(std::min(found.size(), kLights));
                D3DLIGHT9 sun{};
                sun.Type = D3DLIGHT_DIRECTIONAL;
                const float power = 1.0f / std::max(average * count, 1.0e-6f);
                sun.Diffuse = {tint(sum[0] * power), tint(sum[1] * power), tint(sum[2] * power), 1.0f};
                sun.Direction = {-0.45f, -1.0f, 0.35f};
                m_device->SetLight(kLights, &sun);
                m_device->LightEnable(kLights, outside);
                for (DWORD i = 0; i < std::max<size_t>(found.size(), m_lights); ++i)
                {
                    m_device->LightEnable(i, i < found.size());
                    if (i >= found.size())
                        continue;
                    const Cell &cell = *found[i].cell;
                    D3DLIGHT9 light{};
                    light.Type = D3DLIGHT_POINT;
                    const float top = std::max(cell.level, 0.01f);
                    light.Diffuse = {tint(cell.colour[0] / top), tint(cell.colour[1] / top), tint(cell.colour[2] / top), 1.0f};
                    light.Position = {cell.place[0], cell.place[1], cell.place[2]};
                    // Remix takes a light without falloff to reach its range,
                    // and works out the power that takes.
                    light.Range = kReach * std::sqrt(found[i].power);
                    light.Attenuation0 = 1.0f;
                    m_device->SetLight(i, &light);
                }
                m_lights = found.size();
            }

            // Remix draws a sky itself, which only works from a vertex buffer.
            void submit(bool buffered = false)
            {
                D3DMATRIX identity{};
                for (int i = 0; i < 4; ++i)
                    identity.m[i][i] = 1.0f;
                m_device->SetTransform(D3DTS_WORLD, &identity);
                m_device->SetFVF(kSceneFormat);
                if (buffered)
                {
                    const UINT size = static_cast<UINT>(m_points.size() * sizeof(SceneVertex));
                    if (m_bufferSize < size)
                    {
                        if (m_buffer)
                            m_buffer->Release();
                        m_buffer = nullptr;
                        m_bufferSize = std::max<UINT>(size, 1u << 18);
                        if (FAILED(m_device->CreateVertexBuffer(m_bufferSize, 0, kSceneFormat, D3DPOOL_MANAGED, &m_buffer, nullptr)))
                            m_bufferSize = 0;
                    }
                    void *to = nullptr;
                    if (!m_buffer || FAILED(m_buffer->Lock(0, size, &to, 0)))
                        return;
                    std::memcpy(to, m_points.data(), size);
                    m_buffer->Unlock();
                    m_device->SetStreamSource(0, m_buffer, 0, sizeof(SceneVertex));
                    m_device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, static_cast<UINT>(m_points.size() / 3u));
                    return;
                }
                m_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(m_points.size() / 3u), m_points.data(), sizeof(SceneVertex));
            }

            void log(const Frame &frame)
            {
                static const bool wanted = std::getenv("PS2X_REMIX_LOG") != nullptr;
                const auto now = std::chrono::steady_clock::now();
                ++m_drawn;
                if (!wanted || now - m_logged < std::chrono::seconds(4))
                    return;
                const double seconds = std::chrono::duration<double>(now - m_logged).count();
                const Camera &c = frame.camera;
                std::fprintf(stderr, "[remix] %.1f fps, %zu lights, %d without a camera, %zu batches %zu vertices, camera %d scale %.1f %.1f centre %.1f %.1f depth %.1f %.1f near %.3f far %.1f\n",
                             m_drawn / seconds, m_lights, std::exchange(m_unplaced, 0), frame.batches.size(), frame.vertices.size(), c.valid, c.scale[0], c.scale[1], c.centre[0],
                             c.centre[1], c.depthC, c.depthD, c.nearest, c.farthest);
                std::fprintf(stderr, "[remix]   fog %d %06x from %.1f to %.1f\n", m_fogged, frame.fogColour & 0xFFFFFFu, m_fogStart, m_fogEnd);
                for (const Camera &built : frame.cameras)
                    std::fprintf(stderr, "[remix]   built scale %.1f %.1f depth %.2f %.2f near %.3f far %.1f at %.2f %.2f %.2f\n", built.scale[0], built.scale[1],
                                 built.depthC, built.depthD, built.nearest, built.farthest, built.toWorld[12], built.toWorld[13], built.toWorld[14]);
                std::fprintf(stderr, "[remix]   right %.3f %.3f %.3f down %.3f %.3f %.3f ahead %.3f %.3f %.3f at %.2f %.2f %.2f\n", c.toWorld[0], c.toWorld[1],
                             c.toWorld[2], c.toWorld[4], c.toWorld[5], c.toWorld[6], c.toWorld[8], c.toWorld[9], c.toWorld[10], c.toWorld[12],
                             c.toWorld[13], c.toWorld[14]);
                std::unordered_set<uint64_t> seen;
                for (const Batch &b : frame.batches)
                {
                    const Vertex &v = frame.vertices[b.first];
                    const float distance = distanceOf(c, v.z);
                    uint32_t again = 0; // triangles drawn over the same place before
                    for (uint32_t i = 0; i + 2u < b.count; i += 3u)
                    {
                        const Vertex *t = &frame.vertices[b.first + i];
                        uint64_t place = 0;
                        for (int k = 0; k < 3; ++k)
                            place = (place ^ (static_cast<uint64_t>(t[k].x * 16.0f) << 32 | static_cast<uint64_t>(t[k].y * 16.0f) << 16 | static_cast<uint64_t>(t[k].z))) * 0x9E3779B97F4A7C15ull;
                        again += !seen.insert(place).second;
                    }
                    std::fprintf(stderr, "[remix]   %s %4u tex %4ux%-4u blend %d %02x fix %u zt %u zw %u at %u/%u fst %u spr %u again %u fge %d size %.0f %.0f q*w %.4f w %.2f z %.0f xy %.0f %.0f rgba %08x\n",
                                 inSky(frame, b) ? "sky" : inScene(frame, b) ? "3d" : "2d", b.count / 3u, b.texture ? b.texture->width : 0u, b.texture ? b.texture->height : 0u,
                                 b.state.blend, b.state.alpha & 255u, b.state.alpha >> 8, b.state.depthTest, b.state.depthWrite, b.state.alphaTest,
                                 b.state.alphaRef, b.state.fst, b.state.sprite, again, b.state.fog, frame.vertices[b.first + std::min(5u, b.count - 1u)].x - v.x, frame.vertices[b.first + std::min(5u, b.count - 1u)].y - v.y, v.q * distance, distance, v.z, v.x - b.state.offset[0],
                                 v.y - b.state.offset[1], v.rgba);
                }
                m_logged = now;
                m_drawn = 0;
            }

            HWND m_parent = nullptr, m_window = nullptr;
            IDirect3D9 *m_d3d = nullptr;
            IDirect3DDevice9 *m_device = nullptr;
            IDirect3DVertexBuffer9 *m_buffer = nullptr;
            UINT m_bufferSize = 0;
            int m_x = 0, m_y = 0, m_width = 0, m_height = 0;
            bool m_visible = false, m_lost = false, m_started = false, m_fogged = false;
            float m_fogStart = 0.0f, m_fogEnd = 0.0f;
            int m_flat = 0, m_drawn = 0, m_shots = 0, m_unplaced = 0;
            Camera m_camera; // the last that fitted
            uint32_t m_frames = 0;
            float m_mirror = 1.0f, m_eye[3] = {};
            D3DMATRIX m_view{}, m_projection{};
            std::unordered_map<const Pixels *, Entry> m_textures;
            std::vector<SceneVertex> m_points, m_fading;
            std::vector<const Batch *> m_flats;
            std::map<CellKey, Cell> m_cells;
            size_t m_lights = 0;
            uint32_t m_sky = 0;
            float m_outside = 0.0f;
            std::chrono::steady_clock::time_point m_shot = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point m_logged = std::chrono::steady_clock::now();
        };

        void run()
        {
            Renderer renderer;
            if (!renderer.start())
                return;
            while (!g_quit)
            {
                MsgWaitForMultipleObjects(1, &g_wake, FALSE, 100, QS_ALLINPUT);
                MSG message;
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                    DispatchMessageW(&message);
                if (g_hidden)
                    renderer.show(false);
                std::unique_ptr<Frame> frame;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    frame = std::move(g_waiting);
                }
                if (!frame)
                    continue;
                if (!g_hidden && !renderer.draw(*frame))
                    return;
                std::lock_guard<std::mutex> lock(g_mutex);
                g_spare = std::move(frame);
            }
        }
    }

    bool installed()
    {
        static std::atomic<bool> found{false};
        if (!found)
        {
            std::error_code ec;
            // The last file the launcher puts there: all of it is in place.
            found = testLibrary() || fs::is_regular_file(runtimeFolder() / "installed.txt", ec);
        }
        return found;
    }

    bool active() { return !g_failed && ps2x::settings::get().rayTracing && installed(); }

    std::string problem()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_problem;
    }

    void setCamera(const Camera &camera)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_cameras.size() < 16u)
            g_cameras.push_back(camera);
    }

    void frameBuilt(uint64_t frame)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_built[frame == UINT64_MAX ? kFrames : frame % kFrames] = std::exchange(g_cameras, {});
    }

    namespace
    {
        std::vector<Camera> g_collectingCameras; // of the frame being drawn
        uint32_t g_buffer = 0;                   // that it is drawn into
        bool g_turned = false;                   // to another one since the last frameDrawn()

        // With g_mutex held.
        void finishFrame()
        {
            if (g_collecting.batches.empty())
                return;
            g_collecting.cameras = g_collectingCameras;
            // A frame that wasn't ray traced in time makes way for this one.
            std::unique_ptr<Frame> next = g_waiting ? std::move(g_waiting) : g_spare ? std::move(g_spare) : std::make_unique<Frame>();
            next->clear();
            std::swap(*next, g_collecting);
            g_waiting = std::move(next);
            if (g_wake)
                SetEvent(g_wake);
        }
    }

    void draw(const GSDrawState &state, const GSVertex *vertices, uint32_t count, const std::shared_ptr<const Pixels> &texture, bool fromTarget)
    {
        const GSContext &ctx = state.context;
        // Only the picture itself, and nothing made of an earlier picture.
        if (fromTarget || (state.prim.tme && !texture) || ctx.frame.fbw != 8u || ctx.scissor.x1 < 400u || ctx.scissor.y1 < 400u ||
            (ctx.frame.fbmsk & 0xFFFFFFu) == 0xFFFFFFu)
            return;
        const uint32_t test = static_cast<uint32_t>(ctx.test);
        State s{};
        s.offset[0] = static_cast<float>(ctx.xyoffset.ofx >> 4);
        s.offset[1] = static_cast<float>(ctx.xyoffset.ofy >> 4);
        s.width = ctx.scissor.x1 + 1u;
        s.height = ctx.scissor.y1 + 1u;
        s.blend = state.prim.abe;
        s.alpha = state.prim.abe ? static_cast<uint32_t>(ctx.alpha & 255u) | static_cast<uint32_t>((ctx.alpha >> 32) & 255u) << 8 : 0u;
        s.depthTest = static_cast<uint8_t>((test >> 17) & 3u);
        s.depthWrite = !ctx.zbuf.zmask;
        // A failed test that still writes colour isn't a hole.
        const uint32_t function = (test >> 1) & 7u, onFail = (test >> 12) & 3u;
        s.alphaTest = (test & 1u) && (function == 5u || function == 6u) && (onFail & 1u) == 0u ? static_cast<uint8_t>(function + 1u) : 0u;
        s.alphaRef = s.alphaTest ? static_cast<uint8_t>((test >> 4) & 255u) : 0u;
        s.sprite = state.prim.type == GS_PRIM_SPRITE;
        s.fst = state.prim.fst;
        s.clampU = (ctx.clamp & 3u) != 0u;
        s.clampV = ((ctx.clamp >> 2) & 3u) != 0u;
        s.noTextureAlpha = ctx.tex0.tcc == 0u;
        s.decal = ctx.tex0.tfx == 1u;
        s.linear = state.linearFilter;
        s.fog = state.prim.fge;

        std::lock_guard<std::mutex> lock(g_mutex);
        if (const uint32_t buffer = static_cast<uint32_t>(ctx.frame.fbp); buffer != g_buffer)
        {
            g_buffer = buffer;
            g_turned = true;
            finishFrame();
        }
        Frame &frame = g_collecting;
        if (frame.vertices.size() > 600000u)
            frame.clear(); // no frame ends: loading, or a movie
        if (frame.batches.empty() || frame.batches.back().texture != texture || std::memcmp(&frame.batches.back().state, &s, sizeof(s)) != 0)
        {
            frame.batches.push_back({s, texture, static_cast<uint32_t>(frame.vertices.size()), 0u});
        }
        const auto add = [&](float x, float y, float z, float s1, float t1, float q, const GSVertex &colour, const GSVertex &v)
        {
            frame.vertices.push_back({x, y, z, s1, t1, q,
                                      static_cast<uint32_t>(colour.r) | static_cast<uint32_t>(colour.g) << 8 |
                                          static_cast<uint32_t>(colour.b) << 16 | static_cast<uint32_t>(colour.a) << 24,
                                      s.fog ? static_cast<uint32_t>(v.fog) : 255u});
        };
        if (s.fog && !s.sprite)
            frame.fogColour = D3DCOLOR_XRGB(state.fogR, state.fogG, state.fogB);
        const size_t before = frame.vertices.size();
        if (s.sprite)
        {
            for (uint32_t i = 0; i + 1u < count; i += 2u)
            {
                const GSVertex &a = vertices[i], &b = vertices[i + 1u];
                const auto corner = [&](bool right, bool low)
                {
                    const GSVertex &h = right ? b : a, &v = low ? b : a;
                    if (s.fst)
                        add(h.x, v.y, static_cast<float>(b.z), static_cast<float>(h.u) / 16.0f, static_cast<float>(v.v) / 16.0f, 1.0f, b, b);
                    else
                        add(h.x, v.y, static_cast<float>(b.z), h.s / (h.q != 0.0f ? h.q : 1.0f), v.t / (v.q != 0.0f ? v.q : 1.0f), 1.0f, b, b);
                };
                corner(false, false);
                corner(true, false);
                corner(false, true);
                corner(false, true);
                corner(true, false);
                corner(true, true);
            }
        }
        else
        {
            for (uint32_t i = 0; i < count - count % 3u; ++i)
            {
                const GSVertex &v = vertices[i];
                const GSVertex &colour = state.prim.iip ? v : vertices[i - i % 3u + 2u];
                add(v.x, v.y, static_cast<float>(v.z), s.fst ? static_cast<float>(v.u) / 16.0f : v.s,
                    s.fst ? static_cast<float>(v.v) / 16.0f : v.t, v.q, colour, v);
            }
        }
        frame.batches.back().count += static_cast<uint32_t>(frame.vertices.size() - before);
    }

    void frameDrawn(uint64_t number)
    {
        if (!active())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_collecting.batches.empty())
            return;
        g_collectingCameras = g_built[number == UINT64_MAX ? kFrames : number % kFrames];
        // The last of the frame's drawing can still follow, so it ends when the
        // game turns to its other buffer; here only if it has just the one.
        if (!std::exchange(g_turned, false))
            finishFrame();
    }

    bool present(void *parentWindow, bool hidden)
    {
        const bool wanted = active() && parentWindow;
        g_hidden = hidden || !wanted;
        if (!wanted)
        {
            if (g_wake)
                SetEvent(g_wake);
            return false;
        }
        if (!g_thread.joinable())
        {
            g_parent = static_cast<HWND>(parentWindow);
            g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            g_thread = std::thread(run);
        }
        return !hidden && g_showing;
    }

    void closing()
    {
        if (std::error_code ec; g_thread.joinable() && !testLibrary())
            fs::remove(startingFile(), ec);
    }

    void stop()
    {
        if (!g_thread.joinable())
            return;
        g_quit = true;
        SetEvent(g_wake);
        // Its window belongs to a window of this thread, which has to answer
        // while that one closes.
        const HANDLE handle = g_thread.native_handle();
        while (MsgWaitForMultipleObjects(1, &handle, FALSE, 2000, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1)
        {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        }
        if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0)
            g_thread.join();
        else
            g_thread.detach(); // Remix hangs; the program is ending anyway
    }
}

#else

namespace ps2x::remix
{
    bool installed() { return false; }
    bool active() { return false; }
    std::string problem() { return {}; }
    void setCamera(const Camera &) {}
    void frameBuilt(uint64_t) {}
    void draw(const GSDrawState &, const GSVertex *, uint32_t, const std::shared_ptr<const Pixels> &, bool) {}
    void frameDrawn(uint64_t) {}
    bool present(void *, bool) { return false; }
    void closing() {}
    void stop() {}
}

#endif

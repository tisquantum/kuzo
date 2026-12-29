#include "runtime/ps2_dualsense.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ps2x::dualsense
{
    namespace
    {
        uint32_t crc32(uint8_t seed, const uint8_t *data, size_t size)
        {
            uint32_t crc = 0xFFFFFFFFu;
            auto add = [&crc](uint8_t byte)
            {
                crc ^= byte;
                for (int bit = 0; bit < 8; ++bit)
                    crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
            };
            add(seed);
            for (size_t i = 0; i < size; ++i)
                add(data[i]);
            return ~crc;
        }

        // 11 bytes: mode, then its parameters. Zones 0..9 span the travel.
        void triggerEffect(Trigger trigger, uint8_t *out)
        {
            std::memset(out, 0, 11);
            if (trigger == Trigger::Off)
            {
                out[0] = 0x05;
                return;
            }
            if (trigger == Trigger::Click)
            {
                constexpr uint16_t zones = (1u << 3) | (1u << 6); // starts, gives way
                out[0] = 0x25;
                out[1] = static_cast<uint8_t>(zones & 0xFFu);
                out[2] = static_cast<uint8_t>(zones >> 8);
                out[3] = 5; // strength 6 of 8
                return;
            }
            const uint32_t strength = trigger == Trigger::Firm ? 5u : 1u; // 0..7
            uint16_t zones = 0;
            uint32_t forces = 0;
            for (uint32_t zone = 2; zone < 10u; ++zone)
            {
                zones = static_cast<uint16_t>(zones | (1u << zone));
                forces |= strength << (3u * zone);
            }
            out[0] = 0x21;
            out[1] = static_cast<uint8_t>(zones & 0xFFu);
            out[2] = static_cast<uint8_t>(zones >> 8);
            for (int i = 0; i < 4; ++i)
                out[3 + i] = static_cast<uint8_t>(forces >> (8 * i));
        }
    }

    size_t buildReport(const Output &output, bool bluetooth, uint8_t sequence, uint8_t *report, size_t size)
    {
        const size_t length = bluetooth ? 78u : 48u;
        if (size < length)
            return 0;
        std::memset(report, 0, size);
        uint8_t *common = report + 1;
        if (bluetooth)
        {
            report[0] = 0x31;
            report[1] = static_cast<uint8_t>((sequence & 0x0Fu) << 4);
            report[2] = 0x10;
            common = report + 3;
        }
        else
            report[0] = 0x02;
        // Bits 0 and 1 make the actuators imitate motors (and mute the audio
        // haptics); 2 and 3 say the trigger effects below are to be used.
        common[0] = static_cast<uint8_t>(0x0Cu | (output.motors ? 0x03u : 0x00u));
        common[2] = static_cast<uint8_t>(std::clamp(output.light, 0.0f, 1.0f) * 255.0f);
        common[3] = static_cast<uint8_t>(std::clamp(output.heavy, 0.0f, 1.0f) * 255.0f);
        triggerEffect(output.right, common + 10);
        triggerEffect(output.left, common + 21);
        if (bluetooth)
        {
            const uint32_t crc = crc32(0xA2u, report, 74u);
            for (int i = 0; i < 4; ++i)
                report[74 + i] = static_cast<uint8_t>(crc >> (8 * i));
        }
        return length;
    }

    bool parseTouch(const uint8_t *report, size_t size, Touch &touch)
    {
        // USB sends report 0x01 with 64 bytes; Bluetooth 0x31, one byte later.
        // (Bluetooth's short 0x01 report has no touch data.)
        size_t at = 0;
        if (size >= 64u && report[0] == 0x01u)
            at = 33u;
        else if (size >= 78u && report[0] == 0x31u)
            at = 34u;
        else
            return false;
        const uint8_t *point = report + at;
        touch.down = (point[0] & 0x80u) == 0u;
        touch.id = static_cast<uint8_t>(point[0] & 0x7Fu);
        const uint32_t x = point[1] | ((point[2] & 0x0Fu) << 8);
        const uint32_t y = (point[2] >> 4) | (static_cast<uint32_t>(point[3]) << 4);
        touch.x = std::min(static_cast<float>(x) / 1919.0f, 1.0f);
        touch.y = std::min(static_cast<float>(y) / 1079.0f, 1.0f);
        return true;
    }
}

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <initguid.h>
#include <propkeydef.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <hidsdi.h>
#include <mmdeviceapi.h>
#include <setupapi.h>

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ole32.lib")

namespace ps2x::dualsense
{
    namespace
    {
        std::mutex g_mutex;
        Output g_output;
        bool g_haptics = false;
        uint32_t g_outputSerial = 1;
        Touch g_touch;
        std::atomic<bool> g_connected{false};
        std::atomic<bool> g_audioOpen{false}; // the actuators are driven by the audio thread

        struct Device
        {
            HANDLE handle = INVALID_HANDLE_VALUE;
            bool bluetooth = false;
            DWORD inputLength = 0;
            DWORD outputLength = 0;
        };

        bool openDevice(Device &device)
        {
            GUID hidGuid{};
            HidD_GetHidGuid(&hidGuid);
            HDEVINFO list = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
            if (list == INVALID_HANDLE_VALUE)
                return false;
            bool found = false;
            SP_DEVICE_INTERFACE_DATA info{};
            info.cbSize = sizeof(info);
            for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(list, nullptr, &hidGuid, i, &info); ++i)
            {
                DWORD bytes = 0;
                SetupDiGetDeviceInterfaceDetailW(list, &info, nullptr, 0, &bytes, nullptr);
                if (bytes == 0)
                    continue;
                std::vector<uint8_t> buffer(bytes);
                auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buffer.data());
                detail->cbSize = sizeof(*detail);
                if (!SetupDiGetDeviceInterfaceDetailW(list, &info, detail, bytes, nullptr, nullptr))
                    continue;
                // Ask for the identity without access rights first: other
                // devices must not be opened for writing.
                HANDLE probe = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (probe == INVALID_HANDLE_VALUE)
                    continue;
                HIDD_ATTRIBUTES id{};
                id.Size = sizeof(id);
                const bool ours = HidD_GetAttributes(probe, &id) && id.VendorID == 0x054C &&
                                  (id.ProductID == 0x0CE6 || id.ProductID == 0x0DF2); // DualSense, Edge
                CloseHandle(probe);
                if (!ours)
                    continue;
                HANDLE handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                if (handle == INVALID_HANDLE_VALUE)
                    continue;
                PHIDP_PREPARSED_DATA parsed = nullptr;
                HIDP_CAPS caps{};
                if (HidD_GetPreparsedData(handle, &parsed))
                {
                    HidP_GetCaps(parsed, &caps);
                    HidD_FreePreparsedData(parsed);
                }
                if (caps.InputReportByteLength < 64 || caps.OutputReportByteLength < 48)
                {
                    CloseHandle(handle);
                    continue;
                }
                device = {handle, caps.OutputReportByteLength > 64, caps.InputReportByteLength, caps.OutputReportByteLength};
                // Reading a feature report switches Bluetooth to full reports.
                uint8_t feature[41] = {0x05};
                HidD_GetFeature(handle, feature, sizeof(feature));
                found = true;
            }
            SetupDiDestroyDeviceInfoList(list);
            return found;
        }

        void talk(Device &device)
        {
            std::vector<uint8_t> input(device.inputLength);
            std::vector<uint8_t> output(std::max<DWORD>(device.outputLength, 78));
            OVERLAPPED read{};
            OVERLAPPED write{};
            read.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            write.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            uint32_t sent = 0;
            bool sentMotors = true;
            uint8_t sequence = 0;
            bool reading = false;
            bool alive = true;
            while (alive)
            {
                if (!reading)
                {
                    ResetEvent(read.hEvent);
                    if (!ReadFile(device.handle, input.data(), device.inputLength, nullptr, &read) && GetLastError() != ERROR_IO_PENDING)
                        break;
                    reading = true;
                }
                if (WaitForSingleObject(read.hEvent, 8) == WAIT_OBJECT_0)
                {
                    DWORD bytes = 0;
                    reading = false;
                    if (!GetOverlappedResult(device.handle, &read, &bytes, FALSE))
                        break;
                    Touch touch;
                    if (parseTouch(input.data(), bytes, touch))
                    {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        g_touch = touch;
                    }
                }
                Output wanted;
                uint32_t serial = 0;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    wanted = g_output;
                    serial = g_outputSerial;
                    wanted.motors = !(g_haptics && g_audioOpen.load(std::memory_order_acquire));
                }
                if (!wanted.motors)
                    wanted.heavy = wanted.light = 0.0f;
                if (serial == sent && wanted.motors == sentMotors)
                    continue;
                sent = serial;
                sentMotors = wanted.motors;
                buildReport(wanted, device.bluetooth, sequence++, output.data(), output.size());
                ResetEvent(write.hEvent);
                DWORD bytes = 0;
                if (!WriteFile(device.handle, output.data(), device.outputLength, nullptr, &write) && GetLastError() != ERROR_IO_PENDING)
                    alive = false;
                else if (WaitForSingleObject(write.hEvent, 200) != WAIT_OBJECT_0)
                {
                    CancelIoEx(device.handle, &write);
                    GetOverlappedResult(device.handle, &write, &bytes, TRUE);
                    alive = false;
                }
                else
                    alive = GetOverlappedResult(device.handle, &write, &bytes, FALSE) != FALSE;
            }
            if (reading)
            {
                DWORD bytes = 0;
                CancelIoEx(device.handle, &read);
                GetOverlappedResult(device.handle, &read, &bytes, TRUE);
            }
            CloseHandle(read.hEvent);
            CloseHandle(write.hEvent);
        }

        void deviceThread()
        {
            for (;;)
            {
                Device device;
                if (openDevice(device))
                {
                    std::fprintf(stderr, "dualsense: connected (%s)\n", device.bluetooth ? "Bluetooth" : "USB");
                    {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        ++g_outputSerial;
                    }
                    g_connected.store(true, std::memory_order_release);
                    talk(device);
                    g_connected.store(false, std::memory_order_release);
                    CloseHandle(device.handle);
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_touch = {};
                    std::fprintf(stderr, "dualsense: disconnected\n");
                }
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        }

        template <class T>
        struct Com
        {
            T *p = nullptr;
            ~Com()
            {
                if (p)
                    p->Release();
            }
            T *operator->() const { return p; }
            T **out() { return &p; }
        };

        // Over USB the pad is also a four-channel sound card: 1 and 2 are its
        // speaker and headphones, 3 and 4 the left and right actuator.
        bool playHaptics()
        {
            Com<IMMDeviceEnumerator> devices;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                        reinterpret_cast<void **>(devices.out()))))
                return false;
            Com<IMMDeviceCollection> list;
            UINT count = 0;
            if (FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, list.out())) || FAILED(list->GetCount(&count)))
                return false;
            for (UINT i = 0; i < count; ++i)
            {
                Com<IMMDevice> device;
                Com<IPropertyStore> store;
                if (FAILED(list->Item(i, device.out())) || FAILED(device->OpenPropertyStore(STGM_READ, store.out())))
                    continue;
                PROPVARIANT name;
                PropVariantInit(&name);
                const bool named = SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR &&
                                   (std::wcsstr(name.pwszVal, L"DualSense") || std::wcsstr(name.pwszVal, L"Wireless Controller"));
                PropVariantClear(&name);
                Com<IAudioClient> client;
                WAVEFORMATEX *format = nullptr;
                if (!named || FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(client.out()))) ||
                    FAILED(client->GetMixFormat(&format)) || !format)
                    continue;
                // The shared mix format is 32-bit float.
                const uint32_t channels = format->nChannels;
                const float rate = static_cast<float>(format->nSamplesPerSec);
                const bool usable = channels >= 4u && format->wBitsPerSample == 32u;
                const HRESULT ready = usable ? client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 200000, 0, format, nullptr) : E_FAIL;
                CoTaskMemFree(format);
                Com<IAudioRenderClient> render;
                UINT32 capacity = 0;
                if (FAILED(ready) || FAILED(client->GetBufferSize(&capacity)) ||
                    FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(render.out()))) ||
                    FAILED(client->Start()))
                    continue;
                std::fprintf(stderr, "dualsense: haptics on\n");
                g_audioOpen.store(true, std::memory_order_release);

                // The game only says how strong and how long. A start becomes a
                // thump that settles into a hum: heavy at 55 Hz, light at 170 Hz.
                float phase[2] = {};
                float level[2] = {};  // smoothed request
                float strike[2] = {}; // extra at the start, fades in about 60 ms
                float before[2] = {};
                while (g_connected.load(std::memory_order_acquire))
                {
                    float wanted[2];
                    {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        wanted[0] = g_haptics ? g_output.heavy : 0.0f;
                        wanted[1] = g_haptics ? g_output.light : 0.0f;
                    }
                    for (int m = 0; m < 2; ++m)
                    {
                        if (wanted[m] > before[m] + 0.05f)
                            strike[m] = wanted[m];
                        before[m] = wanted[m];
                    }
                    UINT32 queued = 0;
                    if (FAILED(client->GetCurrentPadding(&queued)))
                        break;
                    const UINT32 frames = capacity - queued;
                    BYTE *data = nullptr;
                    if (frames > 0 && FAILED(render->GetBuffer(frames, &data)))
                        break;
                    if (frames > 0)
                    {
                        auto *samples = reinterpret_cast<float *>(data);
                        std::memset(samples, 0, static_cast<size_t>(frames) * channels * sizeof(float));
                        const float follow = 1.0f - std::exp(-1.0f / (0.004f * rate));
                        const float fade = std::exp(-1.0f / (0.060f * rate));
                        for (UINT32 n = 0; n < frames; ++n)
                        {
                            static constexpr float kHertz[2] = {55.0f, 170.0f};
                            float sum = 0.0f;
                            for (int m = 0; m < 2; ++m)
                            {
                                level[m] += (wanted[m] - level[m]) * follow;
                                strike[m] *= fade;
                                phase[m] = std::fmod(phase[m] + kHertz[m] / rate, 1.0f);
                                sum += std::sin(phase[m] * 6.2831853f) * std::min(1.0f, level[m] * 0.55f + strike[m] * 0.6f);
                            }
                            samples[n * channels + 2u] = samples[n * channels + 3u] = std::clamp(sum, -1.0f, 1.0f);
                        }
                        render->ReleaseBuffer(frames, 0);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                }
                g_audioOpen.store(false, std::memory_order_release);
                client->Stop();
                return true;
            }
            return false;
        }

        void hapticsThread()
        {
            if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
                return;
            for (;;)
            {
                bool wanted = false;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    wanted = g_haptics;
                }
                if (wanted && g_connected.load(std::memory_order_acquire))
                    playHaptics();
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        }
    }

    void start()
    {
        static const bool started = []()
        {
            const char *off = std::getenv("PS2X_DUALSENSE");
            if (off && off[0] == '0')
                return false;
            std::thread(deviceThread).detach();
            std::thread(hapticsThread).detach();
            return true;
        }();
        (void)started;
    }

    bool connected() { return g_connected.load(std::memory_order_acquire); }

    Touch touch()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_touch;
    }

    void setTriggers(Trigger left, Trigger right)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_output.left == left && g_output.right == right)
            return;
        g_output.left = left;
        g_output.right = right;
        ++g_outputSerial;
    }

    void vibrate(float heavy, float light, bool haptics)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_haptics = haptics;
        if (g_output.heavy == heavy && g_output.light == light)
            return;
        g_output.heavy = heavy;
        g_output.light = light;
        ++g_outputSerial;
    }
}
#else
namespace ps2x::dualsense
{
    void start() {}
    bool connected() { return false; }
    Touch touch() { return {}; }
    void setTriggers(Trigger, Trigger) {}
    void vibrate(float, float, bool) {}
}
#endif

#ifndef PS2_OPTIONS_MENU_H
#define PS2_OPTIONS_MENU_H

#include <filesystem>

// The F2 options menu: internal resolution, aspect ratio and frame rate cap
// (ps2x::settings). Drawn by the host loop while the GPU presenter is in
// overlay mode (GsGpuSetOverlay).
class PS2OptionsMenu
{
public:
    bool draw(); // true: the player wants to quit
    // The settings alone, inside a window of the caller (the launcher).
    static void drawTabs(float width = 0.0f, bool display = false); // width of the bindings, 0: as wide as they
                                                                    // need; display: turn to that tab
    // A file dropped on the launcher: true when it is a zip to install (RTX Remix).
    static bool installFile(const std::filesystem::path &file);
    static void cancelCapture();              // stop waiting for a new binding
};

#endif // PS2_OPTIONS_MENU_H

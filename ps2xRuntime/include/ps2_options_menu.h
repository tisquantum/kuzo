#ifndef PS2_OPTIONS_MENU_H
#define PS2_OPTIONS_MENU_H

// The F2 options menu: internal resolution, aspect ratio and frame rate cap
// (ps2x::settings). Drawn by the host loop while the GPU presenter is in
// overlay mode (GsGpuSetOverlay).
class PS2OptionsMenu
{
public:
    bool draw(); // true: the player wants to quit
    // The settings alone, inside a window of the caller (the launcher).
    static void drawTabs(float width = 0.0f); // of the bindings; 0: as wide as they need
    static void cancelCapture();              // stop waiting for a new binding
};

#endif // PS2_OPTIONS_MENU_H

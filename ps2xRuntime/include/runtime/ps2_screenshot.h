#pragma once

#include <cstdint>

// F12: the presenter copies the next frame at the internal resolution and
// saves it at the display aspect as screenshots/kri_<time>.png.
void ps2xRequestScreenshot();
bool ps2xScreenshotWanted();
// From the presenter; returns at once, a worker thread scales and writes.
void ps2xSaveScreenshot(const uint8_t *rgba, uint32_t stride, uint32_t width, uint32_t height, double aspect);

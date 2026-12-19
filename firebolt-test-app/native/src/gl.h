/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * @author Arun Madhavan
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum BackgroundPatternMode {
    PATTERN_NONE,
    PATTERN_GRID,
    PATTERN_DOT
};

enum class ProgressBarPalette : int {
    // Legacy Basic Palette Definitions (0 - 10)
    Default        = 0,  // Solid Cyan (#00B2F2)
    Red            = 1,  // Crimson Red (#F23333)
    Green          = 2,  // Emerald Green (#33D94D)
    Orange         = 3,  // Amber Orange (#FF1A00)
    Purple         = 4,  // Deep Violet Purple (#994DE6)
    Pink           = 5,  // Hot Cyberpunk Pink (#FF3399)
    Yellow         = 6,  // Bright Neon Yellow (#F2F200)
    Blue           = 7,  // Royal Sapphire Blue (#1A66F2)
    Mint           = 8,  // Pastel Mint Green (#66F2B2)
    Gold           = 9,  // Luxury Metallic Gold (#D9A633)
    Monochrome     = 10, // Sleek Matte White (#F2F2F2)

    // Curated Unique Additions (11 - 19)
    VibrantLime    = 11, // Bright Neon Lime (#28ED21)
    ElectricRed    = 12, // Pure Vibrant Red (#F02719)
    IntenseBlue    = 13, // Rich Royal Blue (#263AED)
    BurntOrange    = 14, // High-Contrast Orange (#EC5818)
    WarmYellow     = 15, // Warm Amber Yellow (#F7C41D)
    CyberCyan      = 16, // Ultra Bright Electric Cyan (#0EF6E7)
    ElectricPurple = 17, // Deep Vivid Purple (#8A0EF6)
    HotPink        = 18, // Vibrant Cyberpunk Pink (#F60EDB)
    DarkCharcoal   = 19  // Sleek Dark Charcoal (#1F2430) Monochrome counterpart
};

// Opaque context — fully defined in gl.cpp
struct AppContext;

struct GlKeyEvent {
    uint32_t evdevKeycode = 0;
    uint32_t utf32 = 0;
    bool hasUtf32 = false;
};

class GlApp {
    public:
        GlApp(int width, int height,
              const std::string& fontPath = "/usr/share/fonts/ttf/LiberationSans-Bold.ttf",
              BackgroundPatternMode pattern = PATTERN_DOT);
        ~GlApp();

        GlApp(const GlApp&)            = delete;
        GlApp& operator=(const GlApp&) = delete;
        GlApp(GlApp&&)                 = delete;
        GlApp& operator=(GlApp&&)      = delete;

        // Initialises Wayland, EGL, and GLES pipeline.
        // waylandDisplay defaults to "wayland-0"; pass nullptr to use that default.
        // Registers input/state callbacks and presents a minimal bootstrap frame.
        // Returns false on any fatal initialisation error.
        bool init(const char* waylandDisplay = "wayland-0");

        // Queue the initial frame for the render thread with default '?' keycode.
        void renderInitialFrame();

        // Blocks in the Wayland event loop until close() requests shutdown.
        // Rendering behavior is driven by pause()/resume().
        void run();

        // Switches the event loop into active rendering mode.
        void resume();

        // Keeps the current frame visible while reducing graphics activity.
        void pause();

        // Requests shutdown and lets the run() loop unwind.
        void close();

        // Backward-compatible alias for close().
        void shutdown();

        // Release EGL and Wayland resources after the loop has stopped.
        void deinit();

        // Updates the progress percentage for rendering.
        void updateProgress(float percentage, bool changeColor = false);

        // Updates the rolling test status list shown beside the progress bar.
        void updateStatuses(const std::vector<std::string>& statuses);

        // callback function pointer for get/clear keycode to external app.
        bool registerKeycodeCallback(void (*callback)(const GlKeyEvent& keyEvent));
        bool unregisterKeycodeCallback();

    private:
        AppContext* m_ctx = nullptr;
        void (*m_keycodeCallback)(const GlKeyEvent& keyEvent) = nullptr;
};

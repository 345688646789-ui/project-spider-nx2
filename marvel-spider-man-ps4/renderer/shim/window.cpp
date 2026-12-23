// bbport: SDL3 window for the Vulkan swapchain (the console's default NWindow).
#include "bbport_switch_step.h"
#include <cstdio>
#include <SDL3/SDL.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "bbport_settings.h"

namespace Frontend {

namespace {

// The monitor the window is on, in pixels: the output's aspect ratio "Auto" follows it (bbport 0.6).
void TellMonitor(SDL_Window* window) {
    if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window))) {
        const float density = mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
        BbSettings::SetMonitor(int(mode->w * density + 0.5f), int(mode->h * density + 0.5f));
    }
}

} // namespace

// bbport: startup breadcrumbs, flushed to the SD log before the next step can crash.
#include <unistd.h>
#define BB_SWITCH_STEP(what) do { std::fprintf(stderr, "bbgpu step: %s\n", what); std::fflush(stderr); (void)fsync(2); } while (0)

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // Gamepad events are pumped here with the window's.
    BB_SWITCH_STEP("SDL video + gamepad init");
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    BB_SWITCH_STEP("SDL create window");
    window = SDL_CreateWindowWithProperties(props);
    BB_SWITCH_STEP(window ? "SDL window created" : SDL_GetError());
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());

    const char* driver = SDL_GetCurrentVideoDriver();
    // OunceVK presents through the NWindow owned by libounce. An SDL3 Switch
    // video backend is still required for the window and event path above.
    window_info.type = WindowSystemType::Switch;
    // SDL owns and passes the default NWindow when creating the VI surface.
    BB_SWITCH_STEP("window size");
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    LOG_INFO(Frontend, "Window {}x{} on {}", w, h, driver);
    TellMonitor(window);
}

WindowSDL::~WindowSDL() {
    SDL_DestroyWindow(window);
}

void WindowSDL::PollEvents() {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            // bbport: a library applet (the on-screen keyboard) taking the screen can
            // report a 0x0 window; a swapchain cannot be made at that size, so the last real size
            // stays until the window is back.
            if (w > 0 && h > 0) {
                width = w;
                height = h;
            }
            break;
        }
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            TellMonitor(window);
            break;
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            // bbport: SDL's Switch backend raises these from applet lifecycle messages, not from a
            // user closing a window; HOME/close is the OS's job. Logged (synced to SD) and ignored.
            BB_SWITCH_STEP_FIRST(4, event.type == SDL_EVENT_QUIT ? "window: SDL quit event ignored (Switch)"
                                                                 : "window: SDL close request ignored (Switch)");
            break;
        default:
            break;
        }
    }
}

} // namespace Frontend

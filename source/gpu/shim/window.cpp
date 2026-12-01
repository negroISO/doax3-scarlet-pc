// port: SDL3 window for the Vulkan swapchain (X11 or Wayland).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <SDL3/SDL.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "port_overlay.h"
#include "port_graphics.h"
#include "port_settings.h"
#include "../theordergpu.h"

namespace {
// Mouse input for the pad (theordergpu_mouse_take), gathered while captured. Window thread
// writes, the pad thread takes.
std::mutex mouse_mutex;
TheOrderMouse mouse{};
bool window_focused = true;
} // namespace

extern "C" void theordergpu_mouse_take(TheOrderMouse* out) {
    std::scoped_lock lock{mouse_mutex};
    *out = mouse;
    out->sensitivity = PortSettings::Get().mouse_sensitivity / 100.0f;
    mouse.dx = mouse.dy = 0.0f; // buttons stay down until released
}

namespace Frontend {

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // port: THEORDER_HEADLESS=1 runs on a display-less machine (CI, remote GPU box). SDL's dummy video
    // driver keeps the event, keyboard and gamepad APIs valid without a display server; no window or
    // surface is created and the presenter renders to offscreen images (vk_swapchain.cpp). Input
    // arrives through THEORDER_PAD_FILE.
    const char* headless_value = std::getenv("THEORDER_HEADLESS");
    const bool headless = headless_value && std::atoi(headless_value) != 0;
    if (headless) {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    }
    // Gamepads are sampled by runtime_pad.c; their events are pumped here with the window's.
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    if (headless) {
        base_title = title;
        window = nullptr;
        std::printf("Window: headless (THEORDER_HEADLESS=1), %dx%d offscreen\n", width.load(),
                    height.load());
        return;
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    base_title = title;
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());
    // port: the game's own icon (run.py converts sce_sys/icon0.png to BMP, SDL's built-in format).
    if (const char* icon_path = std::getenv("THEORDER_WINDOW_ICON")) {
        if (SDL_Surface* icon = SDL_LoadBMP(icon_path)) {
            SDL_SetWindowIcon(window, icon);
            SDL_DestroySurface(icon);
        }
    }

    const char* driver = SDL_GetCurrentVideoDriver();
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
#ifdef _WIN32
    if (driver && !std::strcmp(driver, "windows")) {
        window_info.type = WindowSystemType::Windows;
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
        // port: vkCreateWin32SurfaceKHR requires the instance handle
        // (VUID-VkWin32SurfaceCreateInfoKHR-hinstance-01307).
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
        const auto hwnd = static_cast<HWND>(window_info.render_surface);
        if (!window_info.display_connection && hwnd && IsWindow(hwnd)) {
            window_info.display_connection = reinterpret_cast<void*>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
        }
        ASSERT_MSG(window_info.display_connection, "Failed to obtain HINSTANCE for SDL Win32 window");
        // Use the executable's Scarlet icon for the title bar and taskbar too.
        if (const auto icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1))) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        }
    } else
#endif
    if (driver && !std::strcmp(driver, "x11")) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        window_info.render_surface = reinterpret_cast<void*>(SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    } else if (driver && !std::strcmp(driver, "wayland")) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else {
        UNREACHABLE_MSG("Unsupported SDL video driver {}", driver ? driver : "(none)");
    }
    // port: THEORDER_FULLSCREEN=1 (older launchers) still asks for fullscreen.
    if (const char* fullscreen = std::getenv("THEORDER_FULLSCREEN"); fullscreen && fullscreen[0] == '1' &&
        PortSettings::Get().display_mode == PortGraphics::Windowed) {
        PortSettings::Get().display_mode = PortGraphics::Borderless;
    }
    ApplyDisplayMode(PortSettings::Get().display_mode);
    // port: the game has no mouse; the in-game menu draws its own cursor (PortOverlay::SetOpen).
    SDL_HideCursor();
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    LOG_INFO(Frontend, "Window {}x{} on {}", w, h, driver);
}

// Windowed, borderless (desktop-sized, no mode change) or exclusive fullscreen at the desktop
// mode. Window thread only (SDL). The swapchain follows the size events.
void WindowSDL::ApplyDisplayMode(int mode) {
    display_mode = mode;
    if (!window) {
        return; // headless: no window to mode-switch
    }
    if (mode == PortGraphics::Windowed) {
        SDL_SetWindowFullscreen(window, false);
    } else {
        const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window));
        const bool exclusive = mode == PortGraphics::Fullscreen && desktop;
        if (!SDL_SetWindowFullscreenMode(window, exclusive ? desktop : nullptr)) {
            LOG_WARNING(Frontend, "Fullscreen mode: {}", SDL_GetError());
        }
        SDL_SetWindowFullscreen(window, true);
    }
    SDL_SyncWindow(window);
    std::printf("Window: %s\n", PortGraphics::DisplayModeNames[mode]);
}

WindowSDL::~WindowSDL() {
    if (window) {
        SDL_DestroyWindow(window);
    }
}

void WindowSDL::BeginTextInput(const std::string& initial, const std::string& prompt) {
    std::scoped_lock lock{text_mutex};
    text = initial;
    text_prompt = prompt;
    text_state = 0;
    text_requested = true;
}

int WindowSDL::PollTextInput(std::string& out) {
    std::scoped_lock lock{text_mutex};
    out = text;
    return text_state;
}

void WindowSDL::UpdateTextTitle() {
    const std::string title = text_active ? base_title + " \u2014 " + text_prompt + ": " + text + "_  (Enter = OK, Esc = cancel)"
                                          : base_title;
    if (window) {
        SDL_SetWindowTitle(window, title.c_str());
    }
    PortOverlay::SetTextEntry(text_active, text_prompt, text);
}

bool WindowSDL::PollEvents() {
    {
        std::scoped_lock lock{text_mutex};
        if (text_requested) { // SDL text input must be toggled from the window thread
            text_requested = false;
            text_active = true;
            if (window) {
                SDL_StartTextInput(window);
            }
            UpdateTextTitle();
        }
    }
    if (!text_active && window) {
        PortOverlay::UpdateTextInput(window);
    }
    if (const int mode = PortSettings::Get().display_mode; mode != display_mode) {
        ApplyDisplayMode(mode);
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (text_active && (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_KEY_DOWN)) {
            std::scoped_lock lock{text_mutex};
            if (event.type == SDL_EVENT_TEXT_INPUT) {
                text += event.text.text;
            } else if (event.key.key == SDLK_BACKSPACE && !text.empty()) {
                size_t cut = text.size() - 1; // drop one UTF-8 code point
                while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                text.erase(cut);
            } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER || event.key.key == SDLK_ESCAPE) {
                text_state = event.key.key == SDLK_ESCAPE ? 2 : 1;
                text_active = false;
                SDL_StopTextInput(window);
            }
            UpdateTextTitle();
            continue;
        }
        // The controller finishes the text dialog too: Cross (A) accepts, Circle (B) cancels.
        if (text_active && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
             event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) {
            std::scoped_lock lock{text_mutex};
            text_state = event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : 2;
            text_active = false;
            SDL_StopTextInput(window);
            UpdateTextTitle();
            continue;
        }
        if (PortOverlay::HandleEvent(event)) {
            continue;
        }
        if (mouse.captured) {
            std::scoped_lock lock{mouse_mutex};
            if (event.type == SDL_EVENT_MOUSE_MOTION) {
                mouse.dx += event.motion.xrel;
                mouse.dy += event.motion.yrel;
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                mouse.buttons |= SDL_BUTTON_MASK(event.button.button);
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                mouse.buttons &= ~SDL_BUTTON_MASK(event.button.button);
            }
        }
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
            if (event.key.key == SDLK_F7 && !event.key.repeat) {
                auto& s = PortSettings::Get();
                s.mouse_look = !s.mouse_look;
                PortSettings::Save();
            }
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            window_focused = event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            width = w;
            height = h;
            break;
        }
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            std::printf("Window: received close event 0x%x\n", unsigned(event.type));
            is_open = false;
            break;
        default:
            break;
        }
    }
    // Captured (relative mode, cursor hidden) only while the game itself takes the input: a
    // click that focuses the window or picks a menu entry never reaches the pad.
    const bool capture = PortSettings::Get().mouse_look && window_focused && !text_active &&
                         !PortOverlay::CapturesInput();
    if (capture != bool(mouse.captured)) {
        if (window) {
            SDL_SetWindowRelativeMouseMode(window, capture);
        }
        std::scoped_lock lock{mouse_mutex};
        mouse = {};
        mouse.captured = capture;
    }
    return is_open;
}

} // namespace Frontend

#include "platform/capture/screenshot.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/capture/bitmap_writer.hpp"

#ifdef _WIN32
#include "platform/capture/d3d11_capture.hpp"
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include "platform/capture/mac_capture.hpp"

#include <ApplicationServices/ApplicationServices.h>
#else
#ifdef KISEKI_HAS_XDG_DESKTOP_PORTAL
#include "platform/capture/wayland_portal_capture.hpp"
#endif
#ifdef KISEKI_HAS_X11
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <cstdlib>
#endif
#endif

namespace kiseki::platform::capture {

namespace {

OperationResult fail_operation(std::string error) {
    return OperationResult{
        .ok = false,
        .code = 2,
        .message = "",
        .error = std::move(error),
    };
}

CaptureResult fail_capture(const std::filesystem::path& path, std::string error) {
    return CaptureResult{
        .ok = false,
        .code = 2,
        .output_path = path,
        .width = 0,
        .height = 0,
        .error = std::move(error),
    };
}

bool valid_burst_prefix(const std::string& prefix) {
    if (prefix.empty() || prefix == "." || prefix == "..") {
        return false;
    }
    for (char c : prefix) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7f || c == '/' || c == '\\' || c == ':') {
            return false;
        }
    }
    return prefix.find("..") == std::string::npos;
}

std::filesystem::path frame_path(const BurstOptions& options, std::uint32_t index) {
    std::ostringstream name;
    name << options.prefix << '_' << std::setw(4) << std::setfill('0') << index << ".bmp";
    return options.output_directory / name.str();
}

#ifdef _WIN32
template <typename Fn>
struct ScopeGuard {
    Fn fn;
    bool active = true;
    ~ScopeGuard() {
        if (active) fn();
    }
};

std::optional<HWND> hwnd_from_id(const std::string& id) {
    if (id.empty() || id[0] == '-' || id[0] == '+' || std::isspace(static_cast<unsigned char>(id[0]))) {
        return std::nullopt;
    }
    try {
        std::size_t consumed = 0;
        const auto value = std::stoull(id, &consumed, 0);
        if (consumed != id.size() || value > static_cast<unsigned long long>(std::numeric_limits<std::uintptr_t>::max())) {
            return std::nullopt;
        }
        return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(value));
    } catch (...) {
        return std::nullopt;
    }
}

CaptureResult capture_hwnd_bmp(HWND hwnd, const std::filesystem::path& output_path) {
    RECT rect{};
    if (GetWindowRect(hwnd, &rect) == 0) {
        return fail_capture(output_path, "GetWindowRect failed");
    }

    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return fail_capture(output_path, "target window has empty dimensions");
    }
    const std::uint64_t byte_count =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4ULL;
    if (byte_count > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) - 54ULL) {
        return fail_capture(output_path, "target window dimensions exceed supported bitmap size");
    }

    HDC window_dc = GetWindowDC(hwnd);
    if (window_dc == nullptr) {
        return fail_capture(output_path, "GetWindowDC failed");
    }
    ScopeGuard release_window_dc{[hwnd, window_dc] { ReleaseDC(hwnd, window_dc); }};

    HDC memory_dc = CreateCompatibleDC(window_dc);
    if (memory_dc == nullptr) {
        return fail_capture(output_path, "CreateCompatibleDC failed");
    }
    ScopeGuard delete_memory_dc{[memory_dc] { DeleteDC(memory_dc); }};

    HBITMAP bitmap = CreateCompatibleBitmap(window_dc, width, height);
    if (bitmap == nullptr) {
        return fail_capture(output_path, "CreateCompatibleBitmap failed");
    }
    ScopeGuard delete_bitmap{[bitmap] { DeleteObject(bitmap); }};

    const HGDIOBJ old_bitmap = SelectObject(memory_dc, bitmap);
    if (old_bitmap == nullptr || old_bitmap == HGDI_ERROR) {
        return fail_capture(output_path, "SelectObject failed");
    }
    const UINT render_full_content = 0x00000002;
    const BOOL printed = PrintWindow(hwnd, memory_dc, render_full_content);
    // Win32 requires deselecting the HBITMAP from memory_dc before calling GetDIBits.
    SelectObject(memory_dc, old_bitmap);

    if (!printed) {
        return fail_capture(output_path, "PrintWindow failed; target may not support OS window capture");
    }

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(byte_count));
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    const int lines = GetDIBits(memory_dc, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info, DIB_RGB_COLORS);
    if (lines != height) {
        return fail_capture(output_path, "GetDIBits failed");
    }

    return write_bgra_bmp(output_path, width, height, pixels);
}
#endif

#ifdef __APPLE__
std::optional<CGWindowID> cg_window_id_from_string(const std::string& id) {
    try {
        std::size_t consumed = 0;
        const auto value = std::stoull(id, &consumed, 0);
        if (consumed != id.size() || value > static_cast<unsigned long long>(std::numeric_limits<std::uint32_t>::max())) {
            return std::nullopt;
        }
        return static_cast<CGWindowID>(value);
    } catch (...) {
        return std::nullopt;
    }
}

#endif

#ifndef _WIN32
#ifdef KISEKI_HAS_X11
std::uint8_t component_from_mask(unsigned long pixel, unsigned long mask) {
    if (mask == 0) {
        return 0;
    }

    unsigned int shift = 0;
    while (((mask >> shift) & 1UL) == 0) {
        ++shift;
    }

    unsigned long max_value = mask >> shift;
    const unsigned long value = (pixel & mask) >> shift;
    return static_cast<std::uint8_t>((value * 255UL) / max_value);
}

std::mutex& x11_capture_error_mutex() {
    static std::mutex mutex;
    return mutex;
}

int last_x11_error_code = 0;

int capture_x11_error(Display*, XErrorEvent* event) {
    last_x11_error_code = event ? event->error_code : 1;
    return 0;
}

std::optional<Window> parse_x11_window_id(const std::string& id) {
    if (id.empty() || id[0] == '-' || id[0] == '+' || std::isspace(static_cast<unsigned char>(id[0]))) {
        return std::nullopt;
    }
    try {
        std::size_t consumed = 0;
        const unsigned long long value = std::stoull(id, &consumed, 0);
        if (consumed != id.size() || value > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        return static_cast<Window>(value);
    } catch (...) {
        return std::nullopt;
    }
}

bool x11_get_image_supported(Display* display, Window root) {
    std::lock_guard<std::mutex> lock{x11_capture_error_mutex()};
    last_x11_error_code = 0;
    auto* old_handler = XSetErrorHandler(capture_x11_error);
    XImage* image = XGetImage(display, root, 0, 0, 1, 1, AllPlanes, ZPixmap);
    XSync(display, False);
    const int err = last_x11_error_code;
    XSetErrorHandler(old_handler);
    if (image != nullptr) {
        XDestroyImage(image);
    }
    return err == 0 && image != nullptr;
}

CaptureResult capture_desktop_bmp_x11(const std::filesystem::path& output_path) {
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail_capture(output_path, "XOpenDisplay failed; DISPLAY is not available");
    }

    const int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    XWindowAttributes attributes{};
    if (XGetWindowAttributes(display, root, &attributes) == 0 ||
        attributes.width <= 0 || attributes.height <= 0) {
        XCloseDisplay(display);
        return fail_capture(output_path, "XGetWindowAttributes failed");
    }

    int err = 0;
    XImage* image = nullptr;
    {
        std::lock_guard<std::mutex> lock{x11_capture_error_mutex()};
        last_x11_error_code = 0;
        auto* old_handler = XSetErrorHandler(capture_x11_error);
        image = XGetImage(
            display,
            root,
            0,
            0,
            static_cast<unsigned int>(attributes.width),
            static_cast<unsigned int>(attributes.height),
            AllPlanes,
            ZPixmap);
        XSync(display, False);
        err = last_x11_error_code;
        XSetErrorHandler(old_handler);
    }
    if (err != 0 || image == nullptr) {
        if (image != nullptr) {
            XDestroyImage(image);
        }
        XCloseDisplay(display);
        return fail_capture(output_path, "XGetImage failed; this X11 session does not allow root screenshot capture");
    }

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(attributes.width) * static_cast<std::size_t>(attributes.height) * 4U);
    for (int y = 0; y < attributes.height; ++y) {
        for (int x = 0; x < attributes.width; ++x) {
            const unsigned long pixel = XGetPixel(image, x, y);
            const auto offset = (static_cast<std::size_t>(y) * static_cast<std::size_t>(attributes.width) + static_cast<std::size_t>(x)) * 4U;
            pixels[offset + 0] = component_from_mask(pixel, image->blue_mask);
            pixels[offset + 1] = component_from_mask(pixel, image->green_mask);
            pixels[offset + 2] = component_from_mask(pixel, image->red_mask);
            pixels[offset + 3] = 0xFF;
        }
    }

    XDestroyImage(image);
    XCloseDisplay(display);

    return write_bgra_bmp(output_path, attributes.width, attributes.height, pixels);
}
#endif
#endif

}

bool desktop_capture_available() {
#ifdef _WIN32
    return d3d11_desktop_capture_available();
#elif defined(__APPLE__)
    return CGPreflightScreenCaptureAccess();
#else
    bool x11_supported = false;
#ifdef KISEKI_HAS_X11
    const char* display = std::getenv("DISPLAY");
    if (display != nullptr && display[0] != '\0') {
        Display* xdisplay = XOpenDisplay(nullptr);
        if (xdisplay != nullptr) {
            const Window root = RootWindow(xdisplay, DefaultScreen(xdisplay));
            x11_supported = x11_get_image_supported(xdisplay, root);
            XCloseDisplay(xdisplay);
        }
    }
#endif
    if (x11_supported) {
        return true;
    }
#ifdef KISEKI_HAS_XDG_DESKTOP_PORTAL
    return wayland_portal_capture_available();
#else
    return false;
#endif
#endif
}

bool window_capture_available() {
#ifdef _WIN32
    return true;
#elif defined(__APPLE__)
    return CGPreflightScreenCaptureAccess() && kiseki::platform::target::target_window_available();
#else
#ifdef KISEKI_HAS_X11
    return kiseki::platform::target::target_window_available();
#else
    return false;
#endif
#endif
}

CaptureResult capture_desktop_bmp(const std::filesystem::path& output_path) {
#ifdef _WIN32
    return capture_desktop_bmp_d3d11(output_path);
#elif defined(__APPLE__)
    if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) {
        return fail_capture(output_path, "macOS Screen Recording permission is required for desktop screenshots; approve the prompt in System Settings and rerun");
    }
    return capture_desktop_bmp_screencapturekit(output_path);
#else
    std::string x11_error;
#ifdef KISEKI_HAS_X11
    const char* display = std::getenv("DISPLAY");
    if (display != nullptr && display[0] != '\0') {
        const auto x11_capture = capture_desktop_bmp_x11(output_path);
        if (x11_capture.ok) {
            return x11_capture;
        }
        x11_error = x11_capture.error;
    }
#endif
#ifdef KISEKI_HAS_XDG_DESKTOP_PORTAL
    if (wayland_portal_capture_available()) {
        const auto portal_capture = capture_desktop_bmp_wayland_portal(output_path);
        if (portal_capture.ok || x11_error.empty()) {
            return portal_capture;
        }
        return fail_capture(output_path, x11_error + "; Wayland portal fallback failed: " + portal_capture.error);
    }
#endif
    if (!x11_error.empty()) {
        return fail_capture(output_path, x11_error);
    }
#if defined(KISEKI_HAS_X11) || defined(KISEKI_HAS_XDG_DESKTOP_PORTAL)
    return fail_capture(output_path, "Linux desktop capture requires a usable X11 DISPLAY or Wayland XDG Desktop Portal session");
#else
    return fail_capture(output_path, "Linux desktop capture support was not compiled in; build with X11 or XDG Desktop Portal support");
#endif
#endif
}

CaptureResult capture_window_bmp(const kiseki::platform::target::TargetQuery& target, const std::filesystem::path& output_path) {
    const auto resolved = kiseki::platform::target::resolve_window(target);
    if (!resolved.ok) {
        return fail_capture(output_path, resolved.error);
    }

#ifdef _WIN32
    const auto hwnd = hwnd_from_id(resolved.window.id);
    if (!hwnd || !IsWindow(*hwnd)) {
        return fail_capture(output_path, "resolved target window is no longer valid");
    }
    return capture_hwnd_bmp(*hwnd, output_path);
#elif defined(__APPLE__)
    if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) {
        return fail_capture(output_path, "macOS Screen Recording permission is required for window screenshots; approve the prompt in System Settings and rerun");
    }

    const auto window_id = cg_window_id_from_string(resolved.window.id);
    if (!window_id) {
        return fail_capture(output_path, "resolved target window id is invalid");
    }

    return capture_window_bmp_screencapturekit(*window_id, output_path);
#else
#ifdef KISEKI_HAS_X11
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail_capture(output_path, "XOpenDisplay failed; DISPLAY is not available");
    }

    const auto parsed_window = parse_x11_window_id(resolved.window.id);
    if (!parsed_window) {
        XCloseDisplay(display);
        return fail_capture(output_path, "resolved target window id is invalid");
    }
    const Window window = *parsed_window;

    int err = 0;
    XWindowAttributes attributes{};
    XImage* image = nullptr;
    {
        std::lock_guard<std::mutex> lock{x11_capture_error_mutex()};
        last_x11_error_code = 0;
        auto* old_handler = XSetErrorHandler(capture_x11_error);
        const Status attrs_ok = XGetWindowAttributes(display, window, &attributes);
        XSync(display, False);
        if (attrs_ok != 0 && last_x11_error_code == 0 && attributes.width > 0 && attributes.height > 0) {
            image = XGetImage(
                display,
                window,
                0,
                0,
                static_cast<unsigned int>(attributes.width),
                static_cast<unsigned int>(attributes.height),
                AllPlanes,
                ZPixmap);
            XSync(display, False);
        }
        err = last_x11_error_code;
        XSetErrorHandler(old_handler);
    }
    if (err != 0 || image == nullptr || attributes.width <= 0 || attributes.height <= 0) {
        if (image != nullptr) {
            XDestroyImage(image);
        }
        XCloseDisplay(display);
        return fail_capture(output_path, "XGetImage failed; target may not support OS window capture in this session");
    }

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(attributes.width) * static_cast<std::size_t>(attributes.height) * 4U);
    for (int y = 0; y < attributes.height; ++y) {
        for (int x = 0; x < attributes.width; ++x) {
            const unsigned long pixel = XGetPixel(image, x, y);
            const auto offset = (static_cast<std::size_t>(y) * static_cast<std::size_t>(attributes.width) + static_cast<std::size_t>(x)) * 4U;
            pixels[offset + 0] = component_from_mask(pixel, image->blue_mask);
            pixels[offset + 1] = component_from_mask(pixel, image->green_mask);
            pixels[offset + 2] = component_from_mask(pixel, image->red_mask);
            pixels[offset + 3] = 0xFF;
        }
    }

    XDestroyImage(image);
    XCloseDisplay(display);
    return write_bgra_bmp(output_path, attributes.width, attributes.height, pixels);
#else
    return fail_capture(output_path, "Linux X11 window capture support was not compiled in");
#endif
#endif
}

CaptureResult capture_background_window_bmp(const kiseki::platform::target::TargetQuery& target, const std::filesystem::path& output_path) {
    return capture_window_bmp(target, output_path);
}

OperationResult capture_burst_bmp(const BurstOptions& options) {
    if (options.frames == 0 || options.fps == 0) {
        return fail_operation("burst frames and fps must be greater than zero");
    }
    if (!valid_burst_prefix(options.prefix)) {
        return fail_operation("burst prefix must be a plain filename prefix without path separators or '..'");
    }

    const auto frame_interval = std::chrono::microseconds{1'000'000 / options.fps};
    std::filesystem::path last_path;
    for (std::uint32_t index = 0; index < options.frames; ++index) {
        const auto start = std::chrono::steady_clock::now();
        last_path = frame_path(options, index);
        const auto result = capture_desktop_bmp(last_path);
        if (!result.ok) {
            return fail_operation(result.error);
        }

        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (index + 1 < options.frames && elapsed < frame_interval) {
            std::this_thread::sleep_for(frame_interval - elapsed);
        }
    }

    return OperationResult{
        .ok = true,
        .code = 0,
        .message = "captured " + std::to_string(options.frames) + " frames to " + options.output_directory.string(),
        .error = "",
    };
}

OperationResult capture_window_burst_bmp(const WindowBurstOptions& options) {
    if (options.frames == 0 || options.fps == 0) {
        return fail_operation("burst frames and fps must be greater than zero");
    }
    if (!valid_burst_prefix(options.prefix)) {
        return fail_operation("burst prefix must be a plain filename prefix without path separators or '..'");
    }

    const BurstOptions frame_options{
        .output_directory = options.output_directory,
        .prefix = options.prefix,
        .frames = options.frames,
        .fps = options.fps,
    };
    const auto frame_interval = std::chrono::microseconds{1'000'000 / options.fps};
    for (std::uint32_t index = 0; index < options.frames; ++index) {
        const auto start = std::chrono::steady_clock::now();
        const auto result = capture_window_bmp(options.target, frame_path(frame_options, index));
        if (!result.ok) {
            return fail_operation(result.error);
        }

        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (index + 1 < options.frames && elapsed < frame_interval) {
            std::this_thread::sleep_for(frame_interval - elapsed);
        }
    }

    return OperationResult{
        .ok = true,
        .code = 0,
        .message = "captured " + std::to_string(options.frames) + " target-window frames to " + options.output_directory.string(),
        .error = "",
    };
}

}

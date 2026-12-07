#include "platform/target/target.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <ApplicationServices/ApplicationServices.h>
#else
#ifdef KISEKI_HAS_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <cstdlib>
#endif
#endif

namespace kiseki::platform::target {

namespace {

ResolveResult fail(std::string error) {
    return ResolveResult{
        .ok = false,
        .code = 2,
        .window = {},
        .error = std::move(error),
    };
}

ListResult fail_list(std::string error) {
    return ListResult{
        .ok = false,
        .code = 2,
        .windows = {},
        .error = std::move(error),
    };
}

InspectResult fail_inspect(std::string error) {
    return InspectResult{
        .ok = false,
        .code = 2,
        .window = {},
        .children = {},
        .error = std::move(error),
    };
}

ResolveResult ok(TargetWindow window) {
    return ResolveResult{
        .ok = true,
        .code = 0,
        .window = std::move(window),
        .error = "",
    };
}

InspectResult ok_inspect(TargetWindow window, std::vector<TargetChildWindow> children) {
    return InspectResult{
        .ok = true,
        .code = 0,
        .window = std::move(window),
        .children = std::move(children),
        .error = "",
    };
}

ListResult ok_list(std::vector<TargetWindow> windows) {
    return ListResult{
        .ok = true,
        .code = 0,
        .windows = std::move(windows),
        .error = "",
    };
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool title_matches(const std::string& title, const std::string& needle) {
    return needle.empty() || lower_copy(title).find(lower_copy(needle)) != std::string::npos;
}

std::optional<unsigned long long> parse_window_id(const std::string& id) {
    if (id.empty() || id[0] == '-' || id[0] == '+' || std::isspace(static_cast<unsigned char>(id[0]))) {
        return std::nullopt;
    }
    try {
        std::size_t consumed = 0;
        const unsigned long long value = std::stoull(id, &consumed, 0);
        if (consumed != id.size()) {
            return std::nullopt;
        }
#ifdef _WIN32
        if (value > static_cast<unsigned long long>(std::numeric_limits<std::uintptr_t>::max())) {
            return std::nullopt;
        }
#endif
        return value;
    } catch (...) {
        return std::nullopt;
    }
}

bool query_matches(const TargetQuery& query, const TargetWindow& window) {
    if (!title_matches(window.title, query.title)) {
        return false;
    }
    if (query.pid != 0 && query.pid != window.pid) {
        return false;
    }
    if (!query.window_id.empty()) {
        const auto requested = parse_window_id(query.window_id);
        const auto actual = parse_window_id(window.id);
        if (!requested || !actual || *requested != *actual) {
            return false;
        }
    }
    return true;
}

ResolveResult single_match_or_error(const std::vector<TargetWindow>& matches) {
    if (matches.empty()) {
        return fail("target window not found");
    }
    if (matches.size() > 1) {
        return fail("target selector matched " + std::to_string(matches.size()) + " windows; add --target-pid or --target-window-id");
    }
    return ok(matches.front());
}

#ifdef _WIN32

std::string utf16_to_utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string output(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), output.data(), size, nullptr, nullptr);
    return output;
}

std::string window_text(HWND hwnd) {
    const int length = GetWindowTextLengthW(hwnd);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length) + 1U, L'\0');
    const int copied = GetWindowTextW(hwnd, wide.data(), static_cast<int>(wide.size()));
    wide.resize(static_cast<std::size_t>(copied > 0 ? copied : 0));
    return utf16_to_utf8(wide);
}

std::string window_class_name(HWND hwnd) {
    wchar_t buffer[256]{};
    const int copied = GetClassNameW(hwnd, buffer, static_cast<int>(sizeof(buffer) / sizeof(buffer[0])));
    if (copied <= 0) {
        return {};
    }
    return utf16_to_utf8(std::wstring{buffer, buffer + copied});
}

std::string hwnd_id(HWND hwnd) {
    std::ostringstream stream;
    stream << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(hwnd);
    return stream.str();
}

std::optional<TargetWindow> describe_window(HWND hwnd) {
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
        return std::nullopt;
    }

    RECT rect{};
    if (GetWindowRect(hwnd, &rect) == 0) {
        return std::nullopt;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return std::nullopt;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    return TargetWindow{
        .id = hwnd_id(hwnd),
        .title = window_text(hwnd),
        .pid = static_cast<std::uint32_t>(pid),
        .x = rect.left,
        .y = rect.top,
        .width = width,
        .height = height,
    };
}

std::optional<TargetChildWindow> describe_child_window(HWND hwnd, HWND parent) {
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
        return std::nullopt;
    }

    RECT rect{};
    if (GetWindowRect(hwnd, &rect) == 0) {
        return std::nullopt;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return std::nullopt;
    }

    return TargetChildWindow{
        .id = hwnd_id(hwnd),
        .parent_id = hwnd_id(parent),
        .title = window_text(hwnd),
        .class_name = window_class_name(hwnd),
        .x = rect.left,
        .y = rect.top,
        .width = width,
        .height = height,
    };
}

struct EnumContext {
    TargetQuery query;
    std::vector<TargetWindow> matches;
};

BOOL CALLBACK enum_windows_proc(HWND hwnd, LPARAM lparam) {
    auto* context = reinterpret_cast<EnumContext*>(lparam);
    const auto window = describe_window(hwnd);
    if (window && query_matches(context->query, *window)) {
        context->matches.push_back(*window);
    }
    return TRUE;
}

std::vector<TargetWindow> enumerate_windows(const TargetQuery& filter) {
    if (!filter.window_id.empty()) {
        const auto window_id = parse_window_id(filter.window_id);
        if (!window_id) {
            return {};
        }
        HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(*window_id));
        const auto window = describe_window(hwnd);
        if (window && query_matches(filter, *window)) {
            return {*window};
        }
        return {};
    }

    EnumContext context{
        .query = filter,
        .matches = {},
    };
    EnumWindows(enum_windows_proc, reinterpret_cast<LPARAM>(&context));
    return std::move(context.matches);
}

struct ChildEnumContext {
    HWND parent = nullptr;
    std::vector<TargetChildWindow> children;
};

BOOL CALLBACK enum_child_windows_proc(HWND hwnd, LPARAM lparam) {
    auto* context = reinterpret_cast<ChildEnumContext*>(lparam);
    const auto child = describe_child_window(hwnd, context->parent);
    if (child) {
        context->children.push_back(*child);
    }
    return TRUE;
}

std::vector<TargetChildWindow> enumerate_child_windows(HWND parent) {
    ChildEnumContext context{
        .parent = parent,
        .children = {},
    };
    EnumChildWindows(parent, enum_child_windows_proc, reinterpret_cast<LPARAM>(&context));
    return std::move(context.children);
}

#elif defined(__APPLE__)

std::string cf_string_to_utf8(CFStringRef value) {
    if (value == nullptr) {
        return {};
    }

    const CFIndex length = CFStringGetLength(value);
    const CFIndex max_size = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
    if (max_size <= 1) {
        return {};
    }

    std::string output(static_cast<std::size_t>(max_size), '\0');
    if (!CFStringGetCString(value, output.data(), max_size, kCFStringEncodingUTF8)) {
        return {};
    }
    output.resize(std::strlen(output.c_str()));
    return output;
}

std::optional<long long> cf_number_to_i64(CFDictionaryRef dictionary, CFStringRef key) {
    CFNumberRef value = static_cast<CFNumberRef>(CFDictionaryGetValue(dictionary, key));
    if (value == nullptr || CFGetTypeID(value) != CFNumberGetTypeID()) {
        return std::nullopt;
    }

    long long result = 0;
    if (!CFNumberGetValue(value, kCFNumberLongLongType, &result)) {
        return std::nullopt;
    }
    return result;
}

std::optional<double> cf_number_to_double(CFDictionaryRef dictionary, CFStringRef key) {
    CFNumberRef value = static_cast<CFNumberRef>(CFDictionaryGetValue(dictionary, key));
    if (value == nullptr || CFGetTypeID(value) != CFNumberGetTypeID()) {
        return std::nullopt;
    }

    double result = 0.0;
    if (!CFNumberGetValue(value, kCFNumberDoubleType, &result)) {
        return std::nullopt;
    }
    return result;
}

std::string cf_dictionary_string(CFDictionaryRef dictionary, CFStringRef key) {
    CFStringRef value = static_cast<CFStringRef>(CFDictionaryGetValue(dictionary, key));
    if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID()) {
        return {};
    }
    return cf_string_to_utf8(value);
}

std::string cg_window_id(CGWindowID window) {
    std::ostringstream stream;
    stream << "0x" << std::hex << static_cast<unsigned long>(window);
    return stream.str();
}

std::optional<CGWindowID> parse_cg_window_id(const std::string& id) {
    const auto value = parse_window_id(id);
    if (!value || *value > static_cast<unsigned long long>(std::numeric_limits<std::uint32_t>::max())) {
        return std::nullopt;
    }
    return static_cast<CGWindowID>(*value);
}

std::optional<TargetWindow> describe_cg_window(CFDictionaryRef dictionary) {
    const auto window_number = cf_number_to_i64(dictionary, kCGWindowNumber);
    if (!window_number ||
        *window_number <= 0 ||
        *window_number > static_cast<long long>(std::numeric_limits<std::uint32_t>::max())) {
        return std::nullopt;
    }

    const auto layer = cf_number_to_i64(dictionary, kCGWindowLayer).value_or(0);
    if (layer != 0) {
        return std::nullopt;
    }

    const auto alpha = cf_number_to_double(dictionary, kCGWindowAlpha).value_or(1.0);
    if (alpha <= 0.0) {
        return std::nullopt;
    }

    CFDictionaryRef bounds_value = static_cast<CFDictionaryRef>(CFDictionaryGetValue(dictionary, kCGWindowBounds));
    if (bounds_value == nullptr || CFGetTypeID(bounds_value) != CFDictionaryGetTypeID()) {
        return std::nullopt;
    }

    CGRect bounds{};
    if (!CGRectMakeWithDictionaryRepresentation(bounds_value, &bounds)) {
        return std::nullopt;
    }
    if (bounds.size.width <= 0.0 || bounds.size.height <= 0.0) {
        return std::nullopt;
    }

    const std::string owner = cf_dictionary_string(dictionary, kCGWindowOwnerName);
    const std::string name = cf_dictionary_string(dictionary, kCGWindowName);
    std::string title = name;
    if (!owner.empty() && !name.empty()) {
        title = owner + " - " + name;
    } else if (title.empty()) {
        title = owner;
    }

    auto safe_round_int = [](double value) -> int {
        if (!std::isfinite(value)) return 0;
        const double clamped = std::clamp(
            value,
            static_cast<double>(std::numeric_limits<int>::min()),
            static_cast<double>(std::numeric_limits<int>::max()));
        return static_cast<int>(std::llround(clamped));
    };

    const auto pid = cf_number_to_i64(dictionary, kCGWindowOwnerPID).value_or(0);
    return TargetWindow{
        .id = cg_window_id(static_cast<CGWindowID>(*window_number)),
        .title = title,
        .pid = pid > 0 && pid <= static_cast<long long>(std::numeric_limits<std::uint32_t>::max()) ? static_cast<std::uint32_t>(pid) : 0U,
        .x = safe_round_int(bounds.origin.x),
        .y = safe_round_int(bounds.origin.y),
        .width = safe_round_int(bounds.size.width),
        .height = safe_round_int(bounds.size.height),
    };
}

std::vector<TargetWindow> enumerate_windows(const TargetQuery& filter) {
    CGWindowListOption options = kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements;
    CGWindowID relative_window = kCGNullWindowID;
    if (!filter.window_id.empty()) {
        const auto window_id = parse_cg_window_id(filter.window_id);
        if (!window_id) {
            return {};
        }
        options = kCGWindowListOptionIncludingWindow;
        relative_window = *window_id;
    }

    CFArrayRef windows = CGWindowListCopyWindowInfo(options, relative_window);
    if (windows == nullptr) {
        return {};
    }

    std::vector<TargetWindow> matches;
    const CFIndex count = CFArrayGetCount(windows);
    for (CFIndex index = 0; index < count; ++index) {
        CFDictionaryRef dictionary = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows, index));
        if (dictionary == nullptr || CFGetTypeID(dictionary) != CFDictionaryGetTypeID()) {
            continue;
        }
        const auto window = describe_cg_window(dictionary);
        if (window && query_matches(filter, *window)) {
            matches.push_back(*window);
        }
    }
    CFRelease(windows);
    return matches;
}

#else
#ifdef KISEKI_HAS_X11

std::mutex& target_x11_error_mutex() {
    static std::mutex mutex;
    return mutex;
}

int ignore_target_x11_error(Display*, XErrorEvent*) {
    return 0;
}

class ScopedX11ErrorGuard {
public:
    ScopedX11ErrorGuard() : lock_{target_x11_error_mutex()}, previous_{XSetErrorHandler(ignore_target_x11_error)} {}
    ~ScopedX11ErrorGuard() { XSetErrorHandler(previous_); }
    ScopedX11ErrorGuard(const ScopedX11ErrorGuard&) = delete;
    ScopedX11ErrorGuard& operator=(const ScopedX11ErrorGuard&) = delete;

private:
    std::unique_lock<std::mutex> lock_;
    int (*previous_)(Display*, XErrorEvent*) = nullptr;
};

// Replace invalid UTF-8 byte sequences with U+FFFD and strip NUL bytes so
// untrusted X11 window metadata cannot crash strict UTF-8 JSON serializers.
std::string sanitize_utf8(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    constexpr std::string_view kReplacement = "\xEF\xBF\xBD";
    std::size_t i = 0;
    while (i < input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        if (b0 == 0x00) {
            ++i;
            continue;
        }
        if (b0 < 0x80) {
            out.push_back(static_cast<char>(b0));
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF && i + 1 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            if ((b1 & 0xC0) == 0x80) {
                out.append(input.substr(i, 2));
                i += 2;
                continue;
            }
        } else if (b0 >= 0xE0 && b0 <= 0xEF && i + 2 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            const auto b2 = static_cast<unsigned char>(input[i + 2]);
            const bool valid = ((b1 & 0xC0) == 0x80) && ((b2 & 0xC0) == 0x80) &&
                               !(b0 == 0xE0 && b1 < 0xA0) &&
                               !(b0 == 0xED && b1 >= 0xA0);
            if (valid) {
                out.append(input.substr(i, 3));
                i += 3;
                continue;
            }
        } else if (b0 >= 0xF0 && b0 <= 0xF4 && i + 3 < input.size()) {
            const auto b1 = static_cast<unsigned char>(input[i + 1]);
            const auto b2 = static_cast<unsigned char>(input[i + 2]);
            const auto b3 = static_cast<unsigned char>(input[i + 3]);
            const bool valid = ((b1 & 0xC0) == 0x80) && ((b2 & 0xC0) == 0x80) && ((b3 & 0xC0) == 0x80) &&
                               !(b0 == 0xF0 && b1 < 0x90) &&
                               !(b0 == 0xF4 && b1 >= 0x90);
            if (valid) {
                out.append(input.substr(i, 4));
                i += 4;
                continue;
            }
        }
        out.append(kReplacement);
        ++i;
    }
    return out;
}

std::optional<unsigned long> parse_x11_window_id(const std::string& id) {
    const auto value = parse_window_id(id);
    if (!value || *value > static_cast<unsigned long long>(std::numeric_limits<std::uint32_t>::max())) {
        return std::nullopt;
    }
    return static_cast<unsigned long>(*value);
}

std::string get_window_title(Display* display, Window window) {
    std::string title;
    Atom utf8 = XInternAtom(display, "UTF8_STRING", True);
    Atom net_wm_name = XInternAtom(display, "_NET_WM_NAME", True);
    if (utf8 != None && net_wm_name != None) {
        Atom actual_type = None;
        int actual_format = 0;
        unsigned long items = 0;
        unsigned long bytes_after = 0;
        unsigned char* data = nullptr;
        if (XGetWindowProperty(display, window, net_wm_name, 0, 1024, False, utf8, &actual_type, &actual_format, &items, &bytes_after, &data) == Success && data != nullptr) {
            if (actual_format == 8 && items > 0) {
                title = sanitize_utf8(std::string_view(reinterpret_cast<const char*>(data), static_cast<std::size_t>(items)));
            }
            XFree(data);
        }
    }

    if (title.empty()) {
        char* name = nullptr;
        if (XFetchName(display, window, &name) != 0 && name != nullptr) {
            title = sanitize_utf8(name);
            XFree(name);
        }
    }
    return title;
}

std::uint32_t get_window_pid(Display* display, Window window) {
    Atom pid_atom = XInternAtom(display, "_NET_WM_PID", True);
    if (pid_atom == None) {
        return 0;
    }

    Atom actual_type = None;
    int actual_format = 0;
    unsigned long items = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    std::uint32_t pid = 0;
    if (XGetWindowProperty(display, window, pid_atom, 0, 1, False, XA_CARDINAL, &actual_type, &actual_format, &items, &bytes_after, &data) == Success && data != nullptr) {
        if (items > 0 && actual_format == 32) {
            pid = static_cast<std::uint32_t>(*reinterpret_cast<unsigned long*>(data));
        }
        XFree(data);
    }
    return pid;
}

std::string get_window_class(Display* display, Window window) {
    Atom wm_class = XInternAtom(display, "WM_CLASS", True);
    if (wm_class == None) {
        return {};
    }

    Atom actual_type = None;
    int actual_format = 0;
    unsigned long items = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    std::string result;
    if (XGetWindowProperty(display, window, wm_class, 0, 1024, False, XA_STRING, &actual_type, &actual_format, &items, &bytes_after, &data) == Success && data != nullptr) {
        if (actual_format == 8 && items > 0) {
            const char* text = reinterpret_cast<const char*>(data);
            const char* end = text + items;
            while (text < end && *text != '\0') {
                ++text;
            }
            if (text + 1 < end) {
                const char* cls_start = text + 1;
                const char* cls_end = cls_start;
                while (cls_end < end && *cls_end != '\0') {
                    ++cls_end;
                }
                result = sanitize_utf8(std::string_view(cls_start, static_cast<std::size_t>(cls_end - cls_start)));
            }
        }
        XFree(data);
    }
    return result;
}

std::string x11_window_id(Window window) {
    std::ostringstream stream;
    stream << "0x" << std::hex << static_cast<unsigned long>(window);
    return stream.str();
}

std::optional<TargetChildWindow> describe_child_window(Display* display, Window window, Window parent) {
    XWindowAttributes attributes{};
    if (XGetWindowAttributes(display, window, &attributes) == 0) {
        return std::nullopt;
    }
    if (attributes.width <= 0 || attributes.height <= 0) {
        return std::nullopt;
    }

    Window root = DefaultRootWindow(display);
    Window child = None;
    int root_x = 0;
    int root_y = 0;
    XTranslateCoordinates(display, window, root, 0, 0, &root_x, &root_y, &child);

    return TargetChildWindow{
        .id = x11_window_id(window),
        .parent_id = x11_window_id(parent),
        .title = get_window_title(display, window),
        .class_name = get_window_class(display, window),
        .x = root_x,
        .y = root_y,
        .width = attributes.width,
        .height = attributes.height,
    };
}

std::optional<TargetWindow> describe_window(Display* display, Window window) {
    XWindowAttributes attributes{};
    if (XGetWindowAttributes(display, window, &attributes) == 0) {
        return std::nullopt;
    }
    if (attributes.width <= 0 || attributes.height <= 0) {
        return std::nullopt;
    }

    Window root = DefaultRootWindow(display);
    Window child = None;
    int root_x = 0;
    int root_y = 0;
    XTranslateCoordinates(display, window, root, 0, 0, &root_x, &root_y, &child);

    return TargetWindow{
        .id = x11_window_id(window),
        .title = get_window_title(display, window),
        .pid = get_window_pid(display, window),
        .x = root_x,
        .y = root_y,
        .width = attributes.width,
        .height = attributes.height,
    };
}

// Iterative bounded BFS prevents stack overflow and unbounded X11 round-trips
// on deeply nested or maliciously wide X11 window trees.
void collect_windows(Display* display, Window root, std::vector<std::pair<Window, Window>>& windows) {
    constexpr std::size_t kMaxWindows = 4096;
    constexpr int kMaxDepth = 32;
    std::queue<std::pair<Window, int>> pending;
    pending.emplace(root, 0);

    while (!pending.empty() && windows.size() < kMaxWindows) {
        const auto [current, depth] = pending.front();
        pending.pop();
        if (depth >= kMaxDepth) {
            continue;
        }
        Window queried_root = None;
        Window parent = None;
        Window* children = nullptr;
        unsigned int child_count = 0;
        if (XQueryTree(display, current, &queried_root, &parent, &children, &child_count) == 0) {
            continue;
        }
        for (unsigned int index = 0; index < child_count && windows.size() < kMaxWindows; ++index) {
            windows.emplace_back(children[index], current);
            if (depth + 1 < kMaxDepth) {
                pending.emplace(children[index], depth + 1);
            }
        }
        if (children != nullptr) {
            XFree(children);
        }
    }
}

std::vector<TargetChildWindow> enumerate_child_windows(Display* display, Window parent) {
    ScopedX11ErrorGuard guard;
    std::vector<std::pair<Window, Window>> windows;
    collect_windows(display, parent, windows);

    std::vector<TargetChildWindow> children;
    for (const auto [window, immediate_parent] : windows) {
        const auto child = describe_child_window(display, window, immediate_parent);
        if (child) {
            children.push_back(*child);
        }
    }
    return children;
}

std::vector<TargetWindow> enumerate_windows(Display* display, const TargetQuery& filter) {
    ScopedX11ErrorGuard guard;
    std::vector<TargetWindow> matches;
    if (!filter.window_id.empty()) {
        const auto window_id = parse_x11_window_id(filter.window_id);
        if (!window_id) {
            return matches;
        }
        const auto window = describe_window(display, static_cast<Window>(*window_id));
        if (window && query_matches(filter, *window)) {
            matches.push_back(*window);
        }
        return matches;
    }

    std::vector<std::pair<Window, Window>> windows;
    collect_windows(display, DefaultRootWindow(display), windows);
    for (const auto [window, _] : windows) {
        const auto description = describe_window(display, window);
        if (description && query_matches(filter, *description)) {
            matches.push_back(*description);
        }
    }
    return matches;
}

#endif
#endif

}

bool has_target_selector(const TargetQuery& query) {
    return !query.title.empty() || query.pid != 0 || !query.window_id.empty();
}

bool target_window_available() {
#ifdef _WIN32
    return true;
#elif defined(__APPLE__)
    CFArrayRef windows = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (windows == nullptr) {
        return false;
    }
    CFRelease(windows);
    return true;
#else
#ifdef KISEKI_HAS_X11
    const char* display_name = std::getenv("DISPLAY");
    if (display_name == nullptr || display_name[0] == '\0') {
        return false;
    }
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return false;
    }
    XCloseDisplay(display);
    return true;
#else
    return false;
#endif
#endif
}

ListResult list_windows(const TargetQuery& filter) {
#ifdef _WIN32
    return ok_list(enumerate_windows(filter));
#elif defined(__APPLE__)
    return ok_list(enumerate_windows(filter));
#else
#ifdef KISEKI_HAS_X11
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail_list("XOpenDisplay failed; DISPLAY is not available");
    }

    if (!filter.window_id.empty() && !parse_x11_window_id(filter.window_id)) {
        XCloseDisplay(display);
        return fail_list("invalid target window id");
    }

    auto matches = enumerate_windows(display, filter);
    XCloseDisplay(display);
    return ok_list(std::move(matches));
#else
    return fail_list("Linux X11 target window support was not compiled in");
#endif
#endif
}

ResolveResult resolve_window(const TargetQuery& query) {
    if (!has_target_selector(query)) {
        return fail("target selector required: use --target-title, --target-pid, or --target-window-id");
    }

    auto result = list_windows(query);
    if (!result.ok) {
        return fail(result.error);
    }
    return single_match_or_error(result.windows);
}

InspectResult inspect_window(const TargetQuery& query) {
    const auto resolved = resolve_window(query);
    if (!resolved.ok) {
        return fail_inspect(resolved.error);
    }

#ifdef _WIN32
    const auto value = parse_window_id(resolved.window.id);
    if (!value) {
        return fail_inspect("resolved target window id is invalid");
    }
    HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(*value));
    if (!IsWindow(hwnd)) {
        return fail_inspect("resolved target window is no longer valid");
    }
    return ok_inspect(resolved.window, enumerate_child_windows(hwnd));
#elif defined(__APPLE__)
    const auto value = parse_cg_window_id(resolved.window.id);
    if (!value) {
        return fail_inspect("resolved target window id is invalid");
    }
    return ok_inspect(resolved.window, {});
#else
#ifdef KISEKI_HAS_X11
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail_inspect("XOpenDisplay failed; DISPLAY is not available");
    }
    const auto value = parse_x11_window_id(resolved.window.id);
    if (!value) {
        XCloseDisplay(display);
        return fail_inspect("resolved target window id is invalid");
    }
    auto children = enumerate_child_windows(display, static_cast<Window>(*value));
    XCloseDisplay(display);
    return ok_inspect(resolved.window, std::move(children));
#else
    return fail_inspect("Linux X11 target inspection support was not compiled in");
#endif
#endif
}

}

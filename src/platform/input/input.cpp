#include "platform/input/input.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <limits>
#include <memory>
#include <tuple>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "platform/input/driver_model.hpp"
#include "platform/input/sequence_support.hpp"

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
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <dlfcn.h>
#include <cstdlib>
#endif
#endif

namespace kiseki::platform::input {
#ifdef __APPLE__
double mac_double_click_interval();
#endif

namespace {

OperationResult ok(std::string message) {
    return OperationResult{
        .ok = true,
        .code = 0,
        .message = std::move(message),
        .error = "",
    };
}

OperationResult fail(std::string error) {
    return OperationResult{
        .ok = false,
        .code = 2,
        .message = "",
        .error = std::move(error),
    };
}

std::string lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::vector<std::string> split_keys(std::string_view keys) {
    std::vector<std::string> result;
    std::string current;
    for (char c : keys) {
        if (c == '+') {
            if (!current.empty()) {
                result.push_back(lower_copy(current));
                current.clear();
            }
        } else if (!std::isspace(static_cast<unsigned char>(c))) {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        result.push_back(lower_copy(current));
    }
    return result;
}

bool supported_mouse_click(const std::string& click) {
    return click == "none" || click == "left" || click == "right" || click == "middle" || click == "left-down" ||
           click == "left-up" || click == "right-down" || click == "right-up" || click == "middle-down" ||
           click == "middle-up" || click == "x1" || click == "x2" || click == "x1-down" || click == "x1-up" ||
           click == "x2-down" || click == "x2-up";
}

OperationResult validate_drag_timing(const std::vector<MousePoint> &points, int step_delay_ms, int start_hold_ms,
                                     int end_hold_ms) {
    if (points.size() < 2)
        return fail("mouse drag requires at least two points");
    if (step_delay_ms < 0 || start_hold_ms < 0 || end_hold_ms < 0)
        return fail("mouse drag delays must be non-negative");
    const bool timed = points.front().time_ms >= 0;
    std::int64_t previous = -1;
    for (const auto &point : points) {
        if (point.time_ms < -1 || (point.time_ms >= 0) != timed || (timed && point.time_ms < previous))
            return fail("drag timestamps must be present for every point and non-decreasing");
        previous = point.time_ms;
    }
    if (timed && points.front().time_ms != 0)
        return fail("first drag timestamp must be 0");
    const auto horizon = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::time_point::max() - std::chrono::steady_clock::now())
                             .count() -
                         static_cast<std::int64_t>(start_hold_ms) - end_hold_ms;
    if ((timed && points.back().time_ms > horizon) ||
        (!timed && step_delay_ms > 0 && points.size() > static_cast<std::uint64_t>(horizon / step_delay_ms)))
        return fail("drag duration exceeds monotonic clock range");
    return ok("");
}

bool supported_backend(const std::string& backend) {
    return backend == "auto" || backend == "driver" || backend == "system";
}

bool combo_contains_system_hotkey(const std::vector<std::string>& keys) {
    return std::find(keys.begin(), keys.end(), "win") != keys.end() ||
           std::find(keys.begin(), keys.end(), "super") != keys.end() ||
           std::find(keys.begin(), keys.end(), "meta") != keys.end();
}

// Input this process is currently holding (acquired key/button tokens). Declared before the
// Windows driver self-test so its held-input guard can see them.
thread_local std::set<std::string> owned_keys;
thread_local std::set<std::string> owned_buttons;

#ifdef _WIN32

using IbSendInitFn = unsigned long(__stdcall *)(unsigned long, unsigned long, void *);
using IbSendDestroyFn = void(__stdcall *)();
using IbSendInputFn = UINT(WINAPI *)(UINT, LPINPUT, int);

std::filesystem::path executable_adjacent_dll(const wchar_t* filename) {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return {};
        }
        if (length < buffer.size() - 1) {
            buffer.resize(length);
            break;
        }
        if (buffer.size() >= 32768) {
            return {};
        }
        buffer.resize(buffer.size() * 2);
    }
    return std::filesystem::path{buffer}.parent_path() / filename;
}

// Loads IbInputSimulator.dll strictly from the executable's own directory and routes
// every event through API 1 (IbSendInput), which accepts full INPUT arrays. This reaches
// the same per-driver translation the system backend's INPUT construction feeds, so
// HWHEEL, X buttons, extended keys, and batched combos go through one path.
class IbInputSimulator {
public:
    IbInputSimulator() {
        // Strictly load IbInputSimulator.dll from the executable's own directory
        // using safe search flags to prevent CWD / PATH DLL search-order hijacking.
        const auto dll_path = executable_adjacent_dll(L"IbInputSimulator.dll");
        if (dll_path.empty()) {
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(dll_path, ec)) {
            return;
        }
        dll_ = LoadLibraryExW(
            dll_path.c_str(),
            nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dll_ == nullptr) {
            load_error_ = "IbInputSimulator.dll is not next to the executable";
            return;
        }
        init_ = reinterpret_cast<IbSendInitFn>(GetProcAddress(dll_, "IbSendInit"));
        destroy_ = reinterpret_cast<IbSendDestroyFn>(GetProcAddress(dll_, "IbSendDestroy"));
        send_input_ = reinterpret_cast<IbSendInputFn>(GetProcAddress(dll_, "IbSendInput"));
        if (!(init_ && destroy_ && send_input_)) {
            FreeLibrary(dll_);
            dll_ = nullptr;
            init_ = nullptr;
            destroy_ = nullptr;
            send_input_ = nullptr;
            load_error_ = "IbInputSimulator.dll is missing expected exports";
        }
    }

    IbInputSimulator(const IbInputSimulator&) = delete;
    IbInputSimulator& operator=(const IbInputSimulator&) = delete;
    IbInputSimulator(IbInputSimulator&&) = delete;
    IbInputSimulator& operator=(IbInputSimulator&&) = delete;

    ~IbInputSimulator() {
        std::lock_guard<std::mutex> lock{mutex_};
        if (initialized_ && destroy_ != nullptr) {
            destroy_();
            initialized_ = false;
        }
        if (dll_ != nullptr) {
            FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

    bool loaded() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return dll_ != nullptr;
    }
    const std::string &load_error() const { return load_error_; }

    // Initializes a specific IbInputSimulator Send::SendType. DD takes a DLL path (wide
    // string); MouClassInputInjection takes a process id passed by value.
    int init(driver::Type type, const std::string &argument) {
        std::lock_guard<std::mutex> lock{mutex_};
        if (initialized_ && destroy_ != nullptr) {
            destroy_();
        }
        initialized_ = false;
        if (init_ == nullptr) {
            return -1;
        }
        void *arg = nullptr;
        std::wstring wide_argument;
        if (type == driver::Type::dd && !argument.empty()) {
            const int needed = MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, argument.data(), static_cast<int>(argument.size()), nullptr, 0);
            if (needed <= 0) {
                return -1;
            }
            wide_argument.resize(static_cast<std::size_t>(needed));
            MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, argument.data(), static_cast<int>(argument.size()), wide_argument.data(), needed);
            arg = wide_argument.data();
        } else if (type == driver::Type::mouclass && !argument.empty()) {
            try {
                std::size_t consumed = 0;
                const auto pid = std::stoull(argument, &consumed, 10);
                if (consumed != argument.size()) {
                    return -1;
                }
                arg = reinterpret_cast<void *>(static_cast<std::uintptr_t>(pid));
            } catch (...) {
                return -1;
            }
        }
        const int code = static_cast<int>(init_(driver::ib_send_type(type), 0, arg));
        initialized_ = code == 0;
        return code;
    }

    void destroy() {
        std::lock_guard<std::mutex> lock{mutex_};
        if (initialized_ && destroy_ != nullptr)
            destroy_();
        initialized_ = false;
    }

    bool initialized() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return initialized_;
    }

    bool send(const INPUT *inputs, UINT count) const {
        std::lock_guard<std::mutex> lock{mutex_};
        return initialized_ && send_input_ != nullptr &&
               send_input_(count, const_cast<LPINPUT>(inputs), sizeof(INPUT)) == count;
    }

private:
    mutable std::mutex mutex_;
    HMODULE dll_ = nullptr;
    IbSendInitFn init_ = nullptr;
    IbSendDestroyFn destroy_ = nullptr;
    IbSendInputFn send_input_ = nullptr;
    bool initialized_ = false;
    std::string load_error_;
};

unsigned short virtual_key_for_name(const std::string& key) {
    const std::string name = lower_copy(key);
    if (name.size() == 1) {
        const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            return static_cast<unsigned short>(c);
        }
    }
    if (name == "enter" || name == "return") return VK_RETURN;
    if (name == "esc" || name == "escape") return VK_ESCAPE;
    if (name == "space") return VK_SPACE;
    if (name == "tab") return VK_TAB;
    if (name == "backspace") return VK_BACK;
    if (name == "shift" || name == "lshift")
        return VK_LSHIFT;
    if (name == "rshift")
        return VK_RSHIFT;
    if (name == "ctrl" || name == "control" || name == "lctrl")
        return VK_LCONTROL;
    if (name == "rctrl")
        return VK_RCONTROL;
    if (name == "alt" || name == "option" || name == "lalt")
        return VK_LMENU;
    if (name == "ralt" || name == "altgr")
        return VK_RMENU;
    if (name == "win" || name == "super" || name == "meta") return VK_LWIN;
    if (name == "left") return VK_LEFT;
    if (name == "right") return VK_RIGHT;
    if (name == "up") return VK_UP;
    if (name == "down") return VK_DOWN;
    if (name == "rwin" || name == "rmeta")
        return VK_RWIN;
    if (name == "delete" || name == "del" || name == "forward-delete")
        return VK_DELETE;
    if (name == "home")
        return VK_HOME;
    if (name == "end")
        return VK_END;
    if (name == "pageup" || name == "pgup")
        return VK_PRIOR;
    if (name == "pagedown" || name == "pgdn")
        return VK_NEXT;
    if (name == "insert" || name == "ins")
        return VK_INSERT;
    if (name == "capslock")
        return VK_CAPITAL;
    if (name == "numlock")
        return VK_NUMLOCK;
    if (name == "scrolllock")
        return VK_SCROLL;
    if (name == "pause")
        return VK_PAUSE;
    if (name == "printscreen")
        return VK_SNAPSHOT;
    if (name == "menu" || name == "apps")
        return VK_APPS;
    if (name == "minus" || name == "-")
        return VK_OEM_MINUS;
    if (name == "equal" || name == "=")
        return VK_OEM_PLUS;
    if (name == "leftbracket" || name == "[")
        return VK_OEM_4;
    if (name == "rightbracket" || name == "]")
        return VK_OEM_6;
    if (name == "semicolon" || name == ";")
        return VK_OEM_1;
    if (name == "quote" || name == "'")
        return VK_OEM_7;
    if (name == "backslash" || name == "\\")
        return VK_OEM_5;
    if (name == "comma" || name == ",")
        return VK_OEM_COMMA;
    if (name == "period" || name == ".")
        return VK_OEM_PERIOD;
    if (name == "slash" || name == "/")
        return VK_OEM_2;
    if (name == "grave" || name == "`")
        return VK_OEM_3;
    if (name == "numpad-enter")
        return VK_RETURN;
    if (name == "numpad-add")
        return VK_ADD;
    if (name == "numpad-subtract")
        return VK_SUBTRACT;
    if (name == "numpad-multiply")
        return VK_MULTIPLY;
    if (name == "numpad-divide")
        return VK_DIVIDE;
    if (name == "numpad-decimal")
        return VK_DECIMAL;
    if (name.size() == 7 && name.starts_with("numpad") && std::isdigit(static_cast<unsigned char>(name[6])))
        return VK_NUMPAD0 + name[6] - '0';
    if (name.size() >= 2 && name.size() <= 3 && name[0] == 'f') {
        if (!std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c); }))
            return 0;
        const int number = std::atoi(name.c_str() + 1);
        if (number >= 1 && number <= 24) {
            return static_cast<unsigned short>(VK_F1 + number - 1);
        }
    }
    return 0;
}

bool extended_virtual_key(unsigned short vk) {
    // Some layouts return the base scan even for MAPVK_VK_TO_VSC_EX. These
    // physical keys retain their E0 identity independently of the active layout.
    switch (vk) {
    case VK_RCONTROL:
    case VK_RMENU:
    case VK_INSERT:
    case VK_DELETE:
    case VK_HOME:
    case VK_END:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_NUMLOCK:
    case VK_SNAPSHOT:
    case VK_DIVIDE:
    case VK_LWIN:
    case VK_RWIN:
    case VK_APPS:
        return true;
    default:
        return false;
    }
}

bool send_key_event(unsigned short vk, bool down) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    const DWORD thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const UINT scan = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, GetKeyboardLayout(thread));
    input.ki.wScan = static_cast<WORD>(scan & 0xff);
    input.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) |
                       (((scan & 0xff00) == 0xe000 || extended_virtual_key(vk)) ? KEYEVENTF_EXTENDEDKEY : 0);
    return SendInput(1, &input, sizeof(INPUT)) == 1;
}

std::wstring utf8_to_utf16(const std::string& text) {
    if (text.empty()) {
        return {};
    }

    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    unsigned int code_page = CP_UTF8;
    unsigned long flags = MB_ERR_INVALID_CHARS;
    if (size == 0) {
        code_page = CP_ACP;
        flags = 0;
        size = MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), nullptr, 0);
    }
    if (size == 0) {
        return {};
    }

    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(code_page, flags, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

bool send_unicode_code_unit(wchar_t c) {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wScan = static_cast<WORD>(c);
    inputs[0].ki.dwFlags = KEYEVENTF_UNICODE;
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    const UINT sent = SendInput(2, inputs, sizeof(INPUT));
    if (sent == 1) {
        // The key-down was inserted but the pair was only partially accepted.
        if (SendInput(1, &inputs[1], sizeof(INPUT)) != 1)
            return false;
    }
    return sent == 2;
}

int normalized_absolute_coordinate(int value, int origin, int size) {
    if (size <= 1) {
        return 0;
    }
    const int clamped = std::clamp(value, origin, origin + size - 1);
    const long long relative = static_cast<long long>(clamped - origin) * 65535LL;
    return static_cast<int>(relative / static_cast<long long>(size - 1));
}

std::pair<int, int> normalized_absolute_position(int x, int y) {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return {
        normalized_absolute_coordinate(x, left, width),
        normalized_absolute_coordinate(y, top, height),
    };
}

unsigned int ib_mouse_button_for_click(const std::string& click) {
    if (click == "left") return 0x06;
    if (click == "right") return 0x18;
    if (click == "middle") return 0x60;
    if (click == "left-down") return 0x02;
    if (click == "left-up") return 0x04;
    if (click == "right-down") return 0x08;
    if (click == "right-up") return 0x10;
    if (click == "middle-down") return 0x20;
    if (click == "middle-up") return 0x40;
    return 0;
}

DWORD sendinput_mouse_flags_for_click(const std::string& click) {
    if (click == "left") return MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_LEFTUP;
    if (click == "right") return MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_RIGHTUP;
    if (click == "middle") return MOUSEEVENTF_MIDDLEDOWN | MOUSEEVENTF_MIDDLEUP;
    if (click == "left-down") return MOUSEEVENTF_LEFTDOWN;
    if (click == "left-up") return MOUSEEVENTF_LEFTUP;
    if (click == "right-down") return MOUSEEVENTF_RIGHTDOWN;
    if (click == "right-up") return MOUSEEVENTF_RIGHTUP;
    if (click == "middle-down") return MOUSEEVENTF_MIDDLEDOWN;
    if (click == "middle-up") return MOUSEEVENTF_MIDDLEUP;
    return 0;
}

std::optional<HWND> hwnd_from_id(const std::string& id) {
    try {
        std::size_t consumed = 0;
        const auto value = std::stoull(id, &consumed, 0);
        if (consumed != id.size()) {
            return std::nullopt;
        }
        return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(value));
    } catch (...) {
        return std::nullopt;
    }
}

std::string class_name_lower(HWND hwnd) {
    wchar_t buffer[256]{};
    const int copied = GetClassNameW(hwnd, buffer, static_cast<int>(sizeof(buffer) / sizeof(buffer[0])));
    std::string name;
    name.reserve(static_cast<std::size_t>(copied > 0 ? copied : 0));
    for (int index = 0; index < copied; ++index) {
        const wchar_t c = buffer[index];
        name.push_back(c < 128 ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '?');
    }
    return name;
}

bool is_text_input_class(HWND hwnd) {
    const std::string name = class_name_lower(hwnd);
    return name.find("edit") != std::string::npos ||
           name.find("richedit") != std::string::npos ||
           name.find("textbox") != std::string::npos;
}

struct TextChildSearch {
    HWND result = nullptr;
};

BOOL CALLBACK enum_text_child_proc(HWND hwnd, LPARAM lparam) {
    auto* search = reinterpret_cast<TextChildSearch*>(lparam);
    if (IsWindowVisible(hwnd) && is_text_input_class(hwnd)) {
        search->result = hwnd;
        return FALSE;
    }
    return TRUE;
}

HWND first_text_child(HWND hwnd) {
    TextChildSearch search;
    EnumChildWindows(hwnd, enum_text_child_proc, reinterpret_cast<LPARAM>(&search));
    return search.result;
}

HWND keyboard_message_target(HWND hwnd) {
    DWORD pid = 0;
    const DWORD thread_id = GetWindowThreadProcessId(hwnd, &pid);
    if (thread_id != 0) {
        GUITHREADINFO info{};
        info.cbSize = sizeof(info);
        if (GetGUIThreadInfo(thread_id, &info) != 0 &&
            info.hwndFocus != nullptr &&
            (info.hwndFocus == hwnd || IsChild(hwnd, info.hwndFocus))) {
            return info.hwndFocus;
        }
    }

    if (HWND child = first_text_child(hwnd); child != nullptr) {
        return child;
    }
    return hwnd;
}

LPARAM key_lparam(unsigned short vk, bool release, bool numpad_enter = false) {
    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LPARAM lparam = 1 | (static_cast<LPARAM>(scan & 0xff) << 16);
    if ((scan & 0xff00) == 0xe000 || extended_virtual_key(vk) || numpad_enter)
        lparam |= 1LL << 24;
    if (release) {
        lparam |= (1LL << 30) | (1LL << 31);
    }
    return lparam;
}

OperationResult with_resolved_hwnd(const kiseki::platform::target::TargetQuery& query, const auto& callback,
                                   bool bound = false) {
    if (bound) {
        const auto hwnd = hwnd_from_id(query.window_id);
        if (!hwnd || !IsWindow(*hwnd))
            return fail("bound input window is no longer valid");
        // A window can become hidden during a drag and still needs its up.
        return callback(*hwnd);
    }
    const auto resolved = kiseki::platform::target::resolve_window(query);
    if (!resolved.ok) {
        return fail(resolved.error);
    }

    const auto hwnd = hwnd_from_id(resolved.window.id);
    if (!hwnd || !IsWindow(*hwnd)) {
        return fail("resolved target window is no longer valid");
    }
    return callback(*hwnd);
}

HWND mouse_message_target(HWND hwnd, POINT& point) {
    HWND child = ChildWindowFromPointEx(hwnd, point, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
    if (child == nullptr || child == hwnd) {
        return hwnd;
    }

    MapWindowPoints(hwnd, child, &point, 1);
    return child;
}

LPARAM mouse_lparam(const POINT& point) {
    return MAKELPARAM(static_cast<WORD>(point.x), static_cast<WORD>(point.y));
}

POINT map_parent_point_to_receiver(HWND parent, HWND receiver, const MousePoint& source) {
    POINT point{source.x, source.y};
    if (receiver != parent) {
        MapWindowPoints(parent, receiver, &point, 1);
    }
    return point;
}

#elif defined(__APPLE__)

CGPoint current_mouse_location();

// Quartz updates its state asynchronously. Keep submitted state authoritative
// until this source's own event counter confirms that WindowServer caught up.
// A private counter avoids treating unrelated physical input as our receipt.
class MacInputState {
  public:
    MacInputState() : source(CGEventSourceCreate(kCGEventSourceStatePrivate)) {
        if (source) {
            source_id = CGEventSourceGetSourceStateID(source);
            submitted = CGEventSourceCounterForEventType(source_id, kCGAnyInputEventType);
        }
    }
    ~MacInputState() {
        synchronize();
        if (source)
            CFRelease(source);
    }
    bool ready() const { return source != nullptr; }
    bool reconcile() {
        if (!source || CGEventSourceCounterForEventType(source_id, kCGAnyInputEventType) != submitted)
            return false;
        keys.clear();
        buttons.clear();
        position.reset();
        return true;
    }
    OperationResult synchronize() {
        if (!source)
            return ok("");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!reconcile()) {
            if (!AXIsProcessTrusted())
                return fail("macOS Accessibility permission was lost while input events were pending");
            if (input_cancelled())
                return fail("input cancelled while waiting for macOS WindowServer synchronization");
            if (std::chrono::steady_clock::now() >= deadline)
                return fail("timed out waiting for macOS WindowServer to acknowledge submitted input events");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return ok("");
    }
    void post(CGEventRef event) {
        CGEventSetSource(event, source);
        CGEventPost(kCGHIDEventTap, event);
        ++submitted;
    }
    std::optional<bool> key_state(CGKeyCode code) {
        reconcile();
        const auto found = keys.find(code);
        return found == keys.end() ? std::nullopt : std::optional<bool>{found->second};
    }
    std::optional<bool> button_state(CGMouseButton button) {
        reconcile();
        const auto found = buttons.find(button);
        return found == buttons.end() ? std::nullopt : std::optional<bool>{found->second};
    }
    CGPoint mouse_position() {
        reconcile();
        return position ? *position : current_mouse_location();
    }
    void key_posted(CGKeyCode code, bool down) { keys[code] = down; }
    void button_posted(CGMouseButton button, bool down, CGPoint point) {
        buttons[button] = down;
        position = point;
    }
    void moved(CGPoint point) { position = point; }

  private:
    CGEventSourceRef source = nullptr;
    CGEventSourceStateID source_id = kCGEventSourceStatePrivate;
    std::uint32_t submitted = 0;
    std::map<CGKeyCode, bool> keys;
    std::map<CGMouseButton, bool> buttons;
    std::optional<CGPoint> position;
};
thread_local std::unique_ptr<MacInputState> mac_input_state;
MacInputState &mac_state() {
    if (!mac_input_state)
        mac_input_state = std::make_unique<MacInputState>();
    return *mac_input_state;
}

struct MacKey {
    CGKeyCode code = 0;
    CGEventFlags modifier_flag = 0;
    bool modifier = false;
};

std::optional<MacKey> mac_key_for_name(const std::string& key) {
    const std::string name = lower_copy(key);
    if (name.size() == 1) {
        switch (name[0]) {
            case 'a': return MacKey{0};
            case 's': return MacKey{1};
            case 'd': return MacKey{2};
            case 'f': return MacKey{3};
            case 'h': return MacKey{4};
            case 'g': return MacKey{5};
            case 'z': return MacKey{6};
            case 'x': return MacKey{7};
            case 'c': return MacKey{8};
            case 'v': return MacKey{9};
            case 'b': return MacKey{11};
            case 'q': return MacKey{12};
            case 'w': return MacKey{13};
            case 'e': return MacKey{14};
            case 'r': return MacKey{15};
            case 'y': return MacKey{16};
            case 't': return MacKey{17};
            case '1': return MacKey{18};
            case '2': return MacKey{19};
            case '3': return MacKey{20};
            case '4': return MacKey{21};
            case '6': return MacKey{22};
            case '5': return MacKey{23};
            case '9': return MacKey{25};
            case '7': return MacKey{26};
            case '8': return MacKey{28};
            case '0': return MacKey{29};
            case 'o': return MacKey{31};
            case 'u': return MacKey{32};
            case 'i': return MacKey{34};
            case 'p': return MacKey{35};
            case 'l': return MacKey{37};
            case 'j': return MacKey{38};
            case 'k': return MacKey{40};
            case 'n': return MacKey{45};
            case 'm': return MacKey{46};
            default: break;
        }
    }

    if (name == "enter" || name == "return") return MacKey{36};
    if (name == "esc" || name == "escape") return MacKey{53};
    if (name == "space") return MacKey{49};
    if (name == "tab") return MacKey{48};
    if (name == "backspace" || name == "delete") return MacKey{51};
    if (name == "forward-delete" || name == "del") return MacKey{117};
    if (name == "left") return MacKey{123};
    if (name == "right") return MacKey{124};
    if (name == "down") return MacKey{125};
    if (name == "up") return MacKey{126};
    if (name == "home") return MacKey{115};
    if (name == "end") return MacKey{119};
    if (name == "pageup") return MacKey{116};
    if (name == "pagedown") return MacKey{121};
    if (name == "minus") return MacKey{27};
    if (name == "equal") return MacKey{24};
    if (name == "leftbracket") return MacKey{33};
    if (name == "rightbracket") return MacKey{30};
    if (name == "semicolon") return MacKey{41};
    if (name == "quote") return MacKey{39};
    if (name == "backslash") return MacKey{42};
    if (name == "comma") return MacKey{43};
    if (name == "period") return MacKey{47};
    if (name == "slash") return MacKey{44};
    if (name == "grave") return MacKey{50};
    if (name == "shift" || name == "lshift")
        return MacKey{56, kCGEventFlagMaskShift, true};
    if (name == "rshift")
        return MacKey{60, kCGEventFlagMaskShift, true};
    if (name == "ctrl" || name == "control" || name == "lctrl")
        return MacKey{59, kCGEventFlagMaskControl, true};
    if (name == "rctrl")
        return MacKey{62, kCGEventFlagMaskControl, true};
    if (name == "alt" || name == "option" || name == "lalt")
        return MacKey{58, kCGEventFlagMaskAlternate, true};
    if (name == "ralt" || name == "altgr" || name == "roption")
        return MacKey{61, kCGEventFlagMaskAlternate, true};
    if (name == "rwin" || name == "rmeta" || name == "rcmd")
        return MacKey{54, kCGEventFlagMaskCommand, true};
    if (name == "capslock")
        return MacKey{57, kCGEventFlagMaskAlphaShift, true};
    if (name == "numpad-enter")
        return MacKey{76};
    if (name == "numpad-add")
        return MacKey{69};
    if (name == "numpad-subtract")
        return MacKey{78};
    if (name == "numpad-multiply")
        return MacKey{67};
    if (name == "numpad-divide")
        return MacKey{75};
    if (name == "numpad-decimal")
        return MacKey{65};
    if (name.size() == 7 && name.starts_with("numpad") && std::isdigit(static_cast<unsigned char>(name[6]))) {
        static constexpr CGKeyCode codes[]{82, 83, 84, 85, 86, 87, 88, 89, 91, 92};
        return MacKey{codes[name[6] - '0']};
    }
    if (name == "cmd" || name == "command" || name == "win" || name == "super" || name == "meta") {
        return MacKey{55, kCGEventFlagMaskCommand, true};
    }
    if (name.size() >= 2 && name.size() <= 3 && name[0] == 'f') {
        if (!std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c); }))
            return std::nullopt;
        const int number = std::atoi(name.c_str() + 1);
        if (number >= 1 && number <= 20) {
            static constexpr CGKeyCode function_keys[] = {
                122, 120, 99, 118, 96, 97, 98, 100, 101, 109,
                103, 111, 105, 107, 113, 106, 64, 79, 80, 90,
            };
            return MacKey{function_keys[number - 1]};
        }
    }
    return std::nullopt;
}

bool post_mac_key_event(const MacKey& key, bool down, CGEventFlags flags) {
    CGEventRef event = CGEventCreateKeyboardEvent(nullptr, key.code, down);
    if (event == nullptr) {
        return false;
    }
    CGEventSetFlags(event, flags);
    mac_state().post(event);
    mac_state().key_posted(key.code, down);
    CFRelease(event);
    return true;
}

OperationResult require_mac_accessibility() {
    if (AXIsProcessTrusted()) {
        return ok("accessibility trusted");
    }

    const void* keys[] = {kAXTrustedCheckOptionPrompt};
    const void* values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(
        kCFAllocatorDefault,
        keys,
        values,
        1,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    const bool trusted = options != nullptr && AXIsProcessTrustedWithOptions(options);
    if (options != nullptr) {
        CFRelease(options);
    }
    return trusted ? ok("accessibility trusted")
                   : fail("macOS Accessibility permission is required for global input; approve the prompt in System Settings and rerun");
}

OperationResult send_text_with_cgevent(const std::string& text) {
    const auto trust = require_mac_accessibility();
    if (!trust.ok) {
        return trust;
    }
    if (!mac_state().ready())
        return fail("CGEventSourceCreate failed");

    CFStringRef value = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(text.data()),
                                                static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false);
    if (value == nullptr) {
        return fail("failed to decode text");
    }

    const CFIndex length = CFStringGetLength(value);
    std::vector<UniChar> characters(static_cast<std::size_t>(length));
    if (length > 0) {
        CFStringGetCharacters(value, CFRangeMake(0, length), characters.data());
    }
    CFRelease(value);

    // Quartz can truncate payloads beyond 20 UTF-16 units. Keep surrogate pairs in one event.
    constexpr CFIndex chunk_size = 20;
    for (CFIndex offset = 0; offset < length;) {
        auto chunk = static_cast<UniCharCount>(std::min(chunk_size, length - offset));
        if (offset + chunk < length && CFStringIsSurrogateHighCharacter(characters[offset + chunk - 1]))
            --chunk;
        CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
        if (down == nullptr || up == nullptr) {
            if (down != nullptr) CFRelease(down);
            if (up != nullptr) CFRelease(up);
            return fail("CGEventCreateKeyboardEvent text failed");
        }
        CGEventKeyboardSetUnicodeString(down, chunk, characters.data() + offset);
        CGEventKeyboardSetUnicodeString(up, chunk, characters.data() + offset);
        mac_state().post(down);
        mac_state().post(up);
        CFRelease(down);
        CFRelease(up);
        offset += chunk;
        if (!wait_input_ms(1)) return fail("input cancelled");
    }
    return ok("text input sent through macOS CGEvent");
}

CGPoint current_mouse_location() {
    CGEventRef event = CGEventCreate(nullptr);
    if (event == nullptr) {
        return CGPointMake(0.0, 0.0);
    }
    const CGPoint point = CGEventGetLocation(event);
    CFRelease(event);
    return point;
}

OperationResult mac_background_input_unavailable() {
    return fail("macOS target-window background input backend is not implemented; use global input or a target-specific automation backend");
}

#else
#ifdef KISEKI_HAS_X11

using XTestFakeKeyEventFn = int (*)(Display*, unsigned int, Bool, unsigned long);
using XTestFakeRelativeMotionEventFn = int (*)(Display*, int, int, unsigned long);
using XTestFakeButtonEventFn = int (*)(Display*, unsigned int, Bool, unsigned long);

struct XTestApi {
    void* library = nullptr;
    XTestFakeKeyEventFn fake_key = nullptr;
    XTestFakeRelativeMotionEventFn fake_motion = nullptr;
    XTestFakeButtonEventFn fake_button = nullptr;

    XTestApi() {
        library = dlopen("libXtst.so.6", RTLD_LAZY);
        if (library == nullptr) {
            return;
        }
        fake_key = reinterpret_cast<XTestFakeKeyEventFn>(dlsym(library, "XTestFakeKeyEvent"));
        fake_motion = reinterpret_cast<XTestFakeRelativeMotionEventFn>(dlsym(library, "XTestFakeRelativeMotionEvent"));
        fake_button = reinterpret_cast<XTestFakeButtonEventFn>(dlsym(library, "XTestFakeButtonEvent"));
    }

    ~XTestApi() {
        if (library != nullptr) {
            dlclose(library);
        }
    }

    bool available() const {
        return fake_key != nullptr && fake_motion != nullptr && fake_button != nullptr;
    }
};

KeySym keysym_for_name(const std::string& key) {
    const std::string name = lower_copy(key);
    if (name.size() == 1) {
        return XStringToKeysym(name.c_str());
    }
    if (name == "enter" || name == "return") return XK_Return;
    if (name == "esc" || name == "escape") return XK_Escape;
    if (name == "space") return XK_space;
    if (name == "tab") return XK_Tab;
    if (name == "backspace") return XK_BackSpace;
    if (name == "shift") return XK_Shift_L;
    if (name == "ctrl" || name == "control") return XK_Control_L;
    if (name == "alt") return XK_Alt_L;
    if (name == "win" || name == "super" || name == "meta") return XK_Super_L;
    if (name == "left") return XK_Left;
    if (name == "right") return XK_Right;
    if (name == "up") return XK_Up;
    if (name == "down") return XK_Down;
    static const std::map<std::string, KeySym> extra{
        {"lshift", XK_Shift_L},
        {"rshift", XK_Shift_R},
        {"lctrl", XK_Control_L},
        {"rctrl", XK_Control_R},
        {"lalt", XK_Alt_L},
        {"ralt", XK_Alt_R},
        {"option", XK_Alt_L},
        {"altgr", XK_ISO_Level3_Shift},
        {"rwin", XK_Super_R},
        {"rmeta", XK_Super_R},
        {"delete", XK_Delete},
        {"del", XK_Delete},
        {"forward-delete", XK_Delete},
        {"home", XK_Home},
        {"end", XK_End},
        {"pageup", XK_Page_Up},
        {"pagedown", XK_Page_Down},
        {"pgup", XK_Page_Up},
        {"pgdn", XK_Page_Down},
        {"insert", XK_Insert},
        {"capslock", XK_Caps_Lock},
        {"numlock", XK_Num_Lock},
        {"scrolllock", XK_Scroll_Lock},
        {"pause", XK_Pause},
        {"printscreen", XK_Print},
        {"menu", XK_Menu},
        {"minus", XK_minus},
        {"equal", XK_equal},
        {"leftbracket", XK_bracketleft},
        {"rightbracket", XK_bracketright},
        {"semicolon", XK_semicolon},
        {"quote", XK_apostrophe},
        {"backslash", XK_backslash},
        {"comma", XK_comma},
        {"period", XK_period},
        {"slash", XK_slash},
        {"grave", XK_grave},
        {"numpad-enter", XK_KP_Enter},
        {"numpad-add", XK_KP_Add},
        {"numpad-subtract", XK_KP_Subtract},
        {"numpad-multiply", XK_KP_Multiply},
        {"numpad-divide", XK_KP_Divide},
        {"numpad-decimal", XK_KP_Decimal},
    };
    if (auto it = extra.find(name); it != extra.end())
        return it->second;
    if (name.size() == 7 && name.starts_with("numpad") && std::isdigit(static_cast<unsigned char>(name[6])))
        return XK_KP_0 + name[6] - '0';
    if (name.size() >= 2 && name.size() <= 3 && name[0] == 'f') {
        if (!std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c); }))
            return NoSymbol;
        const int number = std::atoi(name.c_str() + 1);
        if (number >= 1 && number <= 35) {
            return static_cast<KeySym>(XK_F1 + number - 1);
        }
    }
    return NoSymbol;
}

OperationResult with_display(const auto& callback) {
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail("XOpenDisplay failed; DISPLAY is not available");
    }
    XTestApi xtest;
    if (!xtest.available()) {
        XCloseDisplay(display);
        return fail("libXtst is not available");
    }
    const auto result = callback(display, xtest);
    XSync(display, False);
    XCloseDisplay(display);
    return result;
}

std::mutex& x11_error_mutex() {
    static std::mutex mutex;
    return mutex;
}

int g_input_x11_error_code = 0;

int handle_input_x11_error(Display*, XErrorEvent* event) {
    g_input_x11_error_code = event ? event->error_code : 1;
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

OperationResult with_target_window(const kiseki::platform::target::TargetQuery& query, const auto& callback) {
    const auto resolved = kiseki::platform::target::resolve_window(query);
    if (!resolved.ok) {
        return fail(resolved.error);
    }

    const auto parsed_window = parse_x11_window_id(resolved.window.id);
    if (!parsed_window) {
        return fail("resolved target window id is invalid");
    }

    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        return fail("XOpenDisplay failed; DISPLAY is not available");
    }

    std::lock_guard<std::mutex> error_lock{x11_error_mutex()};
    g_input_x11_error_code = 0;
    auto* previous_handler = XSetErrorHandler(handle_input_x11_error);
    const auto result = callback(display, *parsed_window);
    XSync(display, False);
    const int x11_error = g_input_x11_error_code;
    XSetErrorHandler(previous_handler);
    XCloseDisplay(display);
    if (result.ok && x11_error != 0) {
        return fail("X11 rejected target window operation (error code " + std::to_string(x11_error) + ")");
    }
    return result;
}

OperationResult send_background_key_x11(Display* display, Window window, const std::string& key) {
    const KeySym sym = keysym_for_name(key);
    if (sym == NoSymbol) {
        return fail("unsupported key: " + key);
    }
    const KeyCode keycode = XKeysymToKeycode(display, sym);
    if (keycode == 0) {
        return fail("unsupported keycode: " + key);
    }

    XKeyEvent event{};
    event.display = display;
    event.window = window;
    event.root = DefaultRootWindow(display);
    event.subwindow = None;
    event.time = CurrentTime;
    event.x = 1;
    event.y = 1;
    event.x_root = 1;
    event.y_root = 1;
    event.same_screen = True;
    event.keycode = keycode;
    event.state = 0;

    event.type = KeyPress;
    if (XSendEvent(display, window, True, KeyPressMask, reinterpret_cast<XEvent*>(&event)) == 0) {
        return fail("XSendEvent key press failed");
    }
    event.type = KeyRelease;
    if (XSendEvent(display, window, True, KeyReleaseMask, reinterpret_cast<XEvent*>(&event)) == 0) {
        return fail("XSendEvent key release failed");
    }
    return ok("background key input sent");
}

struct X11TextKey {
    KeySym keysym = NoSymbol;
    bool shift = false;
};

X11TextKey x11_text_key_for_char(unsigned char c) {
    if (c >= 'a' && c <= 'z') return {static_cast<KeySym>(XK_a + (c - 'a')), false};
    if (c >= 'A' && c <= 'Z') return {static_cast<KeySym>(XK_a + (c - 'A')), true};
    if (c >= '0' && c <= '9') return {static_cast<KeySym>(XK_0 + (c - '0')), false};

    switch (c) {
        case '\n':
        case '\r': return {XK_Return, false};
        case '\t': return {XK_Tab, false};
        case ' ': return {XK_space, false};
        case '-': return {XK_minus, false};
        case '_': return {XK_minus, true};
        case '=': return {XK_equal, false};
        case '+': return {XK_equal, true};
        case '[': return {XK_bracketleft, false};
        case '{': return {XK_bracketleft, true};
        case ']': return {XK_bracketright, false};
        case '}': return {XK_bracketright, true};
        case '\\': return {XK_backslash, false};
        case '|': return {XK_backslash, true};
        case ';': return {XK_semicolon, false};
        case ':': return {XK_semicolon, true};
        case '\'': return {XK_apostrophe, false};
        case '"': return {XK_apostrophe, true};
        case ',': return {XK_comma, false};
        case '<': return {XK_comma, true};
        case '.': return {XK_period, false};
        case '>': return {XK_period, true};
        case '/': return {XK_slash, false};
        case '?': return {XK_slash, true};
        case '`': return {XK_grave, false};
        case '~': return {XK_grave, true};
        case '!': return {XK_1, true};
        case '@': return {XK_2, true};
        case '#': return {XK_3, true};
        case '$': return {XK_4, true};
        case '%': return {XK_5, true};
        case '^': return {XK_6, true};
        case '&': return {XK_7, true};
        case '*': return {XK_8, true};
        case '(': return {XK_9, true};
        case ')': return {XK_0, true};
        default: return {};
    }
}

std::string unsupported_x11_text_byte(unsigned char c) {
    std::ostringstream stream;
    stream << "unsupported Linux X11 text byte: 0x" << std::hex << static_cast<int>(c);
    return stream.str();
}

OperationResult send_text_with_xtest(std::string_view text) {
    return with_display([&](Display* display, const XTestApi& xtest) {
        const KeyCode shift = XKeysymToKeycode(display, XK_Shift_L);
        std::vector<std::pair<KeyCode, bool>> sequence;
        sequence.reserve(text.size());
        for (const unsigned char c : text) {
            const X11TextKey key = x11_text_key_for_char(c);
            if (key.keysym == NoSymbol) {
                return fail(unsupported_x11_text_byte(c));
            }
            const KeyCode code = XKeysymToKeycode(display, key.keysym);
            if (code == 0 || (key.shift && shift == 0)) {
                return fail(unsupported_x11_text_byte(c));
            }
            sequence.emplace_back(code, key.shift);
        }
        for (const auto [code, needs_shift] : sequence) {
            if (needs_shift && !xtest.fake_key(display, shift, True, CurrentTime)) {
                return fail("XTest shift press failed");
            }
            const bool down_ok = xtest.fake_key(display, code, True, CurrentTime) != 0;
            const bool up_ok = down_ok && xtest.fake_key(display, code, False, CurrentTime) != 0;
            const bool shift_up_ok = !needs_shift || xtest.fake_key(display, shift, False, CurrentTime) != 0;
            XSync(display, False);
            if (!down_ok || !up_ok || !shift_up_ok) {
                return fail("XTest text key event failed");
            }
            if (!wait_input_ms(1)) return fail("input cancelled");
        }
        return ok("text input sent");
    });
}

bool send_background_key_event_x11(Display* display, Window window, KeyCode keycode, int type, unsigned int state) {
    XKeyEvent event{};
    event.display = display;
    event.window = window;
    event.root = DefaultRootWindow(display);
    event.subwindow = None;
    event.time = CurrentTime;
    event.x = 1;
    event.y = 1;
    event.x_root = 1;
    event.y_root = 1;
    event.same_screen = True;
    event.keycode = keycode;
    event.state = state;
    event.type = type;
    const long mask = type == KeyPress ? KeyPressMask : KeyReleaseMask;
    return XSendEvent(display, window, True, mask, reinterpret_cast<XEvent*>(&event)) != 0;
}

OperationResult send_background_text_key_x11(Display* display, Window window, unsigned char c) {
    const X11TextKey key = x11_text_key_for_char(c);
    if (key.keysym == NoSymbol) {
        return fail(unsupported_x11_text_byte(c));
    }
    const KeyCode keycode = XKeysymToKeycode(display, key.keysym);
    const KeyCode shift = XKeysymToKeycode(display, XK_Shift_L);
    if (keycode == 0 || (key.shift && shift == 0)) {
        return fail(unsupported_x11_text_byte(c));
    }

    if (key.shift && !send_background_key_event_x11(display, window, shift, KeyPress, 0)) {
        return fail("XSendEvent shift press failed");
    }
    const bool down_ok = send_background_key_event_x11(display, window, keycode, KeyPress, key.shift ? ShiftMask : 0);
    const bool up_ok = down_ok && send_background_key_event_x11(display, window, keycode, KeyRelease, key.shift ? ShiftMask : 0);
    const bool shift_up_ok = !key.shift || send_background_key_event_x11(display, window, shift, KeyRelease, ShiftMask);
    if (!down_ok) {
        return fail("XSendEvent key press failed");
    }
    if (!up_ok) {
        return fail("XSendEvent key release failed");
    }
    if (!shift_up_ok) {
        return fail("XSendEvent shift release failed");
    }
    return ok("background key input sent");
}
#endif
#endif

// Native resources stay alive for the invocation so a sequence cannot change driver
// or X11 connection between a down and its matching up.
#ifdef _WIN32
INPUT mouse_input(DWORD flags, int dx = 0, int dy = 0, DWORD data = 0) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = dx;
    input.mi.dy = dy;
    input.mi.mouseData = data;
    input.mi.dwFlags = flags;
    return input;
}
INPUT keyboard_input(unsigned short vk, bool down, bool numpad_enter = false) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    if (numpad_enter) {
        input.ki.wScan = 0x1c;
        input.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | (down ? 0 : KEYEVENTF_KEYUP);
        return input;
    }
    const DWORD thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const UINT scan = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, GetKeyboardLayout(thread));
    input.ki.wScan = static_cast<WORD>(scan & 0xff);
    input.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) |
                       (((scan & 0xff00) == 0xe000 || extended_virtual_key(vk)) ? KEYEVENTF_EXTENDEDKEY : 0);
    return input;
}

// True while Kiseki is holding a mouse button or any key, so the self-test must not run: a
// relative probe during a held `left-down` would turn into a drag. Checks both this process's
// owned state and the live async button state for buttons held by an earlier invocation.
bool managed_input_held() {
    if (!owned_keys.empty() || !owned_buttons.empty())
        return true;
    for (const int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
        if (GetAsyncKeyState(vk) & 0x8000)
            return true;
    return false;
}

POINT read_cursor() {
    POINT point{};
    GetCursorPos(&point);
    return point;
}

// Settles briefly so GetCursorPos reflects the driver's HID report, then returns the cursor.
POINT settle_cursor(int ms = 18) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return read_cursor();
}

bool at_edge(const POINT &p, int cmd_dx, int cmd_dy) {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int right = left + GetSystemMetrics(SM_CXVIRTUALSCREEN) - 1;
    const int bottom = top + GetSystemMetrics(SM_CYVIRTUALSCREEN) - 1;
    const int margin = 16;
    if (cmd_dx > 0 && p.x >= right - margin)
        return true;
    if (cmd_dx < 0 && p.x <= left + margin)
        return true;
    if (cmd_dy > 0 && p.y >= bottom - margin)
        return true;
    if (cmd_dy < 0 && p.y <= top + margin)
        return true;
    return false;
}

// Verifies a driver by sending small, bounded, RELATIVE probes and measuring the observed
// displacement. It never sends an absolute command (vendors such as Razer treat normalized
// absolute coordinates as huge relative deltas and would fling the cursor), caps every step,
// aborts on overshoot, and always returns the pointer to its origin. A low-level mouse hook
// runs alongside only to note driver-level (non-injected) evidence.
class DriverVerifier {
public:
    struct Result {
        driver::Delivery delivery = driver::Delivery::untested;
        bool driver_level = false;
        std::string detail;
    };
    template <typename Send>
    static Result run(const Send &send) {
        Result result;
        if (managed_input_held()) {
            result.delivery = driver::Delivery::deferred;
            result.detail = "a mouse button or key is held; delivery check deferred to avoid a drag";
            return result;
        }
        DriverVerifier test;
        test.start();
        if (!test.ready_) {
            result.detail = "low-level mouse hook failed, error " + std::to_string(test.error_);
            test.stop();
            return result;
        }
        const POINT origin = read_cursor();
        test.arm();
        std::vector<driver::ProbeSample> samples;
        bool flung = false;
        for (const auto &[cmd_dx, cmd_dy] : driver::standard_probes()) {
            const POINT before = read_cursor();
            driver::ProbeSample sample{cmd_dx, cmd_dy, 0, 0, !at_edge(before, cmd_dx, cmd_dy)};
            if (sample.valid) {
                send(mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, cmd_dx, cmd_dy));
                const POINT after = settle_cursor();
                sample.obs_dx = static_cast<int>(after.x - before.x);
                sample.obs_dy = static_cast<int>(after.y - before.y);
                // Hard safety net independent of the classifier: never let a probe fling.
                if (std::abs(sample.obs_dx) > kFlingAbort || std::abs(sample.obs_dy) > kFlingAbort) {
                    samples.push_back(sample);
                    flung = true;
                    break;
                }
            }
            samples.push_back(sample);
        }
        result.driver_level = test.non_injected_ > 0;
        // Bring the pointer back to origin with bounded relative steps, then guarantee it with
        // SetCursorPos. Always restore: the driver may have displaced the cursor even on failure.
        restore_to(send, origin);
        SetCursorPos(origin.x, origin.y);
        test.stop();
        if (flung) {
            result.delivery = driver::Delivery::unfaithful;
            result.detail = "driver flung the pointer on a small relative probe";
            return result;
        }
        const auto verdict = driver::classify_probes(samples);
        result.delivery = verdict.result;
        result.detail = verdict.detail;
        if (driver::usable(verdict.result) && !result.driver_level)
            result.detail += " (warning: no non-injected low-level event was observed)";
        return result;
    }

private:
    static constexpr int kFlingAbort = 48;
    static thread_local DriverVerifier *active_;
    std::thread worker_;
    std::atomic<bool> stopping_{false};
    std::atomic<int> non_injected_{0};
    std::atomic<bool> ready_{false};
    std::atomic<bool> armed_{false};
    DWORD error_ = 0;
    template <typename Send>
    static void restore_to(const Send &send, const POINT &origin) {
        for (int iteration = 0; iteration < 24; ++iteration) {
            const POINT cur = read_cursor();
            const int dx = static_cast<int>(origin.x - cur.x), dy = static_cast<int>(origin.y - cur.y);
            if (dx == 0 && dy == 0)
                return;
            send(mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, std::clamp(dx, -12, 12),
                             std::clamp(dy, -12, 12)));
            settle_cursor(4);
        }
    }
    static LRESULT CALLBACK hook(int code, WPARAM message, LPARAM data) {
        if (code == HC_ACTION && active_ && active_->armed_ && message == WM_MOUSEMOVE) {
            const auto &m = *reinterpret_cast<MSLLHOOKSTRUCT *>(data);
            if (!(m.flags & LLMHF_INJECTED))
                ++active_->non_injected_;
        }
        return CallNextHookEx(nullptr, code, message, data);
    }
    void arm() {
        non_injected_ = 0;
        armed_ = true;
    }
    void start() {
        std::atomic<int> state{0};
        worker_ = std::thread([this, &state] {
            active_ = this;
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
            const auto hook_handle = SetWindowsHookExW(WH_MOUSE_LL, hook, GetModuleHandleW(nullptr), 0);
            if (!hook_handle) {
                error_ = GetLastError();
                state = 2;
                active_ = nullptr;
                return;
            }
            ready_ = true;
            state = 1;
            while (!stopping_) {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            UnhookWindowsHookEx(hook_handle);
            active_ = nullptr;
        });
        while (state == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    void stop() {
        stopping_ = true;
        if (worker_.joinable())
            worker_.join();
    }
};
thread_local DriverVerifier *DriverVerifier::active_ = nullptr;

// Persists the delivery verdict across Kiseki invocations so the risky self-test runs once
// per (driver type, DLL identity, logon session) rather than on every command. Hand-rolled
// single-line records keep input.cpp free of a JSON dependency for the boundary test build.
struct DriverCacheKey {
    std::string type;
    std::uintptr_t dll_size = 0;
    std::uintptr_t dll_time = 0;
    std::string session;
};
std::string current_session_id() {
    // Changes on reboot (boot time) and per interactive logon session.
    const std::uint64_t boot = static_cast<std::uint64_t>(std::time(nullptr)) - GetTickCount64() / 1000;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return std::to_string(boot / 60) + "-" + std::to_string(session);
}
DriverCacheKey driver_cache_key(driver::Type type) {
    DriverCacheKey key;
    key.type = driver::type_name(type);
    key.session = current_session_id();
    WIN32_FILE_ATTRIBUTE_DATA info{};
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(GetModuleHandleW(L"IbInputSimulator.dll"), path, MAX_PATH) &&
        GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
        key.dll_size = (static_cast<std::uintptr_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        key.dll_time =
            (static_cast<std::uintptr_t>(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    }
    return key;
}
constexpr std::int64_t kDriverCacheTtlSeconds = 12 * 60 * 60;
std::optional<driver::Delivery> read_driver_cache(const std::string &path, const DriverCacheKey &key) {
    if (path.empty())
        return std::nullopt;
    std::ifstream file{path};
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream parts{line};
        std::string type, size, time, session, result, when;
        if (!std::getline(parts, type, '\t') || !std::getline(parts, size, '\t') ||
            !std::getline(parts, time, '\t') || !std::getline(parts, session, '\t') ||
            !std::getline(parts, result, '\t') || !std::getline(parts, when, '\t'))
            continue;
        if (type != key.type || size != std::to_string(key.dll_size) || time != std::to_string(key.dll_time) ||
            session != key.session)
            continue;
        try {
            if (std::time(nullptr) - std::stoll(when) > kDriverCacheTtlSeconds)
                return std::nullopt;
        } catch (...) {
            return std::nullopt;
        }
        return driver::parse_delivery(result);
    }
    return std::nullopt;
}
void write_driver_cache(const std::string &path, const DriverCacheKey &key, driver::Delivery delivery) {
    if (path.empty() || delivery == driver::Delivery::deferred || delivery == driver::Delivery::untested)
        return;
    std::vector<std::string> keep;
    {
        std::ifstream file{path};
        std::string line;
        while (std::getline(file, line)) {
            std::istringstream parts{line};
            std::string type;
            if (std::getline(parts, type, '\t') && type != key.type)
                keep.push_back(line);
        }
    }
    try {
        std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
    } catch (...) {
    }
    std::ofstream file{path, std::ios::trunc};
    for (const auto &line : keep)
        file << line << '\n';
    file << key.type << '\t' << key.dll_size << '\t' << key.dll_time << '\t' << key.session << '\t'
         << driver::delivery_name(delivery) << '\t' << std::time(nullptr) << '\n';
}

// Owns the loaded DLL, the selected driver type, and the cached delivery verdict. The moving
// self-test runs at most once per process and its result is cached across invocations keyed
// by driver type, DLL identity and logon session, so repeated `auto` commands cost ~0 ms.
class DriverSession {
public:
    // Loads the DLL and opens a driver type, reading the persisted verdict, but does NOT move
    // the pointer: diagnostics (capabilities/doctor) report the selected type and cached state
    // without disturbing the desktop. A fresh self-test runs lazily in require_ready().
    void configure(const driver::Settings &settings) {
        if (configured_ && settings_.same_target(settings)) {
            if (settings.reverify && !settings_.reverify && !managed_input_held())
                verify_attempted_ = false;
            settings_ = settings; // refresh cache path / reverify without re-opening the device
            return;
        }
        settings_ = settings;
        configured_ = true;
        sim_.destroy();
        selected_ = driver::Type::any;
        init_code_ = -1;
        delivery_ = driver::Delivery::untested;
        verify_attempted_ = false;
        detail_.clear();
        if (!settings_.error.empty()) {
            detail_ = settings_.error;
            return;
        }
        if (!sim_.loaded()) {
            detail_ = sim_.load_error();
            return;
        }
        if (settings_.type == driver::Type::any) {
            // Prefer a candidate whose cache already says verified; otherwise open the first
            // available one for reporting (it will be re-probed on first use).
            driver::Type first_open = driver::Type::any;
            bool opened = false;
            for (const auto candidate : driver::probe_order()) {
                if (sim_.init(candidate, settings_.argument) != 0)
                    continue;
                if (!opened) {
                    first_open = candidate;
                    opened = true;
                }
                const auto cached = cached_delivery(candidate);
                if (cached && driver::usable(*cached)) {
                    selected_ = candidate;
                    init_code_ = 0;
                    delivery_ = *cached;
                    verify_attempted_ = true;
                    detail_ = driver::type_name(candidate) + " driver verified (cached)";
                    return;
                }
                sim_.destroy();
            }
            if (opened) {
                selected_ = first_open;
                init_code_ = sim_.init(first_open, settings_.argument);
                detail_ = driver::type_name(first_open) + " driver opened; delivery not yet verified";
            } else {
                detail_ = "no supported driver device is available to open";
            }
            return;
        }
        selected_ = settings_.type;
        init_code_ = sim_.init(settings_.type, settings_.argument);
        if (init_code_ != 0) {
            detail_ = driver::type_name(settings_.type) + " driver init failed: " + driver::ib_error_name(init_code_);
            return;
        }
        if (const auto cached = cached_delivery(settings_.type)) {
            delivery_ = *cached;
            verify_attempted_ = true;
            detail_ = driver::type_name(settings_.type) + " driver " + driver::delivery_name(*cached) + " (cached)";
        } else {
            detail_ = driver::type_name(settings_.type) + " driver opened; delivery not yet verified";
        }
    }

    bool loaded() const { return sim_.loaded(); }
    bool initialized() const { return init_code_ == 0; }
    bool verified() const { return driver::usable(delivery_); }
    bool verify_attempted() const { return verify_attempted_; }
    driver::Type selected() const { return selected_; }
    driver::Delivery delivery() const { return delivery_; }
    const driver::Settings &settings() const { return settings_; }
    const std::string &detail() const { return detail_; }

    std::string state() const {
        if (!settings_.error.empty())
            return "misconfigured";
        if (!sim_.loaded())
            return "unavailable";
        if (init_code_ != 0)
            return "init-failed";
        if (!verify_attempted_)
            return "unverified";
        return driver::delivery_name(delivery_); // verified / silent / unfaithful / deferred
    }

    bool send(const INPUT *inputs, UINT count) const { return sim_.send(inputs, count); }

    // Proves delivery on first use (or when reverify is set), honouring the cache. For `any`,
    // it probes candidates in order and keeps the first that verifies; a cached undelivered
    // verdict skips the probe entirely. Returns ok only when a verified driver is in place.
    OperationResult require_ready() {
        if (!settings_.error.empty())
            return fail(settings_.error);
        if (!sim_.loaded())
            return fail(sim_.load_error());
        if (verify_attempted_)
            return verified_result();

        if (settings_.type == driver::Type::any) {
            std::string last;
            bool opened = false;
            for (const auto candidate : driver::probe_order()) {
                if (sim_.init(candidate, settings_.argument) != 0)
                    continue;
                opened = true;
                selected_ = candidate;
                init_code_ = 0;
                const auto delivery = verify(candidate);
                if (driver::usable(delivery)) {
                    delivery_ = delivery;
                    verify_attempted_ = true;
                    return ok("");
                }
                last = driver::type_name(candidate) + ": " + detail_;
                if (delivery == driver::Delivery::deferred) {
                    // Cannot prove anything now (input held). Do not cache; fall back to system.
                    delivery_ = delivery;
                    verify_attempted_ = true;
                    return fail("driver delivery check deferred: " + detail_);
                }
                sim_.destroy();
            }
            init_code_ = opened ? 0 : -1;
            delivery_ = opened ? driver::Delivery::silent : driver::Delivery::untested;
            verify_attempted_ = true;
            detail_ = opened ? ("no opened driver delivered input (" + last + ")")
                             : "no supported driver device is available to open";
            return fail("driver backend did not deliver input: " + detail_);
        }
        if (init_code_ != 0)
            return fail(detail_.empty() ? "driver init failed" : detail_);
        delivery_ = verify(settings_.type);
        verify_attempted_ = true;
        return verified_result();
    }

private:
    OperationResult verified_result() const {
        if (driver::usable(delivery_))
            return ok("");
        return fail("driver backend (" + driver::type_name(selected_) + ") is " + driver::delivery_name(delivery_) +
                    ": " + detail_);
    }
    // Runs the moving self-test for `type`, records the detail, and caches the verdict (except
    // a transient `deferred`).
    driver::Delivery verify(driver::Type type) {
        const auto result = DriverVerifier::run([this](const INPUT &input) { sim_.send(&input, 1); });
        detail_ = result.detail;
        // The persistent key does not distinguish DLL arguments or process IDs.
        if (settings_.argument.empty() && result.delivery != driver::Delivery::deferred)
            write_driver_cache(settings_.cache_path, driver_cache_key(type), result.delivery);
        return result.delivery;
    }
    std::optional<driver::Delivery> cached_delivery(driver::Type type) const {
        if (settings_.reverify || !settings_.argument.empty())
            return std::nullopt;
        return read_driver_cache(settings_.cache_path, driver_cache_key(type));
    }

    IbInputSimulator sim_;
    driver::Settings settings_;
    driver::Type selected_ = driver::Type::any;
    bool configured_ = false;
    int init_code_ = -1;
    driver::Delivery delivery_ = driver::Delivery::untested;
    bool verify_attempted_ = false;
    std::string detail_;
};

thread_local std::optional<driver::Settings> driver_settings_override;
driver::Settings resolve_driver_settings() {
    if (driver_settings_override)
        return *driver_settings_override;
    driver::SettingsLayers layers;
    if (const char *type = std::getenv("KISEKI_DRIVER"))
        layers.env_type = type;
    if (const char *argument = std::getenv("KISEKI_DRIVER_ARG"))
        layers.env_argument = argument;
    return driver::resolve_settings(layers);
}

// IbInputSimulator.dll maintains a process-global singleton; share one process-wide
// DriverSession instead of per-thread instances that would double-destroy it.
DriverSession &driver_session() {
    static DriverSession session;
    session.configure(resolve_driver_settings());
    return session;
}
#elif defined(KISEKI_HAS_X11) && !defined(__APPLE__)
struct NativeX11 {
    Display *display = nullptr;
    std::string display_name;
    std::string xauthority;
    XTestApi xtest;

    void ensure_current_display(bool allow_reopen) {
        const char* env_disp = std::getenv("DISPLAY");
        const char* env_auth = std::getenv("XAUTHORITY");
        const std::string cur_disp = env_disp ? env_disp : "";
        const std::string cur_auth = env_auth ? env_auth : "";
        if (display && (!allow_reopen || (cur_disp == display_name && cur_auth == xauthority))) {
            return;
        }
        if (display) {
            XCloseDisplay(display);
            display = nullptr;
        }
        display_name = cur_disp;
        xauthority = cur_auth;
        if (!cur_disp.empty()) {
            display = XOpenDisplay(nullptr);
        }
    }

    ~NativeX11() {
        if (display)
            XCloseDisplay(display);
    }
};
NativeX11 &native_x11() {
    static thread_local NativeX11 value;
    value.ensure_current_display(owned_keys.empty() && owned_buttons.empty());
    return value;
}
#endif
#ifdef _WIN32
struct BackgroundMouseState {
    HWND receiver = nullptr;
    std::set<std::string> buttons;
    POINT last{};
};
thread_local std::map<HWND, BackgroundMouseState> background_mouse_states;
#elif defined(KISEKI_HAS_X11)
struct BackgroundMouseState {
    std::set<std::string> buttons;
    int x = 0;
    int y = 0;
};
thread_local std::map<Window, BackgroundMouseState> background_mouse_states;
#endif

std::string choose_backend(const std::string &requested) {
    const auto name = lower_copy(requested.empty() ? "auto" : requested);
#ifdef _WIN32
    // auto uses the driver only once its delivery has been proven this process; otherwise
    // it silently and correctly falls back to the always-present system backend.
    if (name == "auto")
        return driver_session().require_ready().ok ? "driver" : "system";
#else
    if (name == "auto")
        return "system";
#endif
    return name;
}

// For auto requests, state which backend actually ran and why, so a silent driver fallback
// is visible in the command output rather than being mistaken for driver delivery.
std::string backend_note(const std::string &requested, const std::string &chosen) {
    if (lower_copy(requested.empty() ? "auto" : requested) != "auto")
        return "";
#ifdef _WIN32
    auto &session = driver_session();
    if (chosen == "driver")
        return " (backend: driver " + driver::type_name(session.selected()) + ", verified)";
    if (session.loaded())
        return " (backend: system; driver " + driver::type_name(session.selected()) + " " + session.state() + ": " +
               session.detail() + ")";
#endif
    return " (backend: " + chosen + ")";
}
OperationResult check_backend(const std::string &backend) {
    if (!supported_backend(backend))
        return fail("backend must be auto, driver, or system");
#ifdef _WIN32
    if (backend == "driver")
        return driver_session().require_ready();
#elif defined(__APPLE__)
    if (backend == "driver")
        return fail("macOS native input uses the system backend, not driver");
    const auto trusted = require_mac_accessibility();
    if (!trusted.ok)
        return trusted;
    return mac_state().ready() ? ok("") : fail("CGEventSourceCreate failed");
#elif defined(KISEKI_HAS_X11)
    if (backend == "driver")
        return fail("Linux native input uses the system X11/XTest backend, not driver");
    if (!native_x11().display)
        return fail("XOpenDisplay failed; DISPLAY is not available");
    if (!native_x11().xtest.available())
        return fail("libXtst is not available");
#else
    return fail("Linux X11/XTest input support was not compiled in");
#endif
    return ok("");
}
std::string key_token(const std::string &key, const std::string &backend) {
#ifdef _WIN32
    return backend + ":key:" + std::to_string(virtual_key_for_name(key)) +
           (lower_copy(key) == "numpad-enter" ? ":numpad" : "");
#elif defined(__APPLE__)
    const auto mapped = mac_key_for_name(key);
    return backend + ":key:" + std::to_string(mapped ? mapped->code : 65535);
#elif defined(KISEKI_HAS_X11)
    return backend + ":key:" + std::to_string(keysym_for_name(key));
#else
    return backend + ":key:" + key;
#endif
}
std::string button_token(const std::string &button, const std::string &backend) {
    return backend + ":button:" + button;
}
bool native_key_down(const std::string &key, const std::string &backend) {
    if (owned_keys.contains(key_token(key, backend)))
        return true;
#ifdef _WIN32
    const auto vk = virtual_key_for_name(key);
    // VK_RETURN cannot identify which physical Enter is down. Only the exact
    // acquired token above establishes ownership; the shared VK must not cause
    // a requested event for the other Enter to be silently skipped.
    return vk != VK_RETURN && (GetAsyncKeyState(vk) & 0x8000) != 0;
#elif defined(__APPLE__)
    const auto mapped = mac_key_for_name(key);
    if (mapped)
        if (const auto pending = mac_state().key_state(mapped->code))
            return *pending;
    return mapped && CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, mapped->code);
#elif defined(KISEKI_HAS_X11)
    auto *display = native_x11().display;
    if (!display)
        return false;
    const auto code = XKeysymToKeycode(display, keysym_for_name(key));
    char state[32]{};
    XQueryKeymap(display, state);
    return code != 0 && (state[code / 8] & (1 << (code % 8))) != 0;
#else
    return false;
#endif
}
#ifdef __APPLE__
CGEventFlags mac_device_modifier_flag(CGKeyCode code) {
    switch (code) {
    case 56:
        return 0x2;
    case 60:
        return 0x4;
    case 59:
        return 0x1;
    case 62:
        return 0x2000;
    case 58:
        return 0x20;
    case 61:
        return 0x40;
    case 55:
        return 0x8;
    case 54:
        return 0x10;
    default:
        return 0;
    }
}

CGEventFlags mac_modifier_flags(const std::string &changed = "", bool down = false) {
    CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState);
    flags &= ~(kCGEventFlagMaskShift | kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand |
               static_cast<CGEventFlags>(0x207f));
    for (const auto *name : {"lshift", "rshift", "lctrl", "rctrl", "lalt", "ralt", "cmd", "rcmd"}) {
        const auto key = mac_key_for_name(name);
        const bool pressed = !changed.empty() && key_token(name, "system") == key_token(changed, "system")
                                 ? down
                                 : native_key_down(name, "system");
        if (pressed && key)
            flags |= key->modifier_flag | mac_device_modifier_flag(key->code);
    }
    return flags;
}
#endif
OperationResult send_native_key(const std::string &key, bool down, const std::string &backend) {
#ifdef _WIN32
    const auto vk = virtual_key_for_name(key);
    if (backend == "driver") {
        const auto type = driver_session().selected();
        if (const auto limit = driver::key_limitation(type, lower_copy(key)))
            return fail(*limit + "; select --backend system");
        const INPUT input = keyboard_input(vk, down, lower_copy(key) == "numpad-enter");
        return driver_session().send(&input, 1) ? ok("") : fail("driver key event failed");
    }
    if (lower_copy(key) != "numpad-enter")
        return send_key_event(vk, down) ? ok("") : fail("SendInput key event failed");
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = VK_RETURN;
    input.ki.wScan = 0x1c;
    input.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | (down ? 0 : KEYEVENTF_KEYUP);
    return SendInput(1, &input, sizeof(INPUT)) == 1 ? ok("") : fail("SendInput numpad enter failed");
#elif defined(__APPLE__)
    const auto mapped = mac_key_for_name(key);
    return mapped && post_mac_key_event(*mapped, down, mac_modifier_flags(key, down))
               ? ok("")
               : fail("CGEventCreateKeyboardEvent failed");
#elif defined(KISEKI_HAS_X11)
    auto &x = native_x11();
    const auto code = XKeysymToKeycode(x.display, keysym_for_name(key));
    if (!code)
        return fail("unsupported X11 keycode: " + key);
    const bool sent = x.xtest.fake_key(x.display, code, down, CurrentTime) != 0;
    XFlush(x.display);
    return sent ? ok("") : fail("XTest key event failed");
#else
    return fail("native keyboard input was not compiled");
#endif
}
bool native_button_down(const std::string &button, const std::string &backend) {
    if (owned_buttons.contains(button_token(button, backend)))
        return true;
#ifdef _WIN32
    const int vk = button == "left"     ? VK_LBUTTON
                   : button == "right"  ? VK_RBUTTON
                   : button == "middle" ? VK_MBUTTON
                   : button == "x1"     ? VK_XBUTTON1
                                        : VK_XBUTTON2;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
#elif defined(__APPLE__)
    const auto b = button == "left" ? 0 : button == "right" ? 1 : button == "middle" ? 2 : button == "x1" ? 3 : 4;
    if (const auto pending = mac_state().button_state(static_cast<CGMouseButton>(b)))
        return *pending;
    return CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, static_cast<CGMouseButton>(b));
#elif defined(KISEKI_HAS_X11)
    auto *d = native_x11().display;
    if (!d)
        return false;
    Window root, child;
    int rx, ry, x, y;
    unsigned mask;
    if (!XQueryPointer(d, DefaultRootWindow(d), &root, &child, &rx, &ry, &x, &y, &mask))
        return false;
    const unsigned m = button == "left"     ? Button1Mask
                       : button == "middle" ? Button2Mask
                       : button == "right"  ? Button3Mask
                                            : 0;
    return (mask & m) != 0;
#else
    return false;
#endif
}
#ifdef _WIN32
// Positions the pointer at an exact virtual-screen pixel using ONLY bounded relative steps.
// Vendors such as Razer mishandle the absolute flag (treating normalized coordinates as huge
// relative deltas), so no absolute command is ever sent on the driver path. Each step is
// clamped, overshoot and flings abort, progress is required, and the loop fails loudly (for
// the caller to fall back to system on an idempotent move) rather than flinging the cursor.
OperationResult driver_position_to(int target_x, int target_y) {
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const int tx = std::clamp(target_x, left, left + width - 1);
    const int ty = std::clamp(target_y, top, top + height - 1);
    // Step size is tiered to the remaining distance: large steps cover ground quickly when far,
    // but shrink near the target so Windows pointer acceleration cannot amplify a step past the
    // target and oscillate. Within a few pixels the step is below the acceleration threshold,
    // so it lands exactly. The fling guard is relative to the step.
    const auto step_cap = [](int remaining) { return remaining > 160 ? 64 : remaining > 40 ? 16 : 6; };
    int best = std::numeric_limits<int>::max();
    int stalled = 0;
    for (int iteration = 0; iteration < 96; ++iteration) {
        POINT cur{};
        if (!GetCursorPos(&cur))
            return fail("driver move could not read the cursor position");
        const int dx = tx - static_cast<int>(cur.x), dy = ty - static_cast<int>(cur.y);
        if (dx == 0 && dy == 0)
            return ok("");
        const int remaining = std::abs(dx) + std::abs(dy);
        if (remaining < best) {
            best = remaining;
            stalled = 0;
        } else if (++stalled >= 10) {
            return fail("driver move stalled " + std::to_string(std::abs(dx)) + "," + std::to_string(std::abs(dy)) +
                        " px from (" + std::to_string(tx) + "," + std::to_string(ty) + ")");
        }
        const int cap = step_cap(std::max(std::abs(dx), std::abs(dy)));
        const int sx = std::clamp(dx, -cap, cap), sy = std::clamp(dy, -cap, cap);
        const int fling_bound = std::max(std::abs(sx), std::abs(sy)) * 4 + 16;
        const POINT before = cur;
        const INPUT step = mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, sx, sy);
        if (!driver_session().send(&step, 1))
            return fail("driver mouse move failed");
        // Wait for the driver's HID report to register before judging progress, so a slow
        // update is not mistaken for a stall. A genuine no-op leaves the cursor unchanged.
        POINT after = before;
        const auto step_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        while (std::chrono::steady_clock::now() < step_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            GetCursorPos(&after);
            if (after.x != before.x || after.y != before.y)
                break;
        }
        if (std::abs(after.x - before.x) > fling_bound || std::abs(after.y - before.y) > fling_bound)
            return fail("driver flung the pointer during positioning; aborted");
    }
    POINT cur{};
    GetCursorPos(&cur);
    return fail("driver move did not reach (" + std::to_string(tx) + "," + std::to_string(ty) + "); stopped at (" +
                std::to_string(cur.x) + "," + std::to_string(cur.y) + ")");
}
#endif
OperationResult move_native_mouse(const MouseOptions &options, const std::string &backend) {
#ifdef _WIN32
    if (backend == "driver") {
        if (options.absolute)
            return driver_position_to(options.x, options.y);
        const INPUT input = mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, options.dx, options.dy);
        return driver_session().send(&input, 1) ? ok("") : fail("driver mouse move failed");
    }
    INPUT input{};
    input.type = INPUT_MOUSE;
    if (options.absolute) {
        const auto [x, y] = normalized_absolute_position(options.x, options.y);
        input.mi.dx = x;
        input.mi.dy = y;
        input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE_NOCOALESCE;
    } else {
        input.mi.dx = options.dx;
        input.mi.dy = options.dy;
        input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE;
    }
    return SendInput(1, &input, sizeof(INPUT)) == 1 ? ok("") : fail("SendInput mouse move failed");
#elif defined(__APPLE__)
    CGPoint point = options.absolute ? CGPointMake(options.x, options.y) : mac_state().mouse_position();
    if (!options.absolute) {
        point.x += options.dx;
        point.y += options.dy;
    }
    CGMouseButton button = kCGMouseButtonLeft;
    CGEventType type = kCGEventMouseMoved;
    for (const auto *name : {"left", "right", "middle", "x1", "x2"}) {
        if (native_button_down(name, backend)) {
            button = static_cast<CGMouseButton>(std::string{name} == "left"     ? 0
                                                : std::string{name} == "right"  ? 1
                                                : std::string{name} == "middle" ? 2
                                                : std::string{name} == "x1"     ? 3
                                                                                : 4);
            type = button == 0   ? kCGEventLeftMouseDragged
                   : button == 1 ? kCGEventRightMouseDragged
                                 : kCGEventOtherMouseDragged;
            break;
        }
    }
    CGEventRef event = CGEventCreateMouseEvent(nullptr, type, point, button);
    if (!event)
        return fail("CGEventCreateMouseEvent move failed");
    CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, button);
    CGEventSetFlags(event, mac_modifier_flags());
    mac_state().post(event);
    mac_state().moved(point);
    CFRelease(event);
    return ok("");
#elif defined(KISEKI_HAS_X11)
    auto &x = native_x11();
    bool sent = true;
    if (options.absolute)
        XWarpPointer(x.display, None, DefaultRootWindow(x.display), 0, 0, 0, 0, options.x, options.y);
    else
        sent = x.xtest.fake_motion(x.display, options.dx, options.dy, CurrentTime) != 0;
    XFlush(x.display);
    return sent ? ok("") : fail("XTest mouse move failed");
#else
    return fail("native mouse input was not compiled");
#endif
}
OperationResult send_native_button(const std::string &button, bool down, int count, const std::string &backend,
                                   std::optional<MousePoint> position = std::nullopt) {
#ifdef _WIN32
    DWORD flag = sendinput_mouse_flags_for_click(button + (down ? "-down" : "-up"));
    DWORD data = 0;
    if (button == "x1" || button == "x2") {
        flag = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        data = button == "x1" ? XBUTTON1 : XBUTTON2;
    }
    if (backend == "driver") {
        const INPUT input = mouse_input(flag, 0, 0, data);
        return driver_session().send(&input, 1) ? ok("") : fail("driver mouse button failed");
    }
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flag;
    input.mi.mouseData = data;
    return SendInput(1, &input, sizeof(INPUT)) == 1 ? ok("") : fail("SendInput mouse button failed");
#elif defined(__APPLE__)
    const auto b = button == "left" ? 0 : button == "right" ? 1 : button == "middle" ? 2 : button == "x1" ? 3 : 4;
    const auto type = b == 0   ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                      : b == 1 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                               : (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
    const auto point = position ? CGPointMake(position->x, position->y) : mac_state().mouse_position();
    CGEventRef event = CGEventCreateMouseEvent(nullptr, type, point, static_cast<CGMouseButton>(b));
    if (!event)
        return fail("CGEventCreateMouseEvent button failed");
    CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber, b);
    CGEventSetIntegerValueField(event, kCGMouseEventClickState, count);
    CGEventSetFlags(event, mac_modifier_flags());
    mac_state().post(event);
    mac_state().button_posted(static_cast<CGMouseButton>(b), down, point);
    CFRelease(event);
    return ok("");
#elif defined(KISEKI_HAS_X11)
    auto &x = native_x11();
    const unsigned b = button == "left" ? 1 : button == "right" ? 3 : button == "middle" ? 2 : button == "x1" ? 8 : 9;
    const bool sent = x.xtest.fake_button(x.display, b, down, CurrentTime) != 0;
    XFlush(x.display);
    return sent ? ok("") : fail("XTest mouse button failed");
#else
    return fail("native mouse input was not compiled");
#endif
}
OperationResult send_native_wheel(int vertical, int horizontal, const std::string &backend) {
#ifdef _WIN32
    if (backend == "driver") {
        const auto plan = driver::plan_wheel(driver_session().selected(), vertical, horizontal);
        if (!plan.error.empty())
            return fail(plan.error);
        for (const auto &event : plan.events) {
            const INPUT input = mouse_input(event.horizontal ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL, 0, 0,
                                            static_cast<DWORD>(event.data));
            if (!driver_session().send(&input, 1))
                return fail("driver wheel event failed");
        }
        return ok("");
    }
    for (const auto [delta, flag] :
         {std::pair<int, DWORD>{vertical, MOUSEEVENTF_WHEEL}, {horizontal, MOUSEEVENTF_HWHEEL}}) {
        if (!delta)
            continue;
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = flag;
        input.mi.mouseData = static_cast<DWORD>(delta);
        if (SendInput(1, &input, sizeof(INPUT)) != 1)
            return fail("SendInput wheel failed");
    }
    return ok("");
#elif defined(__APPLE__)
    CGEventRef event = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, vertical, -horizontal);
    if (!event)
        return fail("CGEventCreateScrollWheelEvent failed");
    CGEventSetFlags(event, mac_modifier_flags());
    mac_state().post(event);
    CFRelease(event);
    return ok("");
#elif defined(KISEKI_HAS_X11)
    auto &x = native_x11();
    static thread_local long long remainder_y = 0, remainder_x = 0;
    remainder_y += vertical;
    remainder_x += horizontal;
    for (auto [remainder, positive, negative] :
         {std::tuple<long long *, unsigned, unsigned>{&remainder_y, 4, 5}, {&remainder_x, 7, 6}}) {
        while (*remainder >= 120 || *remainder <= -120) {
            const unsigned b = *remainder > 0 ? positive : negative;
            if (!x.xtest.fake_button(x.display, b, True, CurrentTime))
                return fail("XTest wheel down failed");
            if (!x.xtest.fake_button(x.display, b, False, CurrentTime))
                return fail("XTest wheel up failed");
            *remainder += *remainder > 0 ? -120 : 120;
            XFlush(x.display);
        }
    }
    return ok("");
#else
    return fail("native wheel input was not compiled");
#endif
}
OperationResult button_action(const std::string &button, bool down, int count, const std::string &backend,
                              bool cleanup_only = false, std::optional<MousePoint> position = std::nullopt) {
    const auto token = button_token(button, backend);
    if (cleanup_only && !owned_buttons.contains(token))
        return ok("");
    const bool was_down = native_button_down(button, backend);
    if (down && was_down)
        return ok("");
    const auto result = send_native_button(button, down, count, backend, position);
    if (result.ok) {
        if (down && !was_down)
            owned_buttons.insert(token);
        if (!down)
            owned_buttons.erase(token);
    }
    return result;
}
}

bool system_input_available() {
#ifdef _WIN32
    return true;
#elif defined(__APPLE__)
    return AXIsProcessTrusted();
#else
#ifdef KISEKI_HAS_X11
    const char* display = std::getenv("DISPLAY");
    if (display == nullptr || display[0] == '\0') {
        return false;
    }
    Display* xdisplay = XOpenDisplay(nullptr);
    if (xdisplay == nullptr) {
        return false;
    }
    XCloseDisplay(xdisplay);
    XTestApi xtest;
    return xtest.available();
#else
    return false;
#endif
#endif
}

bool driver_input_available() {
#ifdef _WIN32
    return driver_session().initialized();
#else
    return false;
#endif
}

void set_driver_settings(const driver::Settings &settings) {
#ifdef _WIN32
    driver_settings_override = settings;
#else
    (void)settings;
#endif
}

DriverStatus driver_status() {
    DriverStatus status;
#ifdef _WIN32
    auto &session = driver_session();
    const auto &settings = session.settings();
    status.requested_type = driver::type_name(settings.type);
    status.selected_type = driver::type_name(session.selected());
    status.argument = settings.argument;
    status.source = settings.source;
    status.loaded = session.loaded();
    status.initialized = session.initialized();
    status.verified = session.verified();
    status.verify_attempted = session.verify_attempted();
    status.state = session.state();
    status.detail = session.detail();
#else
    status.requested_type = "none";
    status.selected_type = "none";
    status.source = "unsupported";
    status.state = "unsupported";
    status.detail = "driver-level input backend exists only on Windows";
#endif
    return status;
}

bool background_window_input_available() {
#ifdef _WIN32
    return true;
#elif defined(__APPLE__)
    return false;
#else
#ifdef KISEKI_HAS_X11
    return kiseki::platform::target::target_window_available();
#else
    return false;
#endif
#endif
}

bool held_buttons_supported(const std::string &buttons) {
    auto text = buttons;
    std::replace(text.begin(), text.end(), ',', '+');
    for (const auto &button : split_keys(text))
        if (button != "left" && button != "right" && button != "middle" && button != "x1" && button != "x2")
            return false;
    return true;
}

bool key_supported(const std::string &key) {
#ifdef _WIN32
    return virtual_key_for_name(key) != 0;
#elif defined(__APPLE__)
    return mac_key_for_name(key).has_value();
#elif defined(KISEKI_HAS_X11)
    return keysym_for_name(key) != NoSymbol;
#else
    // A headless build can still validate portable macros. The actual
    // input operation must pass backend readiness separately.
    const auto name = lower_copy(key);
    if (name.size() == 1) return std::isalnum(static_cast<unsigned char>(name[0])) != 0;
    if (name.size() == 7 && name.starts_with("numpad"))
        return std::isdigit(static_cast<unsigned char>(name[6])) != 0;
    if ((name.size() == 2 || name.size() == 3) && name[0] == 'f' &&
        std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c); })) {
        const auto n = std::atoi(name.c_str() + 1);
        return n >= 1 && n <= 35;
    }
    static const std::set<std::string> names{
        "enter", "return", "esc", "escape", "space", "tab", "backspace", "shift",
        "ctrl", "control", "alt", "win", "super", "meta", "left", "right",
        "up", "down", "lshift", "rshift", "lctrl", "rctrl", "lalt", "ralt",
        "option", "altgr", "rwin", "rmeta", "delete", "del", "forward-delete", "home",
        "end", "pageup", "pagedown", "pgup", "pgdn", "insert", "capslock", "numlock",
        "scrolllock", "pause", "printscreen", "menu", "minus", "equal", "leftbracket", "rightbracket",
        "semicolon", "quote", "backslash", "comma", "period", "slash", "grave", "numpad-enter",
        "numpad-add", "numpad-subtract", "numpad-multiply", "numpad-divide", "numpad-decimal",
    };
    return names.contains(name);
#endif
}
OperationResult key_action(const std::string &key, bool down, const std::string &requested, bool cleanup_only) {
    if (!key_supported(key))
        return fail("unsupported key: " + key);
    if (down && input_cancelled())
        return fail("input cancelled");
    const auto backend = choose_backend(requested);
    const auto ready = check_backend(backend);
    if (!ready.ok)
        return ready;
    const auto token = key_token(key, backend);
    if (cleanup_only && !owned_keys.contains(token))
        return ok("");
    const bool was_down = native_key_down(key, backend);
    const auto result = send_native_key(key, down, backend);
    if (result.ok) {
        if (down && !was_down)
            owned_keys.insert(token);
        if (!down)
            owned_keys.erase(token);
    }
    return result.ok ? ok("key " + key + (down ? " down" : " up")) : result;
}
OperationResult tap_key(const std::string &key, const std::string &backend, int hold_ms) {
    return key_combo(key, backend, hold_ms);
}

OperationResult key_combo(const std::string &keys, const std::string &requested, int hold_ms) {
    const auto list = split_keys(keys);
    if (list.empty())
        return fail("no key specified");
    for (const auto &key : list)
        if (!key_supported(key))
            return fail("unsupported key: " + key);
    auto backend = choose_backend(requested);
#ifdef _WIN32
    if ((requested.empty() || lower_copy(requested) == "auto") && combo_contains_system_hotkey(list))
        backend = "system";
#endif
    const auto ready = check_backend(backend);
    if (!ready.ok)
        return ready;
    auto result = run_key_chord(
        list, [&](const std::string &key) { return native_key_down(key, backend); },
        [&](const std::string &key, bool down) { return key_action(key, down, backend); }, hold_ms);
    if (result.ok)
        result.message += backend_note(requested, backend);
    return result;
}

OperationResult type_text(const std::string& text) {
    if (input_cancelled()) return fail("input cancelled");
    if (text.empty()) {
        return ok("input text empty");
    }
#ifdef _WIN32
    const std::wstring wide = utf8_to_utf16(text);
    if (wide.empty()) {
        return fail("failed to decode text");
    }

    for (const wchar_t c : wide) {
        if (!send_unicode_code_unit(c)) {
            return fail("SendInput text failed");
        }
        if (!wait_input_ms(1)) return fail("input cancelled");
    }
    return ok("text input sent");
#elif defined(__APPLE__)
    return send_text_with_cgevent(text);
#else
#ifdef KISEKI_HAS_X11
    return send_text_with_xtest(text);
#else
    return fail("Linux X11/XTest input support was not compiled in");
#endif
#endif
}

OperationResult mouse_drag_absolute(const std::vector<MousePoint> &points, const std::string &requested,
                                    int step_delay_ms, int start_hold_ms, int end_hold_ms,
                                    const std::string &requested_button, const std::string &modifiers) {
    const auto timing = validate_drag_timing(points, step_delay_ms, start_hold_ms, end_hold_ms);
    if (!timing.ok)
        return timing;
    const auto button = lower_copy(requested_button);
    if (button != "left" && button != "right" && button != "middle" && button != "x1" && button != "x2")
        return fail("unsupported drag button: " + button);
    const auto keys = split_keys(modifiers);
    for (const auto &key : keys)
        if (!key_supported(key))
            return fail("unsupported modifier key: " + key);
    const bool timed = points.front().time_ms >= 0;
    const auto backend = choose_backend(requested);
    const auto ready = check_backend(backend);
    if (!ready.ok)
        return ready;
    MousePoint last_position = points.front();
    ReleaseStack releases;
    for (const auto &key : keys) {
        if (native_key_down(key, backend))
            continue;
        const auto result = key_action(key, true, backend);
        if (!result.ok)
            return releases.finish(result);
        releases.add(key, [key, backend] { return key_action(key, false, backend, true); });
    }
    auto move = [&](const MousePoint &point) {
        const auto result = move_native_mouse(MouseOptions{0, 0, point.x, point.y, true, backend, "none"}, backend);
        if (result.ok)
            last_position = point;
        return result;
    };
    auto result = move(points.front());
    if (!result.ok)
        return releases.finish(result);
    const bool borrowed = native_button_down(button, backend);
    result = button_action(button, true, 1, backend, false, last_position);
    if (!result.ok)
        return releases.finish(result);
    if (!borrowed)
        releases.add(button,
                     [&, button, backend] { return button_action(button, false, 1, backend, true, last_position); });
    if (!wait_input_ms(start_hold_ms))
        return releases.finish(fail("input cancelled"));
    const auto start = std::chrono::steady_clock::now();
    const auto duration = timed ? points.back().time_ms
                                : static_cast<std::int64_t>(step_delay_ms) * static_cast<std::int64_t>(points.size());
    for (std::size_t index = 0; index < points.size(); ++index) {
        const auto offset =
            timed ? points[index].time_ms : static_cast<std::int64_t>(step_delay_ms) * static_cast<std::int64_t>(index);
        if (!wait_until_input(start + std::chrono::milliseconds(offset)))
            return releases.finish(fail("input cancelled"));
        result = move(points[index]);
        if (!result.ok)
            return releases.finish(result);
    }
    if (!timed && !wait_until_input(start + std::chrono::milliseconds(duration)))
        return releases.finish(fail("input cancelled"));
    if (!wait_input_ms(end_hold_ms))
        return releases.finish(fail("input cancelled"));
    return releases.finish(ok("mouse drag sent" + backend_note(requested, backend)));
}

OperationResult mouse_action(const MouseOptions& options) {
    const auto click = lower_copy(options.click);
#ifdef __APPLE__
    // Quartz uses the opposite horizontal sign. Reject an unrepresentable delta before moving.
    if (options.hwheel == std::numeric_limits<int>::min())
        return fail("horizontal wheel delta is out of range for macOS");
#endif
    if (!supported_mouse_click(click))
        return fail("unsupported mouse click: " + click);
    if (options.click_count < 1 || options.click_interval_ms < 0 || options.hold_ms < 0)
        return fail("click count must be positive and delays non-negative");
    if ((click == "none" || click.find('-') != std::string::npos) && (options.click_count != 1 || options.hold_ms != 0))
        return fail("click count and hold duration require a complete click");
    std::string backend = choose_backend(options.backend);
    const auto ready = check_backend(backend);
    if (!ready.ok)
        return ready;
    const bool auto_requested = lower_copy(options.backend.empty() ? "auto" : options.backend) == "auto";
    std::string fallback_note;
    const auto dash = click.rfind('-');
    const auto button = dash == std::string::npos ? click : click.substr(0, dash);
    if (options.cleanup_only) {
        if (!click.ends_with("-up"))
            return fail("cleanup requires a button up");
        return button_action(button, false, 1, backend, true);
    }
    if (input_cancelled() && !click.ends_with("-up"))
        return fail("input cancelled");
    if (options.absolute || options.dx || options.dy) {
        auto result = move_native_mouse(options, backend);
        if (!result.ok) {
            // An absolute move is idempotent and nothing else has been sent yet, so under
            // `auto` a driver failure (e.g. positioning could not converge) safely falls back
            // to the system backend for this move and the rest of the action. A relative move
            // or an explicit `--backend driver` request does not: fail rather than double-send.
            if (backend == "driver" && options.absolute && auto_requested) {
                const auto system_move = move_native_mouse(options, "system");
                if (!system_move.ok)
                    return system_move;
                fallback_note = "; driver move failed (" + result.error + "), used system";
                backend = "system";
            } else {
                return result;
            }
        }
    }
    if (options.wheel || options.hwheel) {
        const auto result = send_native_wheel(options.wheel, options.hwheel, backend);
        if (!result.ok)
            return result;
    }
    const auto note = backend_note(options.backend, backend) + fallback_note;
    if (click == "none")
        return ok("mouse input sent" + note);
    if (click.ends_with("-down") || click.ends_with("-up")) {
        const auto result = button_action(button, click.ends_with("-down"), 1, backend);
        return result.ok ? ok("mouse input sent" + note) : result;
    }
    if (native_button_down(button, backend))
        return fail("mouse button is already held; send its explicit up before clicking");
#ifdef __APPLE__
    // CGEvent doesn't infer click state across CLI processes. Use an explicit count
    // for a double/triple click; within a process also preserve rapid legacy clicks.
    static thread_local std::map<std::string, std::pair<CGPoint, std::chrono::steady_clock::time_point>> last_click;
    static thread_local std::map<std::string, int> last_count;
    const CGPoint position = mac_state().mouse_position();
    auto found = last_click.find(button);
    int base = 0;
    if (options.click_count == 1 && found != last_click.end() &&
        std::chrono::steady_clock::now() - found->second.second <
            std::chrono::duration<double>(mac_double_click_interval()) &&
        std::abs(position.x - found->second.first.x) <= 4 && std::abs(position.y - found->second.first.y) <= 4)
        base = last_count[button];
#else
    const int base = 0;
#endif
    for (int index = 1; index <= options.click_count; ++index) {
        ReleaseStack release;
        auto result = button_action(button, true, base + index, backend);
        if (!result.ok)
            return result;
        release.add(button,
                    [&, index] { return button_action(button, false, base + index, backend, true); });
        result = release.finish(wait_input_ms(options.hold_ms) ? ok("") : fail("input cancelled"));
        if (!result.ok)
            return result;
        if (index < options.click_count && !wait_input_ms(options.click_interval_ms))
            return fail("input cancelled");
    }
#ifdef __APPLE__
    last_click[button] = {position, std::chrono::steady_clock::now()};
    last_count[button] = base + options.click_count;
#endif
    return ok("mouse input sent" + note);
}

OperationResult background_type_text(const kiseki::platform::target::TargetQuery& target, const std::string& text) {
    if (input_cancelled()) return fail("input cancelled");
    if (text.empty()) {
        return ok("background text input empty");
    }

#ifdef _WIN32
    const std::wstring wide = utf8_to_utf16(text);
    if (wide.empty()) {
        return fail("failed to decode text");
    }

    return with_resolved_hwnd(target, [&](HWND hwnd) {
        HWND receiver = keyboard_message_target(hwnd);
        for (const wchar_t c : wide) {
            if (PostMessageW(receiver, WM_CHAR, static_cast<WPARAM>(c), 1) == 0) {
                return fail("PostMessage text failed");
            }
            if (!wait_input_ms(1)) return fail("input cancelled");
        }
        return ok("background text input sent");
    });
#elif defined(__APPLE__)
    static_cast<void>(target);
    return mac_background_input_unavailable();
#else
#ifdef KISEKI_HAS_X11
    return with_target_window(target, [&](Display* display, Window window) {
        for (const unsigned char c : text) {
            const X11TextKey key = x11_text_key_for_char(c);
            if (key.keysym == NoSymbol || XKeysymToKeycode(display, key.keysym) == 0) {
                return fail(unsupported_x11_text_byte(c));
            }
        }
        for (const unsigned char c : text) {
            if (input_cancelled()) return fail("input cancelled");
            const auto result = send_background_text_key_x11(display, window, c);
            if (!result.ok) {
                return result;
            }
        }
        return ok("background text input sent");
    });
#else
    return fail("Linux X11 background input support was not compiled in");
#endif
#endif
}

OperationResult background_tap_key(const kiseki::platform::target::TargetQuery& target, const std::string& key) {
    if (input_cancelled()) return fail("input cancelled");
    if (key.empty()) {
        return fail("no key specified");
    }

#ifdef _WIN32
    const auto vk = virtual_key_for_name(key);
    if (vk == 0) {
        return fail("unsupported key: " + key);
    }

    return with_resolved_hwnd(target, [&](HWND hwnd) {
        HWND receiver = keyboard_message_target(hwnd);
        if (PostMessageW(receiver, WM_KEYDOWN, vk, key_lparam(vk, false, lower_copy(key) == "numpad-enter")) == 0) {
            return fail("PostMessage key down failed");
        }
        if (PostMessageW(receiver, WM_KEYUP, vk, key_lparam(vk, true, lower_copy(key) == "numpad-enter")) == 0) {
            return fail("PostMessage key up failed");
        }
        return ok("background key input sent");
    });
#elif defined(__APPLE__)
    static_cast<void>(target);
    return mac_background_input_unavailable();
#else
#ifdef KISEKI_HAS_X11
    return with_target_window(target, [&](Display* display, Window window) {
        return send_background_key_x11(display, window, key);
    });
#else
    return fail("Linux X11 background input support was not compiled in");
#endif
#endif
}

OperationResult background_mouse_action(const BackgroundMouseOptions& options) {
    const auto click = lower_copy(options.click);
    if (!supported_mouse_click(click))
        return fail("unsupported mouse click: " + click);
    if (options.click_count < 1 || options.click_interval_ms < 0 || options.hold_ms < 0)
        return fail("click count must be positive and delays non-negative");
    if ((click == "none" || click.find('-') != std::string::npos) && (options.click_count != 1 || options.hold_ms != 0))
        return fail("click count and hold duration require a complete click");
    if (input_cancelled() && !click.ends_with("-up"))
        return fail("input cancelled");
    const auto dash = click.rfind('-');
    const auto button = dash == std::string::npos ? click : click.substr(0, dash);
    if (options.cleanup_only && options.binding && !options.binding->buttons.contains(button))
        return ok("");
    const auto bound = options.binding && !options.binding->window_id.empty();
    const auto target = bound ? kiseki::platform::target::TargetQuery{.window_id = options.binding->window_id}
                              : options.target;
    const auto receiver_id = bound ? options.binding->receiver_window_id : options.receiver_window_id;
    if (bound && !options.receiver_window_id.empty() && options.receiver_window_id != receiver_id)
        return fail("cannot change receiver while a sequence button is held");
    std::string explicit_buttons = options.held_buttons;
    std::replace(explicit_buttons.begin(), explicit_buttons.end(), ',', '+');
    const auto explicit_list = split_keys(explicit_buttons);
    if (!held_buttons_supported(explicit_buttons))
        return fail("unsupported held button: " + options.held_buttons);
#ifdef _WIN32
    return with_resolved_hwnd(target, [&](HWND hwnd) {
        DWORD process_id = 0;
        GetWindowThreadProcessId(hwnd, &process_id);
        if (bound && options.binding->process_id != process_id)
            return fail("bound input window no longer belongs to the original process");
        auto &state = background_mouse_states[hwnd];
        if (state.receiver && !IsWindow(state.receiver))
            state = {};
        POINT point{options.x, options.y};
        if (!receiver_id.empty()) {
            const auto receiver = hwnd_from_id(receiver_id);
            if (!receiver || !IsWindow(*receiver) || (*receiver != hwnd && !IsChild(hwnd, *receiver)))
                return fail("receiver must be the target window or its child");
            if (!state.buttons.empty() && state.receiver != *receiver)
                return fail("cannot change receiver while a button is held");
            state.receiver = *receiver;
        } else if (state.buttons.empty()) {
            // Descend to the actual receiver, retaining it from button down to up.
            POINT local = point;
            HWND receiver = hwnd;
            while (true) {
                const HWND next = mouse_message_target(receiver, local);
                if (next == receiver)
                    break;
                receiver = next;
            }
            state.receiver = receiver;
        }
        if (!state.receiver)
            state.receiver = hwnd;
        if (options.cleanup_only) {
            if (!state.buttons.contains(button))
                return ok("");
            point = state.last;
        } else
            point = map_parent_point_to_receiver(hwnd, state.receiver, {options.x, options.y});
        state.last = point;
        auto mask = [&](const std::string &exclude = "") {
            WPARAM result = 0;
            for (const auto *b : {"left", "right", "middle", "x1", "x2"}) {
                if (b == exclude)
                    continue;
                if (state.buttons.contains(b) ||
                    std::find(explicit_list.begin(), explicit_list.end(), b) != explicit_list.end())
                    result |= std::string{b} == "left"     ? MK_LBUTTON
                              : std::string{b} == "right"  ? MK_RBUTTON
                              : std::string{b} == "middle" ? MK_MBUTTON
                              : std::string{b} == "x1"     ? MK_XBUTTON1
                                                           : MK_XBUTTON2;
            }
            if (native_key_down("shift", "system") || native_key_down("rshift", "system"))
                result |= MK_SHIFT;
            if (native_key_down("ctrl", "system") || native_key_down("rctrl", "system"))
                result |= MK_CONTROL;
            return result;
        };
        auto send_button = [&](bool down, int count) {
            const UINT normal = button == "left"     ? WM_LBUTTONDOWN
                                : button == "right"  ? WM_RBUTTONDOWN
                                : button == "middle" ? WM_MBUTTONDOWN
                                                     : WM_XBUTTONDOWN;
            const UINT up = button == "left"     ? WM_LBUTTONUP
                            : button == "right"  ? WM_RBUTTONUP
                            : button == "middle" ? WM_MBUTTONUP
                                                 : WM_XBUTTONUP;
            const UINT dbl = button == "left"     ? WM_LBUTTONDBLCLK
                             : button == "right"  ? WM_RBUTTONDBLCLK
                             : button == "middle" ? WM_MBUTTONDBLCLK
                                                  : WM_XBUTTONDBLCLK;
            if (down && state.buttons.contains(button)) {
                if (options.binding) {
                    options.binding->window_id = std::to_string(reinterpret_cast<std::uintptr_t>(hwnd));
                    options.binding->receiver_window_id = std::to_string(reinterpret_cast<std::uintptr_t>(state.receiver));
                    options.binding->process_id = process_id;
                }
                return ok("");
            }
            const auto previous = state.buttons;
            if (down)
                state.buttons.insert(button);
            WPARAM flags = mask(down ? "" : button);
            if (button == "x1" || button == "x2")
                flags |= static_cast<WPARAM>(button == "x1" ? XBUTTON1 : XBUTTON2) << 16;
            if (!PostMessageW(state.receiver, down ? (count % 2 == 0 ? dbl : normal) : up, flags,
                              mouse_lparam(point))) {
                state.buttons = previous;
                return fail("PostMessage mouse button failed");
            }
            if (!down)
                state.buttons.erase(button);
            if (options.binding) {
                if (down) {
                    options.binding->window_id = std::to_string(reinterpret_cast<std::uintptr_t>(hwnd));
                    options.binding->receiver_window_id = std::to_string(reinterpret_cast<std::uintptr_t>(state.receiver));
                    options.binding->process_id = process_id;
                    options.binding->buttons.insert(button);
                } else
                    options.binding->buttons.erase(button);
            }
            return ok("");
        };
        if (!options.cleanup_only && !PostMessageW(state.receiver, WM_MOUSEMOVE, mask(), mouse_lparam(point)))
            return fail("PostMessage mouse move failed");
        if (click == "none")
            return ok("background mouse input sent");
        if (click.ends_with("-down") || click.ends_with("-up"))
            return send_button(click.ends_with("-down"), 1);
        if (state.buttons.contains(button))
            return fail("background button is already held; send explicit up before clicking");
        for (int count = 1; count <= options.click_count; ++count) {
            const auto result = send_button(true, count);
            if (!result.ok)
                return result;
            ReleaseStack release;
            release.add(button, [&, count] { return send_button(false, count); });
            const auto finished = release.finish(wait_input_ms(options.hold_ms) ? ok("") : fail("input cancelled"));
            if (!finished.ok)
                return finished;
            if (count < options.click_count && !wait_input_ms(options.click_interval_ms))
                return fail("input cancelled");
        }
        return ok("background mouse input sent");
    }, bound);
#elif defined(__APPLE__)
    return mac_background_input_unavailable();
#elif defined(KISEKI_HAS_X11)
    return with_target_window(target, [&](Display *display, Window window) {
        if (!receiver_id.empty()) {
            try {
                std::size_t consumed = 0;
                const auto receiver = std::stoull(receiver_id, &consumed, 0);
                if (consumed != receiver_id.size() || receiver != window)
                    return fail("X11 receiver must equal the target window; select the intended child with target-window-id");
            } catch (const std::exception&) {
                return fail("invalid X11 receiver window id");
            }
        }
        auto &state = background_mouse_states[window];
        auto &buttons = state.buttons;
        if (!options.cleanup_only) {
            state.x = options.x;
            state.y = options.y;
        }
        const int x = state.x, y = state.y;
        if (options.cleanup_only && !buttons.contains(button))
            return ok("");
        auto mask = [&] {
            unsigned result = 0;
            for (const auto *b : {"left", "middle", "right"})
                if (buttons.contains(b) ||
                    std::find(explicit_list.begin(), explicit_list.end(), b) != explicit_list.end())
                    result |= std::string{b} == "left"     ? Button1Mask
                              : std::string{b} == "middle" ? Button2Mask
                                                           : Button3Mask;
            return result;
        };
        int rx = x, ry = y;
        Window child;
        XTranslateCoordinates(display, window, DefaultRootWindow(display), x, y, &rx, &ry, &child);
        XMotionEvent motion{};
        motion.type = MotionNotify;
        motion.display = display;
        motion.window = window;
        motion.root = DefaultRootWindow(display);
        motion.x = x;
        motion.y = y;
        motion.x_root = rx;
        motion.y_root = ry;
        motion.same_screen = True;
        motion.state = mask();
        if (!options.cleanup_only && !XSendEvent(display, window, True, PointerMotionMask | ButtonMotionMask,
                                                 reinterpret_cast<XEvent *>(&motion)))
            return fail("XSendEvent mouse move failed");
        XFlush(display);
        if (click == "none")
            return ok("background mouse input sent");
        const unsigned b = button == "left"     ? 1
                           : button == "right"  ? 3
                           : button == "middle" ? 2
                           : button == "x1"     ? 8
                                                : 9;
        auto send_button = [&](bool down) {
            if (down && buttons.contains(button)) {
                if (options.binding) {
                    options.binding->window_id = std::to_string(window);
                    options.binding->receiver_window_id = std::to_string(window);
                }
                return ok("");
            }
            XButtonEvent e{};
            e.type = down ? ButtonPress : ButtonRelease;
            e.display = display;
            e.window = window;
            e.root = DefaultRootWindow(display);
            e.x = x;
            e.y = y;
            e.x_root = rx;
            e.y_root = ry;
            e.same_screen = True;
            e.button = b;
            e.state = mask();
            if (!XSendEvent(display, window, True, down ? ButtonPressMask : ButtonReleaseMask,
                            reinterpret_cast<XEvent *>(&e)))
                return fail("XSendEvent mouse button failed");
            if (down)
                buttons.insert(button);
            else
                buttons.erase(button);
            if (options.binding) {
                if (down) {
                    options.binding->window_id = std::to_string(window);
                    options.binding->receiver_window_id = std::to_string(window);
                    options.binding->buttons.insert(button);
                } else
                    options.binding->buttons.erase(button);
            }
            XFlush(display);
            return ok("");
        };
        if (click.ends_with("-down") || click.ends_with("-up"))
            return send_button(click.ends_with("-down"));
        if (buttons.contains(button))
            return fail("background button is already held; send explicit up before clicking");
        for (int count = 0; count < options.click_count; ++count) {
            auto result = send_button(true);
            if (!result.ok)
                return result;
            ReleaseStack release;
            release.add(button, [&] { return send_button(false); });
            result = release.finish(wait_input_ms(options.hold_ms) ? ok("") : fail("input cancelled"));
            if (!result.ok)
                return result;
            if (count + 1 < options.click_count && !wait_input_ms(options.click_interval_ms))
                return fail("input cancelled");
        }
        return ok("background mouse input sent");
    });
#else
    return fail("Linux X11 background input support was not compiled in");
#endif
}
OperationResult background_mouse_drag(const BackgroundDragOptions& options) {
    const auto timing =
        validate_drag_timing(options.points, options.step_delay_ms, options.start_hold_ms, options.end_hold_ms);
    if (!timing.ok)
        return timing;
    const auto button = lower_copy(options.button);
    if (button != "left" && button != "right" && button != "middle" && button != "x1" &&
        button != "x2")
        return fail("unsupported drag button: " + button);
    const auto resolved = kiseki::platform::target::resolve_window(options.target);
    if (!resolved.ok)
        return fail(resolved.error);
    const kiseki::platform::target::TargetQuery target{.window_id = resolved.window.id};
    bool borrowed = false;
#ifdef _WIN32
    if (const auto hwnd = hwnd_from_id(resolved.window.id)) {
        const auto found = background_mouse_states.find(*hwnd);
        borrowed = found != background_mouse_states.end() && found->second.buttons.contains(button);
    }
#elif defined(KISEKI_HAS_X11)
    if (const auto parsed = parse_x11_window_id(resolved.window.id)) {
        const auto found = background_mouse_states.find(*parsed);
        borrowed = found != background_mouse_states.end() && found->second.buttons.contains(button);
    }
#endif
    BackgroundMouseOptions mouse{target, options.points.front().x, options.points.front().y, button + "-down"};
    mouse.binding = std::make_shared<BackgroundMouseBinding>();
    auto result = background_mouse_action(mouse);
    if (!result.ok)
        return result;
    ReleaseStack release;
    if (!borrowed)
        release.add(button, [&] {
            mouse.click = button + "-up";
            mouse.cleanup_only = true;
            return background_mouse_action(mouse);
        });
    if (!wait_input_ms(options.start_hold_ms))
        return release.finish(fail("input cancelled"));
    const auto start = std::chrono::steady_clock::now();
    const bool timed = options.points.front().time_ms >= 0;
    for (std::size_t index = 1; index < options.points.size(); ++index) {
        const auto offset =
            timed ? options.points[index].time_ms : static_cast<std::int64_t>(options.step_delay_ms) * (index - 1);
        if (!wait_until_input(start + std::chrono::milliseconds(offset)))
            return release.finish(fail("input cancelled"));
        mouse.x = options.points[index].x;
        mouse.y = options.points[index].y;
        mouse.click = "none";
        result = background_mouse_action(mouse);
        if (!result.ok)
            return release.finish(result);
    }
    if (!timed && !wait_until_input(start + std::chrono::milliseconds(static_cast<std::int64_t>(options.step_delay_ms) *
                                                                      (options.points.size() - 1))))
        return release.finish(fail("input cancelled"));
    if (!wait_input_ms(options.end_hold_ms))
        return release.finish(fail("input cancelled"));
    return release.finish(ok("background mouse drag sent"));
}
OperationResult synchronize_input() {
#ifdef __APPLE__
    if (mac_input_state)
        return mac_input_state->synchronize();
#endif
    return ok("");
}
        }

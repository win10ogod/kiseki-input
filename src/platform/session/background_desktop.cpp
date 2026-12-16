#include "platform/session/background_desktop.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "platform/capture/screenshot.hpp"
#include "platform/input/input.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef KISEKI_HAS_X11
#include <X11/Xlib.h>
#endif
#endif

namespace kiseki::platform::session {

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

// Require strict display syntax ":<positive-integer>" (reject :0 live desktop,
// screen suffixes, and arbitrary path/control characters).
bool valid_display(const std::string& display) {
    if (display.size() < 2 || display.size() > 6 || display[0] != ':') {
        return false;
    }
    if (display[1] < '1' || display[1] > '9') {
        return false;
    }
    return std::all_of(display.begin() + 1, display.end(), [](char c) {
        return c >= '0' && c <= '9';
    });
}

std::string display_number(const std::string& display) {
    return display.size() > 1 ? display.substr(1) : "";
}

std::filesystem::path state_directory_or_default(const std::filesystem::path& requested) {
    return requested.empty() ? default_state_directory() : requested;
}

std::filesystem::path pid_file_for(const std::filesystem::path& state_directory, const std::string& display) {
    return state_directory / ("xvfb_" + display_number(display) + ".pid");
}

std::filesystem::path auth_file_for(const std::filesystem::path& state_directory, const std::string& display) {
    return state_directory / ("xvfb_" + display_number(display) + ".Xauthority");
}

std::filesystem::path lock_file_for(const std::filesystem::path& state_directory, const std::string& display) {
    return state_directory / ("xvfb_" + display_number(display) + ".lock");
}

#ifndef _WIN32
std::mutex& env_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::filesystem::path find_executable_on_path(const std::string& name) {
    const char* path = std::getenv("PATH");
    if (path == nullptr) {
        return {};
    }

    std::string current;
    std::istringstream stream{path};
    while (std::getline(stream, current, ':')) {
        if (current.empty() || current.front() != '/') {
            continue;
        }
        const auto candidate = std::filesystem::path{current} / name;
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
    }
    return {};
}

bool command_available(const std::string& name) {
    return !find_executable_on_path(name).empty();
}

bool ensure_secure_state_directory(const std::filesystem::path& directory, std::string& error) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        error = "failed to create background desktop state directory: " + ec.message();
        return false;
    }
    struct stat st {};
    if (lstat(directory.c_str(), &st) != 0) {
        error = std::string{"failed to inspect state directory: "} + std::strerror(errno);
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        error = "background desktop state path is not a real directory";
        return false;
    }
    if (st.st_uid != geteuid()) {
        error = "background desktop state directory is not owned by the current user";
        return false;
    }
    if ((st.st_mode & 0777) != 0700 && chmod(directory.c_str(), 0700) != 0) {
        error = std::string{"failed to secure background desktop state directory permissions: "} + std::strerror(errno);
        return false;
    }
    if (lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0700) {
        error = "background desktop state directory failed ownership/permission verification";
        return false;
    }
    return true;
}

struct StateLock {
    int fd = -1;
    StateLock(const StateLock&) = delete;
    StateLock& operator=(const StateLock&) = delete;
    explicit StateLock(const std::filesystem::path& path) {
        fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            while (flock(fd, LOCK_EX) != 0) {
                if (errno == EINTR) continue;
                close(fd);
                fd = -1;
                break;
            }
        }
    }
    ~StateLock() {
        if (fd >= 0) close(fd);
    }
    bool locked() const { return fd >= 0; }
};

struct ProcessMetadata {
    pid_t pid = 0;
    std::uint64_t start_time = 0;
};

std::optional<std::pair<std::string, std::uint64_t>> read_proc_identity(pid_t pid) {
#ifdef __linux__
    if (pid <= 0) return std::nullopt;
    std::ifstream stat_file{"/proc/" + std::to_string(pid) + "/stat"};
    std::string line;
    if (!std::getline(stat_file, line)) {
        return std::nullopt;
    }
    const auto open_paren = line.find('(');
    const auto close_paren = line.rfind(')');
    if (open_paren == std::string::npos || close_paren == std::string::npos || close_paren <= open_paren) {
        return std::nullopt;
    }
    const std::string comm = line.substr(open_paren + 1, close_paren - open_paren - 1);
    std::istringstream rest{line.substr(close_paren + 2)};
    std::string field;
    // Field 3 is state; field 22 is starttime (20th token after ')').
    for (int idx = 3; idx <= 22; ++idx) {
        if (!(rest >> field)) return std::nullopt;
    }
    try {
        return std::make_pair(comm, std::stoull(field));
    } catch (...) {
        return std::nullopt;
    }
#else
    (void)pid;
    return std::nullopt;
#endif
}

bool process_alive_matching(const ProcessMetadata& meta) {
    if (meta.pid <= 0) return false;
    if (kill(meta.pid, 0) != 0) return false;
#ifdef __linux__
    const auto identity = read_proc_identity(meta.pid);
    if (!identity) return false;
    if (identity->first != "Xvfb") return false;
    if (meta.start_time != 0 && identity->second != meta.start_time) return false;
#endif
    return true;
}

bool wait_until_process_exits(const ProcessMetadata& meta, int attempts, std::chrono::milliseconds delay) {
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (!process_alive_matching(meta)) {
            return true;
        }
        std::this_thread::sleep_for(delay);
    }
    return !process_alive_matching(meta);
}

std::optional<ProcessMetadata> read_pid_file(const std::filesystem::path& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    char buf[128]{};
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return std::nullopt;
    std::istringstream stream{std::string(buf, static_cast<std::size_t>(n))};
    long long raw_pid = 0;
    std::uint64_t start_time = 0;
    if (!(stream >> raw_pid) || raw_pid <= 0 || raw_pid > std::numeric_limits<pid_t>::max()) {
        return std::nullopt;
    }
    stream >> start_time;
    return ProcessMetadata{
        .pid = static_cast<pid_t>(raw_pid),
        .start_time = start_time,
    };
}

bool write_private_file_atomic(const std::filesystem::path& target, std::string_view content, std::string& error) {
    auto tmpl = (target.parent_path() / (target.filename().string() + ".XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = mkstemp(buf.data());
    if (fd < 0) {
        error = std::string{"failed to create private temp file: "} + std::strerror(errno);
        return false;
    }
    const std::filesystem::path temp_path{buf.data()};
    fchmod(fd, 0600);
    std::size_t written_total = 0;
    bool ok_write = true;
    while (written_total < content.size()) {
        const ssize_t n = write(fd, content.data() + written_total, content.size() - written_total);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok_write = false;
            break;
        }
        written_total += static_cast<std::size_t>(n);
    }
    if (ok_write && fsync(fd) != 0) ok_write = false;
    if (close(fd) != 0) ok_write = false;
    if (!ok_write) {
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        error = "failed to write private state file";
        return false;
    }
    std::error_code ec;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(target, ec))) {
        std::filesystem::remove(temp_path, ec);
        error = "refusing to overwrite symlink state file";
        return false;
    }
    if (rename(temp_path.c_str(), target.c_str()) != 0) {
        const int saved = errno;
        std::filesystem::remove(temp_path, ec);
        error = std::string{"failed to install private state file: "} + std::strerror(saved);
        return false;
    }
    return true;
}

void append_be16(std::string& out, std::uint16_t value) {
    out.push_back(static_cast<char>((value >> 8) & 0xff));
    out.push_back(static_cast<char>(value & 0xff));
}

void append_xauth_entry(
    std::string& out,
    std::uint16_t family,
    std::string_view address,
    std::string_view number,
    std::string_view cookie) {
    constexpr std::string_view kProto = "MIT-MAGIC-COOKIE-1";
    append_be16(out, family);
    append_be16(out, static_cast<std::uint16_t>(address.size()));
    out.append(address);
    append_be16(out, static_cast<std::uint16_t>(number.size()));
    out.append(number);
    append_be16(out, static_cast<std::uint16_t>(kProto.size()));
    out.append(kProto);
    append_be16(out, static_cast<std::uint16_t>(cookie.size()));
    out.append(cookie);
}

bool create_xauthority_file(const std::filesystem::path& auth_path, const std::string& display, std::string& error) {
    std::array<char, 16> cookie{};
    const int urandom = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (urandom < 0) {
        error = "failed to open /dev/urandom for Xauthority cookie";
        return false;
    }
    std::size_t got = 0;
    while (got < cookie.size()) {
        const ssize_t n = read(urandom, cookie.data() + got, cookie.size() - got);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(urandom);
            error = "failed to generate Xauthority cookie";
            return false;
        }
        got += static_cast<std::size_t>(n);
    }
    close(urandom);

    char host_buf[256]{};
    std::string hostname;
    if (gethostname(host_buf, sizeof(host_buf) - 1) == 0) {
        host_buf[sizeof(host_buf) - 1] = '\0';
        hostname = host_buf;
    }

    const std::string number = display_number(display);
    const std::string_view cookie_view(cookie.data(), cookie.size());
    std::string payload;
    if (!hostname.empty()) {
        append_xauth_entry(payload, 256 /* FamilyLocal */, hostname, number, cookie_view);
    }
    append_xauth_entry(payload, 65535 /* FamilyWild */, "", number, cookie_view);
    return write_private_file_atomic(auth_path, payload, error);
}

void close_extra_fds(int keep_fd = -1) {
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 4096) max_fd = 1024;
    for (int fd = 3; fd < static_cast<int>(max_fd); ++fd) {
        if (fd != keep_fd) {
            close(fd);
        }
    }
}

void redirect_stdio_to_null() {
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0) {
        return;
    }
    dup2(null_fd, STDIN_FILENO);
    dup2(null_fd, STDOUT_FILENO);
    dup2(null_fd, STDERR_FILENO);
    if (null_fd > STDERR_FILENO) {
        close(null_fd);
    }
}

class ScopedDisplay {
public:
    ScopedDisplay(const std::string& display, const std::filesystem::path& auth_path)
        : lock_{env_mutex()} {
        const char* prev_display = std::getenv("DISPLAY");
        if (prev_display != nullptr) {
            had_old_display_ = true;
            old_display_ = prev_display;
        }
        const char* prev_auth = std::getenv("XAUTHORITY");
        if (prev_auth != nullptr) {
            had_old_auth_ = true;
            old_auth_ = prev_auth;
        }
        active_ = (setenv("DISPLAY", display.c_str(), 1) == 0);
        if (active_ && !auth_path.empty()) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(auth_path, ec)) {
                set_auth_ = (setenv("XAUTHORITY", auth_path.c_str(), 1) == 0);
            }
        }
    }

    ScopedDisplay(const ScopedDisplay&) = delete;
    ScopedDisplay& operator=(const ScopedDisplay&) = delete;

    ~ScopedDisplay() {
        if (set_auth_) {
            if (had_old_auth_) {
                setenv("XAUTHORITY", old_auth_.c_str(), 1);
            } else {
                unsetenv("XAUTHORITY");
            }
        }
        if (active_) {
            if (had_old_display_) {
                setenv("DISPLAY", old_display_.c_str(), 1);
            } else {
                unsetenv("DISPLAY");
            }
        }
    }

    bool active() const {
        return active_;
    }

private:
    std::unique_lock<std::mutex> lock_;
    bool had_old_display_ = false;
    std::string old_display_;
    bool had_old_auth_ = false;
    std::string old_auth_;
    bool set_auth_ = false;
    bool active_ = false;
};

#ifdef KISEKI_HAS_X11
bool wait_for_display(
    const std::string& display,
    const std::filesystem::path& auth_path,
    const ProcessMetadata& xvfb_meta) {
    ScopedDisplay scoped{display, auth_path};
    if (!scoped.active()) return false;
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (!process_alive_matching(xvfb_meta)) {
            return false;
        }
        Display* xdisplay = XOpenDisplay(display.c_str());
        if (xdisplay != nullptr) {
            XCloseDisplay(xdisplay);
            return process_alive_matching(xvfb_meta);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    return false;
}
#endif
#endif

std::string unsupported_message() {
#ifdef _WIN32
    return "Linux background desktop requires a Linux host with X11/Xvfb; Windows uses selected-window background screenshots";
#else
#ifndef KISEKI_HAS_X11
    return "Linux background desktop requires a build with X11 support";
#else
    return "";
#endif
#endif
}

}

bool background_desktop_available() {
#ifdef _WIN32
    return false;
#else
#ifdef KISEKI_HAS_X11
    return command_available("Xvfb");
#else
    return false;
#endif
#endif
}

std::filesystem::path default_state_directory() {
#ifdef _WIN32
    const char* temp = std::getenv("TEMP");
    return std::filesystem::path{temp != nullptr ? temp : "."} / "kiseki-input" / "background-desktops";
#else
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && runtime[0] == '/') {
        return std::filesystem::path{runtime} / "kiseki-input" / "background-desktops";
    }
    return std::filesystem::temp_directory_path() /
           ("kiseki-input-" + std::to_string(static_cast<unsigned long long>(geteuid()))) /
           "background-desktops";
#endif
}

BackgroundDesktopStatus background_desktop_status(const BackgroundDesktopStatusOptions& options) {
    BackgroundDesktopStatus status;
    status.display = options.display;
    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        status.state = "unsupported";
        status.message = unsupported;
        return status;
    }
    status.supported = true;
    if (!valid_display(options.display)) {
        status.state = "invalid-display";
        status.message = "background desktop display must look like :99";
        return status;
    }

#ifndef _WIN32
    const auto state_dir = state_directory_or_default(options.state_directory);
    status.pid_file = pid_file_for(state_dir, options.display);
    const auto auth_file = auth_file_for(state_dir, options.display);
    const auto meta = read_pid_file(status.pid_file);
    if (meta) {
        status.pid = static_cast<long long>(meta->pid);
        status.process_alive = (kill(meta->pid, 0) == 0 || errno == EPERM);
        if (status.process_alive) {
            if (const auto identity = read_proc_identity(meta->pid)) {
                status.process_name = identity->first;
            }
        }
    }

#ifdef KISEKI_HAS_X11
    {
        ScopedDisplay scoped{options.display, auth_file};
        if (Display* xdisplay = XOpenDisplay(options.display.c_str())) {
            const int screen = DefaultScreen(xdisplay);
            status.display_reachable = true;
            status.width = DisplayWidth(xdisplay, screen);
            status.height = DisplayHeight(xdisplay, screen);
            status.depth = DefaultDepth(xdisplay, screen);
            XCloseDisplay(xdisplay);
        }
    }
#endif

    const bool owned = meta && process_alive_matching(*meta);
    if (owned && status.display_reachable) {
        status.state = "running";
        status.message = "background desktop " + options.display + " is running (Xvfb pid " +
                         std::to_string(status.pid) + ")";
    } else if (owned) {
        status.state = "unresponsive";
        status.message = "Xvfb pid " + std::to_string(status.pid) + " is alive but display " + options.display +
                         " does not accept connections";
    } else if (meta) {
        status.state = "stale-pid-file";
        status.message = "pid file " + status.pid_file.string() + " names pid " + std::to_string(status.pid) +
                         (status.process_alive ? ", which is now '" + status.process_name + "', not Xvfb"
                                               : ", which is not running");
    } else if (status.display_reachable) {
        status.state = "foreign-server";
        status.message = "an X server answers on " + options.display +
                         " but it was not started by kiseki background desktop start with this state directory";
    } else {
        status.state = "not-running";
        status.message = "background desktop " + options.display + " is not running";
    }
    return status;
#else
    status.state = "unsupported";
    status.message = unsupported;
    return status;
#endif
}

OperationResult start_background_desktop(const BackgroundDesktopStartOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }
    if (options.width <= 0 || options.height <= 0 || options.depth <= 0) {
        return fail("background desktop width, height, and depth must be positive");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    const auto xvfb_path = find_executable_on_path("Xvfb");
    if (xvfb_path.empty()) {
        return fail("Xvfb was not found on PATH");
    }

    const auto state_directory = state_directory_or_default(options.state_directory);
    std::string dir_error;
    if (!ensure_secure_state_directory(state_directory, dir_error)) {
        return fail(dir_error);
    }

    StateLock lock{lock_file_for(state_directory, options.display)};
    if (!lock.locked()) {
        return fail("failed to acquire background desktop state lock");
    }

    const auto pid_file = pid_file_for(state_directory, options.display);
    const auto auth_file = auth_file_for(state_directory, options.display);
    if (const auto existing = read_pid_file(pid_file); existing && process_alive_matching(*existing)) {
        return ok("background desktop already running on " + options.display);
    }

    std::string auth_error;
    if (!create_xauthority_file(auth_file, options.display, auth_error)) {
        return fail(auth_error);
    }

    // Prepare all strings before fork() to avoid async-signal-unsafe allocations in the child.
    const std::string xvfb_bin = xvfb_path.string();
    const std::string screen = std::to_string(options.width) + "x" +
                               std::to_string(options.height) + "x" +
                               std::to_string(options.depth);
    const std::string auth_arg = auth_file.string();

    int pid_pipe[2]{-1, -1};
    if (pipe(pid_pipe) != 0) {
        return fail(std::string{"pipe failed: "} + std::strerror(errno));
    }
    fcntl(pid_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(pid_pipe[1], F_SETFD, FD_CLOEXEC);

    // Double-fork so Xvfb is reparented cleanly and never becomes a zombie in this process.
    const pid_t first = fork();
    if (first < 0) {
        const int saved = errno;
        close(pid_pipe[0]);
        close(pid_pipe[1]);
        return fail(std::string{"fork failed: "} + std::strerror(saved));
    }
    if (first == 0) {
        close(pid_pipe[0]);
        if (setsid() < 0) {
            _exit(127);
        }
        const pid_t grandchild = fork();
        if (grandchild < 0) {
            _exit(127);
        }
        if (grandchild > 0) {
            static_cast<void>(write(pid_pipe[1], &grandchild, sizeof(grandchild)));
            close(pid_pipe[1]);
            _exit(0);
        }
        close(pid_pipe[1]);
        close_extra_fds();
        redirect_stdio_to_null();
        char* const argv[] = {
            const_cast<char*>(xvfb_bin.c_str()),
            const_cast<char*>(options.display.c_str()),
            const_cast<char*>("-screen"),
            const_cast<char*>("0"),
            const_cast<char*>(screen.c_str()),
            const_cast<char*>("-nolisten"),
            const_cast<char*>("tcp"),
            const_cast<char*>("-noreset"),
            const_cast<char*>("-auth"),
            const_cast<char*>(auth_arg.c_str()),
            nullptr,
        };
        execv(xvfb_bin.c_str(), argv);
        _exit(127);
    }

    close(pid_pipe[1]);
    pid_t xvfb_pid = 0;
    const ssize_t got_pid = read(pid_pipe[0], &xvfb_pid, sizeof(xvfb_pid));
    close(pid_pipe[0]);
    int status = 0;
    while (waitpid(first, &status, 0) < 0 && errno == EINTR) {}
    if (got_pid != static_cast<ssize_t>(sizeof(xvfb_pid)) || xvfb_pid <= 0) {
        std::error_code ec;
        std::filesystem::remove(auth_file, ec);
        return fail("failed to launch detached Xvfb process");
    }

    // Brief yield so /proc/<pid>/stat reflects Xvfb after execv.
    ProcessMetadata meta{.pid = xvfb_pid, .start_time = 0};
    for (int wait_i = 0; wait_i < 20; ++wait_i) {
        if (const auto id = read_proc_identity(xvfb_pid); id && id->first == "Xvfb") {
            meta.start_time = id->second;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }

#ifdef KISEKI_HAS_X11
    if (!wait_for_display(options.display, auth_file, meta)) {
        if (process_alive_matching(meta)) {
            kill(meta.pid, SIGTERM);
        }
        std::error_code ec;
        std::filesystem::remove(pid_file, ec);
        std::filesystem::remove(auth_file, ec);
        return fail("Xvfb started but the authenticated background DISPLAY did not become available");
    }
#endif

    std::string pid_error;
    const std::string pid_payload = std::to_string(meta.pid) + " " + std::to_string(meta.start_time) + "\n";
    if (!write_private_file_atomic(pid_file, pid_payload, pid_error)) {
        if (process_alive_matching(meta)) {
            kill(meta.pid, SIGTERM);
        }
        std::error_code ec;
        std::filesystem::remove(auth_file, ec);
        return fail(pid_error);
    }

    return ok("background desktop started on " + options.display);
#else
    return fail(unsupported);
#endif
}

OperationResult stop_background_desktop(const BackgroundDesktopStopOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    const auto state_directory = state_directory_or_default(options.state_directory);
    std::string dir_error;
    if (!std::filesystem::exists(state_directory)) {
        return ok("background desktop was not running on " + options.display);
    }
    if (!ensure_secure_state_directory(state_directory, dir_error)) {
        return fail(dir_error);
    }

    StateLock lock{lock_file_for(state_directory, options.display)};
    const auto pid_file = pid_file_for(state_directory, options.display);
    const auto auth_file = auth_file_for(state_directory, options.display);
    const auto meta = read_pid_file(pid_file);
    std::error_code error_code;
    if (!meta) {
        std::filesystem::remove(auth_file, error_code);
        return ok("background desktop was not running on " + options.display);
    }
    if (!process_alive_matching(*meta)) {
        std::filesystem::remove(pid_file, error_code);
        std::filesystem::remove(auth_file, error_code);
        return ok("background desktop was not running on " + options.display + "; removed stale pid file " +
                  pid_file.string() + " (pid " + std::to_string(meta->pid) + " is not a running Xvfb)");
    }
    if (kill(meta->pid, SIGTERM) != 0 && errno != ESRCH) {
        return fail(std::string{"failed to stop Xvfb: "} + std::strerror(errno));
    }
    if (!wait_until_process_exits(*meta, 20, std::chrono::milliseconds{50})) {
        if (process_alive_matching(*meta) && kill(meta->pid, SIGKILL) != 0 && errno != ESRCH) {
            return fail(std::string{"failed to force-stop Xvfb: "} + std::strerror(errno));
        }
        if (!wait_until_process_exits(*meta, 20, std::chrono::milliseconds{50})) {
            return fail("Xvfb did not exit after stop request");
        }
    }
    std::filesystem::remove(pid_file, error_code);
    std::filesystem::remove(auth_file, error_code);
    return ok("background desktop stopped on " + options.display);
#else
    return fail(unsupported);
#endif
}

OperationResult launch_in_background_desktop(const BackgroundDesktopLaunchOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }
    if (options.command.empty()) {
        return fail("background desktop launch requires --command");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    const auto auth_file = auth_file_for(state_directory_or_default(options.state_directory), options.display);
    std::error_code ec;
    const bool has_auth = std::filesystem::is_regular_file(auth_file, ec);
    const std::string auth_str = has_auth ? auth_file.string() : "";

    int pid_pipe[2]{-1, -1};
    if (pipe(pid_pipe) != 0) {
        return fail(std::string{"pipe failed: "} + std::strerror(errno));
    }
    fcntl(pid_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(pid_pipe[1], F_SETFD, FD_CLOEXEC);

    const pid_t first = fork();
    if (first < 0) {
        const int saved = errno;
        close(pid_pipe[0]);
        close(pid_pipe[1]);
        return fail(std::string{"fork failed: "} + std::strerror(saved));
    }
    if (first == 0) {
        close(pid_pipe[0]);
        if (setsid() < 0) {
            _exit(127);
        }
        const pid_t grandchild = fork();
        if (grandchild < 0) {
            _exit(127);
        }
        if (grandchild > 0) {
            static_cast<void>(write(pid_pipe[1], &grandchild, sizeof(grandchild)));
            close(pid_pipe[1]);
            _exit(0);
        }
        close(pid_pipe[1]);
        close_extra_fds();
        // Keep native Wayland clients on the requested X11 desktop.
        unsetenv("WAYLAND_DISPLAY");
        unsetenv("WAYLAND_SOCKET");
        setenv("XDG_SESSION_TYPE", "x11", 1);
        setenv("DISPLAY", options.display.c_str(), 1);
        if (has_auth) {
            setenv("XAUTHORITY", auth_str.c_str(), 1);
        }
        redirect_stdio_to_null();
        char* const argv[] = {
            const_cast<char*>("sh"),
            const_cast<char*>("-c"),
            const_cast<char*>(options.command.c_str()),
            nullptr,
        };
        execv("/bin/sh", argv);
        _exit(127);
    }

    close(pid_pipe[1]);
    pid_t launched_pid = 0;
    const ssize_t got_pid = read(pid_pipe[0], &launched_pid, sizeof(launched_pid));
    close(pid_pipe[0]);
    int status = 0;
    while (waitpid(first, &status, 0) < 0 && errno == EINTR) {}
    if (got_pid != static_cast<ssize_t>(sizeof(launched_pid)) || launched_pid <= 0) {
        return fail("failed to launch detached command in background desktop");
    }
    return ok("launched command in background desktop with pid " + std::to_string(launched_pid));
#else
    return fail(unsupported);
#endif
}

CaptureResult screenshot_background_desktop(const BackgroundDesktopScreenshotOptions& options) {
    if (!valid_display(options.display)) {
        return fail_capture(options.output_path, "background desktop display must look like :99 (positive display number, not :0)");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail_capture(options.output_path, unsupported);
    }

#ifndef _WIN32
    // Capture only the isolated display with its private Xauthority cookie: never
    // fall back to $DISPLAY or the Wayland portal, which would capture the real desktop.
    ScopedDisplay display{options.display, auth_file_for(state_directory_or_default(options.state_directory), options.display)};
    if (!display.active()) {
        return fail_capture(options.output_path, "failed to select background DISPLAY");
    }
    auto result = kiseki::platform::capture::capture_x11_display_image(options.display, options.output_path);
    if (!result.ok && result.error.rfind("XOpenDisplay failed", 0) == 0) {
        result.error = "background desktop " + options.display + " is not reachable: " + result.error +
                       "; check `kiseki background desktop status --display " + options.display +
                       "` or start it with `kiseki background desktop start --display " + options.display + "`";
    }
    return result;
#else
    return fail_capture(options.output_path, unsupported);
#endif
}

OperationResult text_background_desktop(const BackgroundDesktopTextOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    ScopedDisplay display{options.display, auth_file_for(state_directory_or_default(options.state_directory), options.display)};
    if (!display.active()) {
        return fail("failed to select background DISPLAY");
    }
    return kiseki::platform::input::type_text(options.text);
#else
    return fail(unsupported);
#endif
}

OperationResult key_background_desktop(const BackgroundDesktopKeyOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    ScopedDisplay display{options.display, auth_file_for(state_directory_or_default(options.state_directory), options.display)};
    if (!display.active()) {
        return fail("failed to select background DISPLAY");
    }
    return kiseki::platform::input::tap_key(options.key, "system");
#else
    return fail(unsupported);
#endif
}

OperationResult mouse_background_desktop(const BackgroundDesktopMouseOptions& options) {
    if (!valid_display(options.display)) {
        return fail("background desktop display must look like :99 (positive display number, not :0)");
    }

    const auto unsupported = unsupported_message();
    if (!unsupported.empty()) {
        return fail(unsupported);
    }

#ifndef _WIN32
    ScopedDisplay display{options.display, auth_file_for(state_directory_or_default(options.state_directory), options.display)};
    if (!display.active()) {
        return fail("failed to select background DISPLAY");
    }
    return kiseki::platform::input::mouse_action(kiseki::platform::input::MouseOptions{
        .dx = 0,
        .dy = 0,
        .x = options.x,
        .y = options.y,
        .absolute = true,
        .backend = "system",
        .click = options.click,
    });
#else
    return fail(unsupported);
#endif
}

}

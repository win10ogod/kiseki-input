#include "platform/permissions/permissions.hpp"

#include <cstdlib>
#include <string>
#include <utility>

#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace kiseki::platform::permissions {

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

#ifdef __APPLE__
bool open_settings_url(const char* url) {
    char* const argv[] = {
        const_cast<char*>("/usr/bin/open"),
        const_cast<char*>(url),
        nullptr,
    };
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return false;
    }
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    const int launched = posix_spawn(&pid, "/usr/bin/open", &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (launched != 0) {
        return false;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string permission_message(const char* name, bool granted, bool prompt, bool open_settings, bool opened) {
    std::string message = "macOS ";
    message += name;
    message += " permission: ";
    message += granted ? "granted" : "not granted";
    if (!granted && prompt) {
        message += "; prompt requested";
    }
    if (!granted && open_settings) {
        message += opened ? "; System Settings opened" : "; failed to open System Settings";
    }
    if (!granted) {
        message += "; rerun from the same GUI app/terminal after approving";
    }
    return message;
}
#endif

} // namespace

OperationResult request_macos_screen_recording(bool prompt, bool open_settings) {
#ifdef __APPLE__
    bool granted = CGPreflightScreenCaptureAccess();
    if (!granted && prompt) {
        granted = CGRequestScreenCaptureAccess();
    }
    bool opened = false;
    if (!granted && open_settings) {
        opened = open_settings_url("x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture");
    }
    return ok(permission_message("Screen Recording", granted, prompt, open_settings, opened));
#else
    (void)prompt;
    (void)open_settings;
    return fail("macOS Screen Recording permission helper is only available on macOS");
#endif
}

OperationResult request_macos_accessibility(bool prompt, bool open_settings) {
#ifdef __APPLE__
    bool granted = AXIsProcessTrusted();
    if (!granted && prompt) {
        const void* keys[] = {kAXTrustedCheckOptionPrompt};
        const void* values[] = {kCFBooleanTrue};
        CFDictionaryRef options = CFDictionaryCreate(
            kCFAllocatorDefault,
            keys,
            values,
            1,
            &kCFCopyStringDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        granted = AXIsProcessTrustedWithOptions(options);
        if (options != nullptr) {
            CFRelease(options);
        }
    }
    bool opened = false;
    if (!granted && open_settings) {
        opened = open_settings_url("x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility");
    }
    return ok(permission_message("Accessibility", granted, prompt, open_settings, opened));
#else
    (void)prompt;
    (void)open_settings;
    return fail("macOS Accessibility permission helper is only available on macOS");
#endif
}

}

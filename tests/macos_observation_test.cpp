#include <ApplicationServices/ApplicationServices.h>
#include <catch2/catch_test_macros.hpp>
#include <unistd.h>

#include "platform/target/target.hpp"

namespace {
bool screen_access = false;
bool fake_screen_access() { return screen_access; }
bool fake_trusted() { return true; }

// Use real CF objects as distinct handles. No AX queries go to a live application.
AXUIElementRef draft = nullptr;
AXUIElementRef draft_two = nullptr;
AXError fake_attribute(AXUIElementRef element, CFStringRef name, CFTypeRef* value) {
    if (CFEqual(name, kAXWindowsAttribute) || CFEqual(name, kAXChildrenAttribute)) {
        const void* windows[] = {draft, draft_two};
        *value = CFArrayCreate(nullptr, windows, 2, &kCFTypeArrayCallBacks);
    } else if (CFEqual(name, kAXTitleAttribute)) {
        *value = CFRetain(element == draft ? CFSTR("Draft") : CFSTR("Draft 2"));
    } else {
        return kAXErrorAttributeUnsupported;
    }
    return kAXErrorSuccess;
}
AXError fake_count(AXUIElementRef element, CFStringRef, CFIndex* count) {
    *count = element == draft ? 1 : 0;
    return kAXErrorSuccess;
}
}

namespace kiseki::platform::target {
ResolveResult fake_resolve(const TargetQuery& query) {
    if (!screen_access) return {.ok = false, .error = "no matching window"};
    return {.ok = true, .code = 0, .window = {.id = "0x42", .title = query.title, .pid = static_cast<std::uint32_t>(getpid())}};
}
}

// Exercise the same permission and AX boundaries as the CLI, without prompts or capture.
#define resolve_window fake_resolve
#define CGPreflightScreenCaptureAccess fake_screen_access
#define CGRequestScreenCaptureAccess fake_screen_access
#include "../src/platform/capture/screenshot.cpp"
#undef CGRequestScreenCaptureAccess
#undef CGPreflightScreenCaptureAccess
#define AXIsProcessTrusted fake_trusted
#define AXUIElementCopyAttributeValue fake_attribute
#define AXUIElementGetAttributeValueCount fake_count
#include "../src/platform/observe/ui_observation.cpp"
#undef AXUIElementGetAttributeValueCount
#undef AXUIElementCopyAttributeValue
#undef AXIsProcessTrusted
#undef resolve_window

TEST_CASE("Window capture reports denied Screen Recording before matching a redacted title") {
    screen_access = false;
    const auto result = kiseki::platform::capture::capture_window_bmp({.title = "Draft 2"}, "window.png");
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.code == 2);
    REQUIRE(result.error.find("Screen Recording") != std::string::npos);
}

TEST_CASE("AX prefers a full title match and reports hidden descendants without dropping siblings") {
    using namespace kiseki::platform::observe;
    screen_access = true;
    static const CFPtr<AXUIElementRef> first{AXUIElementCreateApplication(getpid())};
    static const CFPtr<AXUIElementRef> second{AXUIElementCreateSystemWide()};
    REQUIRE(first.get() != nullptr);
    REQUIRE(second.get() != nullptr);
    draft = first.get();
    draft_two = second.get();
    const auto result = observe_ui({.target = {.title = "Editor - Draft 2"}, .provider = "ax", .max_depth = 1});
    REQUIRE(result.ok);
    REQUIRE(result.elements.size() == 3);
    REQUIRE(result.elements.front().title == "Draft 2");
    REQUIRE(result.truncated);
}

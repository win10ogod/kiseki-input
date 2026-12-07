#include "platform/capture/mac_capture.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "platform/capture/bitmap_writer.hpp"

namespace kiseki::platform::capture {

namespace {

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

std::string ns_error_string(NSError* error) {
    if (error == nil) {
        return {};
    }
    NSString* text = [error localizedDescription];
    const char* utf8 = text != nil ? [text UTF8String] : nullptr;
    return utf8 == nullptr ? "ScreenCaptureKit failed" : std::string{utf8};
}

CaptureResult write_cg_image_bmp(CGImageRef image, const std::filesystem::path& output_path) {
    if (image == nullptr) {
        return fail_capture(output_path, "ScreenCaptureKit returned no image");
    }

    const auto width = static_cast<int>(CGImageGetWidth(image));
    const auto height = static_cast<int>(CGImageGetHeight(image));
    if (width <= 0 || height <= 0) {
        return fail_capture(output_path, "captured image has empty dimensions");
    }

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    CGColorSpaceRef color_space = CGColorSpaceCreateDeviceRGB();
    if (color_space == nullptr) {
        return fail_capture(output_path, "CGColorSpaceCreateDeviceRGB failed");
    }

    CGContextRef context = CGBitmapContextCreate(
        pixels.data(),
        static_cast<std::size_t>(width),
        static_cast<std::size_t>(height),
        8,
        static_cast<std::size_t>(width) * 4U,
        color_space,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color_space);
    if (context == nullptr) {
        return fail_capture(output_path, "CGBitmapContextCreate failed");
    }

    // CGImage drawing already produces the row order consumed by the top-down BMP writer.
    CGContextDrawImage(context, CGRectMake(0.0, 0.0, static_cast<CGFloat>(width), static_cast<CGFloat>(height)), image);
    CGContextRelease(context);

    return write_bgra_bmp(output_path, width, height, pixels);
}

SCShareableContent* load_shareable_content(std::string& error) {
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block SCShareableContent* content = nil;
    __block NSError* captured_error = nil;

    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                               onScreenWindowsOnly:YES
                                                completionHandler:^(SCShareableContent* shareableContent, NSError* blockError) {
                                                    content = shareableContent;
                                                    captured_error = blockError;
                                                    dispatch_semaphore_signal(semaphore);
                                                }];

    const long wait_result = dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC));
    if (wait_result != 0) {
        error = "ScreenCaptureKit shareable content request timed out";
        return nil;
    }
    if (captured_error != nil) {
        error = ns_error_string(captured_error);
        return nil;
    }
    if (content == nil) {
        error = "ScreenCaptureKit returned no shareable content";
        return nil;
    }
    return content;
}

struct ImageResult {
    CGImageRef image = nullptr;
    std::string error;
};

ImageResult capture_filter(SCContentFilter* filter, SCStreamConfiguration* configuration) {
    struct SharedCaptureState {
        std::mutex mutex;
        CGImageRef image = nullptr;
        std::string error;
        bool timed_out = false;
    };
    auto shared = std::make_shared<SharedCaptureState>();
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);

    [SCScreenshotManager captureImageWithFilter:filter
                                  configuration:configuration
                              completionHandler:^(CGImageRef blockImage, NSError* blockError) {
                                  {
                                      std::lock_guard<std::mutex> lock(shared->mutex);
                                      if (!shared->timed_out) {
                                          if (blockError != nil) {
                                              shared->error = ns_error_string(blockError);
                                          } else if (blockImage != nullptr) {
                                              shared->image = CGImageRetain(blockImage);
                                          }
                                      }
                                  }
                                  dispatch_semaphore_signal(semaphore);
                              }];

    const long wait_result = dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC));
    std::lock_guard<std::mutex> lock(shared->mutex);
    if (wait_result != 0) {
        shared->timed_out = true;
        if (shared->image != nullptr) {
            CGImageRelease(shared->image);
            shared->image = nullptr;
        }
        return ImageResult{nullptr, "ScreenCaptureKit screenshot request timed out"};
    }
    if (!shared->error.empty()) {
        if (shared->image != nullptr) {
            CGImageRelease(shared->image);
            shared->image = nullptr;
        }
        return ImageResult{nullptr, shared->error};
    }
    if (shared->image == nullptr) {
        return ImageResult{nullptr, "ScreenCaptureKit returned no image"};
    }
    CGImageRef owned = shared->image;
    shared->image = nullptr;
    return ImageResult{owned, ""};
}

CGRect union_display_rect(SCShareableContent* content) {
    CGRect rect = CGRectNull;
    for (SCDisplay* display in content.displays) {
        rect = CGRectIsNull(rect) ? display.frame : CGRectUnion(rect, display.frame);
    }
    return rect;
}

// captureImageInRect requires macOS 15.2. Use the macOS 14 filter API for
// each display and compose the complete global-point bounds at the highest
// display scale, retaining all displays and the screenshot/input transform.
ImageResult capture_displays(SCShareableContent* content, CGRect bounds) {
    CGFloat scale = 1.0;
    for (SCDisplay* display in content.displays) {
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        scale = std::max<CGFloat>(scale, filter.pointPixelScale);
    }
    const auto width = static_cast<std::size_t>(std::ceil(bounds.size.width * scale));
    const auto height = static_cast<std::size_t>(std::ceil(bounds.size.height * scale));
    CGColorSpaceRef color_space = CGColorSpaceCreateDeviceRGB();
    if (color_space == nullptr) return {nullptr, "CGColorSpaceCreateDeviceRGB failed"};
    CGContextRef context = CGBitmapContextCreate(nullptr, width, height, 8, width * 4, color_space,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color_space);
    if (context == nullptr) return {nullptr, "CGBitmapContextCreate failed"};
    CGContextSetRGBFillColor(context, 0, 0, 0, 1);
    CGContextFillRect(context, CGRectMake(0, 0, width, height));
    for (SCDisplay* display in content.displays) {
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        SCStreamConfiguration* configuration = [[SCStreamConfiguration alloc] init];
        configuration.pixelFormat = kCVPixelFormatType_32BGRA;
        configuration.showsCursor = NO;
        configuration.captureResolution = SCCaptureResolutionBest;
        configuration.width = static_cast<std::size_t>(std::ceil(display.frame.size.width * scale));
        configuration.height = static_cast<std::size_t>(std::ceil(display.frame.size.height * scale));
        const auto captured = capture_filter(filter, configuration);
        if (captured.image == nullptr) {
            CGContextRelease(context);
            return captured;
        }
        // Core Graphics bitmap drawing uses a bottom-left origin; SCDisplay
        // frames and input coordinates use a top-left global origin.
        const auto frame = display.frame;
        CGContextDrawImage(context, CGRectMake((frame.origin.x - bounds.origin.x) * scale,
            (CGRectGetMaxY(bounds) - CGRectGetMaxY(frame)) * scale,
            frame.size.width * scale, frame.size.height * scale), captured.image);
        CGImageRelease(captured.image);
    }
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return image == nullptr ? ImageResult{nullptr, "CGBitmapContextCreateImage failed"} : ImageResult{image, ""};
}

SCWindow* find_window(SCShareableContent* content, std::uint32_t window_id) {
    for (SCWindow* window in content.windows) {
        if (window.windowID == window_id) {
            return window;
        }
    }
    return nil;
}

SCStreamConfiguration* window_configuration(SCContentFilter* filter) {
    SCStreamConfiguration* configuration = [[SCStreamConfiguration alloc] init];
    configuration.pixelFormat = kCVPixelFormatType_32BGRA;
    configuration.showsCursor = NO;
    configuration.scalesToFit = NO;
    configuration.queueDepth = 1;
    configuration.ignoreShadowsSingleWindow = YES;
    configuration.ignoreGlobalClipSingleWindow = YES;
    configuration.shouldBeOpaque = YES;
    configuration.captureResolution = SCCaptureResolutionBest;

    const CGFloat scale = std::max<CGFloat>(filter.pointPixelScale, 1.0);
    const CGRect content_rect = filter.contentRect;
    configuration.width = static_cast<std::size_t>(std::max<CGFloat>(1.0, std::ceil(content_rect.size.width * scale)));
    configuration.height = static_cast<std::size_t>(std::max<CGFloat>(1.0, std::ceil(content_rect.size.height * scale)));
    return configuration;
}

}

CaptureResult capture_desktop_bmp_screencapturekit(const std::filesystem::path& output_path) {
    @autoreleasepool {
        std::string error;
        SCShareableContent* content = load_shareable_content(error);
        if (content == nil) {
            return fail_capture(output_path, error);
        }

        const CGRect rect = union_display_rect(content);
        if (CGRectIsNull(rect) || rect.size.width <= 0.0 || rect.size.height <= 0.0) {
            return fail_capture(output_path, "ScreenCaptureKit returned no display bounds");
        }

        const auto image = capture_displays(content, rect);
        if (image.image == nullptr) {
            return fail_capture(output_path, image.error);
        }
        auto result = write_cg_image_bmp(image.image, output_path);
        if (result.ok)
            result.coordinates = CaptureCoordinates{.space = "macos-global-points",
                                                    .origin_x = rect.origin.x,
                                                    .origin_y = rect.origin.y,
                                                    .width = rect.size.width,
                                                    .height = rect.size.height,
                                                    .pixels_per_unit_x = result.width / rect.size.width,
                                                    .pixels_per_unit_y = result.height / rect.size.height};
        CGImageRelease(image.image);
        return result;
    }
}

CaptureResult capture_window_bmp_screencapturekit(std::uint32_t window_id, const std::filesystem::path& output_path) {
    @autoreleasepool {
        std::string error;
        SCShareableContent* content = load_shareable_content(error);
        if (content == nil) {
            return fail_capture(output_path, error);
        }

        SCWindow* window = find_window(content, window_id);
        if (window == nil) {
            return fail_capture(output_path, "ScreenCaptureKit target window not found");
        }

        SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
        SCStreamConfiguration* configuration = window_configuration(filter);
        const auto image = capture_filter(filter, configuration);
        if (image.image == nullptr) {
            return fail_capture(output_path, image.error);
        }
        auto result = write_cg_image_bmp(image.image, output_path);
        // Shadows are excluded. The image covers the full window including its
        // title bar; use this screen transform instead of assuming client origin.
        const CGRect rect = window.frame;
        if (result.ok && rect.size.width > 0.0 && rect.size.height > 0.0 &&
            std::isfinite(rect.origin.x) && std::isfinite(rect.origin.y) &&
            std::isfinite(rect.size.width) && std::isfinite(rect.size.height))
            result.coordinates = CaptureCoordinates{.space = "macos-global-points",
                                                    .origin_x = rect.origin.x,
                                                    .origin_y = rect.origin.y,
                                                    .width = rect.size.width,
                                                    .height = rect.size.height,
                                                    .pixels_per_unit_x = result.width / rect.size.width,
                                                    .pixels_per_unit_y = result.height / rect.size.height,
                                                    .window_id = std::to_string(window_id)};
        CGImageRelease(image.image);
        return result;
    }
}

}

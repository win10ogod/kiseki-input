#include "platform/capture/wayland_portal_capture.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <glib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/capture/bitmap_writer.hpp"

namespace kiseki::platform::capture {

namespace {

constexpr int kPortalTimeoutMs = 60000;
constexpr std::uint64_t kMaxPortalFileBytes = 64ULL * 1024ULL * 1024ULL;
constexpr int kMaxPortalDimension = 16384;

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

std::string take_glib_error(GError* error) {
    if (error == nullptr) {
        return "unknown GLib error";
    }
    std::string message = error->message != nullptr ? error->message : "unknown GLib error";
    g_error_free(error);
    return message;
}

bool has_wayland_session() {
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    return wayland != nullptr && wayland[0] != '\0';
}

std::string next_handle_token() {
    static std::atomic<unsigned long long> counter{0};
    std::ostringstream token;
    token << "kiseki_" << static_cast<unsigned long long>(getpid()) << '_' << counter.fetch_add(1);
    return token.str();
}

std::string expected_request_path(GDBusConnection* connection, const std::string& handle_token) {
    const gchar* unique = g_dbus_connection_get_unique_name(connection);
    if (unique == nullptr || unique[0] != ':') {
        return {};
    }
    std::string sender(unique + 1);
    for (char& c : sender) {
        if (c == '.') c = '_';
    }
    return "/org/freedesktop/portal/desktop/request/" + sender + "/" + handle_token;
}

struct PortalResponse {
    GMainLoop* loop = nullptr;
    std::string request_path;
    std::string uri;
    guint32 response = 2;
    bool received = false;
    bool timed_out = false;
};

gboolean quit_portal_loop(gpointer data) {
    auto* response = static_cast<PortalResponse*>(data);
    if (response != nullptr) {
        response->timed_out = true;
        if (response->loop != nullptr) {
            g_main_loop_quit(response->loop);
        }
    }
    return G_SOURCE_REMOVE;
}

void on_portal_response(
    GDBusConnection*,
    const gchar*,
    const gchar* object_path,
    const gchar*,
    const gchar*,
    GVariant* parameters,
    gpointer user_data) {
    auto* response = static_cast<PortalResponse*>(user_data);
    if (response == nullptr || object_path == nullptr || response->request_path != object_path) {
        return;
    }
    if (parameters == nullptr || !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(u@a{sv})"))) {
        return;
    }

    GVariant* results = nullptr;
    guint32 response_code = 2;
    g_variant_get(parameters, "(u@a{sv})", &response_code, &results);
    response->response = response_code;
    response->received = true;

    if (results != nullptr) {
        GVariant* uri = g_variant_lookup_value(results, "uri", G_VARIANT_TYPE_STRING);
        if (uri != nullptr) {
            response->uri = g_variant_get_string(uri, nullptr);
            g_variant_unref(uri);
        }
        g_variant_unref(results);
    }

    if (response->loop != nullptr) {
        g_main_loop_quit(response->loop);
    }
}

bool portal_name_has_owner(GDBusConnection* connection) {
    GError* error = nullptr;
    GVariant* result = g_dbus_connection_call_sync(
        connection,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "NameHasOwner",
        g_variant_new("(s)", "org.freedesktop.portal.Desktop"),
        G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE,
        5000,
        nullptr,
        &error);
    if (result == nullptr) {
        if (error != nullptr) {
            g_error_free(error);
        }
        return false;
    }

    gboolean has_owner = FALSE;
    g_variant_get(result, "(b)", &has_owner);
    g_variant_unref(result);
    return has_owner == TRUE;
}

GdkPixbuf* load_verified_portal_image(const char* filename, std::string& error_out) {
    const int fd = open(filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        error_out = std::string("failed to open Wayland portal screenshot safely: ") + std::strerror(errno);
        return nullptr;
    }

    struct stat st {};
    if (fstat(fd, &st) != 0) {
        error_out = std::string("failed to stat Wayland portal screenshot: ") + std::strerror(errno);
        close(fd);
        return nullptr;
    }
    if (!S_ISREG(st.st_mode)) {
        error_out = "Wayland portal screenshot path is not a regular file";
        close(fd);
        return nullptr;
    }
    if (st.st_uid != geteuid()) {
        error_out = "Wayland portal screenshot file is not owned by the current user";
        close(fd);
        return nullptr;
    }
    if (st.st_size <= 0 || static_cast<std::uint64_t>(st.st_size) > kMaxPortalFileBytes) {
        error_out = "Wayland portal screenshot file size is empty or exceeds safety limit";
        close(fd);
        return nullptr;
    }

    std::vector<unsigned char> data(static_cast<std::size_t>(st.st_size));
    std::size_t total_read = 0;
    while (total_read < data.size()) {
        const ssize_t n = read(fd, data.data() + total_read, data.size() - total_read);
        if (n < 0) {
            if (errno == EINTR) continue;
            error_out = std::string("failed to read Wayland portal screenshot: ") + std::strerror(errno);
            close(fd);
            return nullptr;
        }
        if (n == 0) break;
        total_read += static_cast<std::size_t>(n);
    }
    close(fd);
    if (total_read < 4) {
        error_out = "Wayland portal screenshot file is truncated";
        return nullptr;
    }

    // Restrict decoding to safe raster formats (PNG, JPEG, BMP) by magic bytes so
    // non-raster GdkPixbuf loaders (e.g. SVG) are never invoked on portal paths.
    const char* mime_type = nullptr;
    if (total_read >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G' &&
        data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
        mime_type = "image/png";
    } else if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        mime_type = "image/jpeg";
    } else if (data[0] == 'B' && data[1] == 'M') {
        mime_type = "image/bmp";
    } else {
        error_out = "Wayland portal screenshot is not a supported raster format (PNG/JPEG/BMP)";
        return nullptr;
    }

    GError* glib_error = nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new_with_mime_type(mime_type, &glib_error);
    if (loader == nullptr) {
        error_out = "failed to create image decoder: " + take_glib_error(glib_error);
        return nullptr;
    }

    const gboolean wrote = gdk_pixbuf_loader_write(loader, data.data(), total_read, &glib_error);
    GError* close_error = nullptr;
    const gboolean closed = gdk_pixbuf_loader_close(loader, &close_error);
    if (!wrote || !closed) {
        error_out = "failed to decode Wayland portal screenshot image: " +
                    take_glib_error(glib_error != nullptr ? glib_error : close_error);
        if (glib_error != nullptr && close_error != nullptr) {
            g_error_free(close_error);
        }
        g_object_unref(loader);
        return nullptr;
    }

    GdkPixbuf* pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
    if (pixbuf != nullptr) {
        g_object_ref(pixbuf);
    } else {
        error_out = "Wayland portal screenshot decoder returned no image";
    }
    g_object_unref(loader);
    return pixbuf;
}

CaptureResult write_pixbuf_as_bmp(const std::filesystem::path& output_path, GdkPixbuf* pixbuf) {
    const int width = gdk_pixbuf_get_width(pixbuf);
    const int height = gdk_pixbuf_get_height(pixbuf);
    const int channels = gdk_pixbuf_get_n_channels(pixbuf);
    const int bits_per_sample = gdk_pixbuf_get_bits_per_sample(pixbuf);
    const int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
    const guchar* source = gdk_pixbuf_get_pixels(pixbuf);
    if (width <= 0 || height <= 0 || width > kMaxPortalDimension || height > kMaxPortalDimension ||
        source == nullptr || channels < 3 || bits_per_sample != 8 ||
        rowstride < 0 || static_cast<std::uint64_t>(rowstride) < static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(channels)) {
        return fail_capture(output_path, "Wayland portal screenshot returned an invalid or unsupported image");
    }

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    for (int y = 0; y < height; ++y) {
        const guchar* row = source + static_cast<std::size_t>(y) * static_cast<std::size_t>(rowstride);
        for (int x = 0; x < width; ++x) {
            const guchar* rgb = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(channels);
            const auto offset = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4U;
            pixels[offset + 0] = rgb[2];
            pixels[offset + 1] = rgb[1];
            pixels[offset + 2] = rgb[0];
            pixels[offset + 3] = 0xFF;
        }
    }

    return write_bgra_bmp(output_path, width, height, pixels);
}

} // namespace

bool wayland_portal_capture_available() {
    if (!has_wayland_session()) {
        return false;
    }

    GError* error = nullptr;
    GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (connection == nullptr) {
        if (error != nullptr) {
            g_error_free(error);
        }
        return false;
    }

    const bool available = portal_name_has_owner(connection);
    g_object_unref(connection);
    return available;
}

CaptureResult capture_desktop_bmp_wayland_portal(const std::filesystem::path& output_path) {
    if (!has_wayland_session()) {
        return fail_capture(output_path, "Wayland portal screenshot requires WAYLAND_DISPLAY");
    }

    GError* error = nullptr;
    GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (connection == nullptr) {
        return fail_capture(output_path, "failed to connect to the session D-Bus: " + take_glib_error(error));
    }
    if (!portal_name_has_owner(connection)) {
        g_object_unref(connection);
        return fail_capture(output_path, "org.freedesktop.portal.Desktop is not available on the session bus");
    }

    GMainContext* context = g_main_context_new();
    g_main_context_push_thread_default(context);

    const std::string handle_token = next_handle_token();
    PortalResponse response;
    response.request_path = expected_request_path(connection, handle_token);

    const guint subscription_id = g_dbus_connection_signal_subscribe(
        connection,
        "org.freedesktop.portal.Desktop",
        "org.freedesktop.portal.Request",
        "Response",
        response.request_path.empty() ? nullptr : response.request_path.c_str(),
        nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_portal_response,
        &response,
        nullptr);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(handle_token.c_str()));
    g_variant_builder_add(&options, "{sv}", "interactive", g_variant_new_boolean(FALSE));

    GVariant* result = g_dbus_connection_call_sync(
        connection,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Screenshot",
        "Screenshot",
        g_variant_new("(sa{sv})", "", &options),
        G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE,
        kPortalTimeoutMs,
        nullptr,
        &error);
    if (result == nullptr) {
        g_dbus_connection_signal_unsubscribe(connection, subscription_id);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        g_object_unref(connection);
        return fail_capture(output_path, "Wayland portal Screenshot call failed: " + take_glib_error(error));
    }

    const gchar* request_path = nullptr;
    g_variant_get(result, "(&o)", &request_path);
    if (request_path != nullptr && response.request_path.empty()) {
        response.request_path = request_path;
    }
    g_variant_unref(result);

    response.loop = g_main_loop_new(context, FALSE);
    GSource* timeout_source = g_timeout_source_new(static_cast<guint>(kPortalTimeoutMs));
    g_source_set_callback(timeout_source, quit_portal_loop, &response, nullptr);
    g_source_attach(timeout_source, context);
    if (!response.received) {
        g_main_loop_run(response.loop);
    }
    if (!response.timed_out) {
        g_source_destroy(timeout_source);
    }
    g_source_unref(timeout_source);
    g_main_loop_unref(response.loop);
    response.loop = nullptr;

    g_dbus_connection_signal_unsubscribe(connection, subscription_id);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    g_object_unref(connection);

    if (!response.received) {
        return fail_capture(output_path, "Wayland portal Screenshot timed out waiting for a Response signal");
    }
    if (response.response != 0) {
        return fail_capture(output_path, "Wayland portal Screenshot was denied or cancelled by the compositor");
    }
    if (response.uri.empty()) {
        return fail_capture(output_path, "Wayland portal Screenshot response did not include a file URI");
    }

    error = nullptr;
    gchar* filename = g_filename_from_uri(response.uri.c_str(), nullptr, &error);
    if (filename == nullptr) {
        return fail_capture(output_path, "Wayland portal Screenshot returned an invalid URI: " + take_glib_error(error));
    }

    std::string decode_error;
    GdkPixbuf* pixbuf = load_verified_portal_image(filename, decode_error);
    g_free(filename);
    if (pixbuf == nullptr) {
        return fail_capture(output_path, decode_error);
    }

    const auto capture = write_pixbuf_as_bmp(output_path, pixbuf);
    g_object_unref(pixbuf);
    return capture;
}

}

#include "webui/web_server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <httplib.h>

#include "core/config/config_validation.hpp"
#include "webui/config_api.hpp"
#include "webui/static_assets.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#endif

namespace kiseki::webui {

namespace {

constexpr std::size_t kMaxPayloadBytes = 64 * 1024;
constexpr char kCspHeaderValue[] =
    "default-src 'self'; script-src 'self'; style-src 'self'; "
    "img-src 'self' blob:; media-src 'self' blob:; connect-src 'self'; "
    "object-src 'none'; base-uri 'none'; frame-ancestors 'none'";

std::string lower_ascii(std::string_view value) {
    std::string out(value.size(), '\0');
    std::transform(value.begin(), value.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::string format_host_for_url(std::string_view host) {
    if (host.find(':') != std::string_view::npos &&
        !(host.starts_with("[") && host.ends_with("]"))) {
        return "[" + std::string{host} + "]";
    }
    return std::string{host};
}

bool valid_host_chars(std::string_view value) {
    if (value.empty() || value.size() > 255) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return std::isalnum(byte) || c == '.' || c == '-' || c == ':' || c == '[' || c == ']';
    });
}

std::string generate_csrf_token() {
    std::array<unsigned char, 32> bytes{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("failed to generate CSPRNG token");
    }
#elif defined(__APPLE__)
    arc4random_buf(bytes.data(), bytes.size());
#else
    std::ifstream urandom{"/dev/urandom", std::ios::binary};
    urandom.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!urandom || urandom.gcount() != static_cast<std::streamsize>(bytes.size())) {
        throw std::runtime_error("failed to read CSPRNG bytes from /dev/urandom");
    }
#endif
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        token.push_back(kHex[(byte >> 4) & 0x0f]);
        token.push_back(kHex[byte & 0x0f]);
    }
    return token;
}

void apply_security_headers(httplib::Response& response, bool is_html, bool is_api) {
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("X-Frame-Options", "DENY");
    response.set_header("Referrer-Policy", "no-referrer");
    if (is_html) {
        response.set_header("Content-Security-Policy", kCspHeaderValue);
        response.set_header("Cache-Control", "no-store");
    } else if (is_api) {
        response.set_header("Cache-Control", "no-store");
    }
}

}

bool constant_time_equals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t index = 0; index < a.size(); ++index) {
        diff |= static_cast<unsigned char>(a[index] ^ b[index]);
    }
    return diff == 0;
}

bool is_allowed_host_header(
    std::string_view host_header,
    std::string_view bound_host,
    std::uint16_t port,
    bool allow_non_loopback) {
    if (!valid_host_chars(host_header)) {
        return false;
    }
    const std::string normalized_header = lower_ascii(host_header);
    const std::string port_suffix = ":" + std::to_string(port);
    const bool default_http_port = (port == 80);

    auto matches_host = [&](std::string_view candidate) {
        const std::string formatted = lower_ascii(format_host_for_url(candidate));
        if (normalized_header == formatted + port_suffix) {
            return true;
        }
        return default_http_port && normalized_header == formatted;
    };

    if (core::config::is_loopback_host(bound_host)) {
        return matches_host("127.0.0.1") || matches_host("localhost") || matches_host("::1");
    }
    if (!allow_non_loopback) {
        return false;
    }
    if (bound_host == "0.0.0.0" || bound_host == "::" || bound_host == "[::]") {
        // Explicit wildcard binding: still require the matching port and valid host syntax.
        if (normalized_header.ends_with(port_suffix)) {
            return normalized_header.size() > port_suffix.size();
        }
        return default_http_port;
    }
    return matches_host(bound_host);
}

bool is_allowed_origin_header(
    std::string_view origin_header,
    std::string_view bound_host,
    std::uint16_t port,
    bool allow_non_loopback) {
    constexpr std::string_view kHttpPrefix = "http://";
    if (!origin_header.starts_with(kHttpPrefix)) {
        return false;
    }
    const std::string_view authority = origin_header.substr(kHttpPrefix.size());
    if (authority.find('/') != std::string_view::npos || authority.find('@') != std::string_view::npos) {
        return false;
    }
    return is_allowed_host_header(authority, bound_host, port, allow_non_loopback);
}

std::string inject_csrf_token_html(std::string_view html, std::string_view token) {
    std::string result{html};
    const std::string meta = "    <meta name=\"kiseki-token\" content=\"" + std::string{token} + "\">\n";
    const auto head_close = result.find("</head>");
    if (head_close != std::string::npos) {
        result.insert(head_close, meta);
    }
    return result;
}

WebServer::WebServer(std::filesystem::path config_path, ConfigApi::CapabilitiesProvider capabilities_provider)
    : config_path_{std::move(config_path)},
      capabilities_provider_{std::move(capabilities_provider)} {}

int WebServer::listen(
    const std::string& host,
    std::uint16_t port,
    bool allow_non_loopback,
    std::function<void(const std::string&)> on_bound) {
    if (!allow_non_loopback && !core::config::is_loopback_host(host)) {
        return 2;
    }

    std::string csrf_token;
    try {
        csrf_token = generate_csrf_token();
    } catch (...) {
        return 2;
    }

    ConfigApi api{config_path_, capabilities_provider_};
    httplib::Server server;
    server.set_payload_max_length(kMaxPayloadBytes);
    server.set_read_timeout(5, 0);
    server.set_write_timeout(5, 0);

    server.set_pre_routing_handler(
        [&host, port, allow_non_loopback, &csrf_token](
            const httplib::Request& request,
            httplib::Response& response) -> httplib::Server::HandlerResponse {
            apply_security_headers(response, false, request.path.starts_with("/api/"));

            if (!request.has_header("Host") ||
                !is_allowed_host_header(request.get_header_value("Host"), host, port, allow_non_loopback)) {
                response.status = 403;
                response.set_content(R"({"error":"forbidden host header"})", "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }

            if (request.has_header("Sec-Fetch-Site") &&
                lower_ascii(request.get_header_value("Sec-Fetch-Site")) == "cross-site") {
                response.status = 403;
                response.set_content(R"({"error":"cross-site request rejected"})", "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }

            if (request.has_header("Origin") &&
                !is_allowed_origin_header(request.get_header_value("Origin"), host, port, allow_non_loopback)) {
                response.status = 403;
                response.set_content(R"({"error":"forbidden origin"})", "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }

            const bool is_mutating = (request.method != "GET" && request.method != "HEAD");
            if (is_mutating) {
                if (!request.has_header("X-Kiseki-Token") ||
                    !constant_time_equals(request.get_header_value("X-Kiseki-Token"), csrf_token)) {
                    response.status = 403;
                    response.set_content(R"({"error":"missing or invalid CSRF token"})", "application/json");
                    return httplib::Server::HandlerResponse::Handled;
                }
            }

            return httplib::Server::HandlerResponse::Unhandled;
        });

    const std::string rendered_index = inject_csrf_token_html(index_html(), csrf_token);
    server.Get("/", [rendered_index](const httplib::Request&, httplib::Response& response) {
        apply_security_headers(response, true, false);
        response.set_content(rendered_index, "text/html; charset=utf-8");
    });
    server.Get("/styles.css", [](const httplib::Request&, httplib::Response& response) {
        apply_security_headers(response, false, false);
        response.set_content(std::string{styles_css()}, "text/css; charset=utf-8");
    });
    server.Get("/app.js", [](const httplib::Request&, httplib::Response& response) {
        apply_security_headers(response, false, false);
        response.set_content(std::string{app_js()}, "application/javascript; charset=utf-8");
    });
    server.Get("/api/config", [&api](const httplib::Request&, httplib::Response& response) {
        apply_security_headers(response, false, true);
        const auto result = api.get_config();
        response.status = result.status;
        response.set_content(result.body, result.content_type);
    });
    server.Put("/api/config", [&api](const httplib::Request& request, httplib::Response& response) {
        apply_security_headers(response, false, true);
        const auto result = api.put_config(request.body);
        response.status = result.status;
        response.set_content(result.body, result.content_type);
    });
    server.Get("/api/capabilities", [&api](const httplib::Request&, httplib::Response& response) {
        apply_security_headers(response, false, true);
        const auto result = api.get_capabilities();
        response.status = result.status;
        response.set_content(result.body, result.content_type);
    });

    if (!server.bind_to_port(host, port)) {
        return 2;
    }
    if (on_bound) {
        on_bound(build_listen_url(host, port));
    }
    return server.listen_after_bind() ? 0 : 2;
}

std::string build_listen_url(const std::string& host, std::uint16_t port) {
    return "http://" + format_host_for_url(host) + ":" + std::to_string(port);
}

}

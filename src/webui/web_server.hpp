#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "webui/config_api.hpp"

namespace kiseki::webui {

class WebServer {
public:
    explicit WebServer(
        std::filesystem::path config_path,
        ConfigApi::CapabilitiesProvider capabilities_provider = {});

    int listen(
        const std::string& host,
        std::uint16_t port,
        bool allow_non_loopback = false,
        std::function<void(const std::string&)> on_bound = {});

private:
    std::filesystem::path config_path_;
    ConfigApi::CapabilitiesProvider capabilities_provider_;
};

std::string build_listen_url(const std::string& host, std::uint16_t port);
bool is_allowed_host_header(
    std::string_view host_header,
    std::string_view bound_host,
    std::uint16_t port,
    bool allow_non_loopback);
bool is_allowed_origin_header(
    std::string_view origin_header,
    std::string_view bound_host,
    std::uint16_t port,
    bool allow_non_loopback);
bool constant_time_equals(std::string_view a, std::string_view b);
std::string inject_csrf_token_html(std::string_view html, std::string_view token);

}

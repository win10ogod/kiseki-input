#pragma once

#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/capabilities/capabilities_model.hpp"

namespace kiseki::webui {

struct ApiResponse {
    int status;
    std::string body;
    std::string content_type;
};

class ConfigApi {
public:
    using CapabilitiesProvider = std::function<core::capabilities::CapabilityMatrix()>;

    explicit ConfigApi(std::filesystem::path config_path, CapabilitiesProvider capabilities_provider = {});

    ApiResponse get_config() const;
    ApiResponse put_config(std::string_view body) const;
    ApiResponse get_capabilities() const;

    static std::vector<std::string> routes();

private:
    std::filesystem::path config_path_;
    CapabilitiesProvider capabilities_provider_;
    mutable std::mutex mutex_;
};

}

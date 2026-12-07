#include "webui/config_api.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/capabilities/capabilities_model.hpp"
#include "core/config/config_model.hpp"
#include "core/config/config_store.hpp"
#include "core/config/config_validation.hpp"

namespace kiseki::webui {

namespace {

constexpr std::size_t kMaxConfigPayloadBytes = 64 * 1024;
constexpr std::size_t kMaxJsonNestingDepth = 32;

ApiResponse json_response(int status, const nlohmann::json& body) {
    return ApiResponse{
        .status = status,
        .body = body.dump(2),
        .content_type = "application/json",
    };
}

bool exceeds_json_depth(std::string_view body, std::size_t max_depth) {
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : body) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) {
                return true;
            }
        } else if (c == '}' || c == ']') {
            if (depth > 0) {
                --depth;
            }
        }
    }
    return false;
}

nlohmann::json validation_issues_json(const core::config::ValidationResult& validation) {
    nlohmann::json issues = nlohmann::json::array();
    for (const auto& issue : validation.issues) {
        issues.push_back({
            {"path", issue.path},
            {"message", issue.message},
        });
    }
    return issues;
}

}

ConfigApi::ConfigApi(std::filesystem::path config_path, CapabilitiesProvider capabilities_provider)
    : config_path_{std::move(config_path)},
      capabilities_provider_{std::move(capabilities_provider)} {}

ApiResponse ConfigApi::get_config() const {
    std::lock_guard<std::mutex> lock{mutex_};
    const core::config::ConfigStore store{config_path_};
    const auto result = store.load_or_default();
    if (!result.ok) {
        std::cerr << "config-ui load error: " << result.error << '\n';
        return json_response(500, {{"error", "failed to load configuration"}});
    }

    return json_response(200, core::config::to_json(result.config));
}

ApiResponse ConfigApi::put_config(std::string_view body) const {
    if (body.size() > kMaxConfigPayloadBytes) {
        return json_response(413, {{"error", "configuration payload exceeds maximum allowed size"}});
    }
    if (exceeds_json_depth(body, kMaxJsonNestingDepth)) {
        return json_response(400, {{"error", "JSON nesting depth exceeds maximum allowed limit"}});
    }

    try {
        const auto json = nlohmann::json::parse(body.begin(), body.end());
        if (!json.is_object()) {
            return json_response(400, {{"error", "configuration payload must be a JSON object"}});
        }
        const auto config = core::config::config_from_json(json);
        const auto validation = core::config::validate_config(config);
        if (!validation.valid()) {
            return json_response(
                400,
                {
                    {"error", "invalid configuration"},
                    {"issues", validation_issues_json(validation)},
                });
        }

        std::lock_guard<std::mutex> lock{mutex_};
        const core::config::ConfigStore store{config_path_};
        const auto save = store.save(config);
        if (!save.ok) {
            std::cerr << "config-ui save error: " << save.error << '\n';
            return json_response(500, {{"error", "failed to save configuration"}});
        }

        return json_response(200, core::config::to_json(config));
    } catch (const std::exception&) {
        return json_response(400, {{"error", "invalid JSON configuration payload"}});
    }
}

ApiResponse ConfigApi::get_capabilities() const {
    const auto matrix = capabilities_provider_
                            ? capabilities_provider_()
                            : core::capabilities::foundation_capabilities();
    return json_response(200, core::capabilities::to_json(matrix));
}

std::vector<std::string> ConfigApi::routes() {
    return {
        "GET /api/config",
        "PUT /api/config",
        "GET /api/capabilities",
    };
}

}

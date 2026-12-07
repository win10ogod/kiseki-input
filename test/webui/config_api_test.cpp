#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "webui/config_api.hpp"

using kiseki::webui::ConfigApi;

namespace {

std::filesystem::path temp_config_path(std::string_view name) {
    return std::filesystem::temp_directory_path() / std::string{name};
}

}

TEST_CASE("config api returns default config") {
    const auto path = temp_config_path("kiseki-webui-api-get-test.json");
    std::filesystem::remove(path);
    ConfigApi api{path};

    const auto response = api.get_config();
    const auto json = nlohmann::json::parse(response.body);

    REQUIRE(response.status == 200);
    REQUIRE(response.content_type == "application/json");
    REQUIRE(json["schemaVersion"].get<int>() == 1);
}

TEST_CASE("config api rejects invalid saved config") {
    const auto path = temp_config_path("kiseki-webui-api-put-test.json");
    std::filesystem::remove(path);
    ConfigApi api{path};

    const auto response = api.put_config(R"({"webui":{"port":0}})");

    REQUIRE(response.status == 400);
    REQUIRE(response.body.find("webui.port") != std::string::npos);
}

TEST_CASE("config api returns foundation capabilities") {
    const auto path = temp_config_path("kiseki-webui-api-capabilities-test.json");
    ConfigApi api{path};

    const auto response = api.get_capabilities();
    const auto json = nlohmann::json::parse(response.body);

    REQUIRE(response.status == 200);
    REQUIRE(response.content_type == "application/json");
    REQUIRE_FALSE(json["input"]["driver"].get<bool>());
    REQUIRE_FALSE(json["capture"]["burst"].get<bool>());
    REQUIRE_FALSE(json["limitations"].empty());
}

TEST_CASE("config api exposes only configuration routes") {
    const auto routes = ConfigApi::routes();

    REQUIRE(routes == std::vector<std::string>{
                          "GET /api/config",
                          "PUT /api/config",
                          "GET /api/capabilities",
                      });
}

TEST_CASE("config api rejects oversized payloads and deep json nesting") {
    const auto path = temp_config_path("kiseki-webui-api-limits-test.json");
    std::filesystem::remove(path);
    ConfigApi api{path};

    const std::string oversized(70 * 1024, ' ');
    const auto oversized_response = api.put_config(oversized);
    REQUIRE(oversized_response.status == 413);

    const std::string deeply_nested = std::string(40, '[') + std::string(40, ']');
    const auto nested_response = api.put_config(deeply_nested);
    REQUIRE(nested_response.status == 400);
}

TEST_CASE("config api sanitizes internal filesystem paths from error responses") {
    const auto blocker = temp_config_path("kiseki-webui-api-not-dir");
    std::filesystem::remove(blocker);
    {
        std::ofstream stream{blocker};
        stream << "not a dir";
    }
    const auto nested_path = blocker / "config.json";
    ConfigApi api{nested_path};

    const auto response = api.put_config(R"({"schemaVersion":1})");
    std::filesystem::remove(blocker);

    REQUIRE(response.status == 500);
    REQUIRE(response.body.find(blocker.string()) == std::string::npos);
}

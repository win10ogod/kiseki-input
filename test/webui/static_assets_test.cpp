#include <catch2/catch_test_macros.hpp>

#include <string>

#include "webui/static_assets.hpp"
#include "webui/web_server.hpp"

using kiseki::webui::app_js;
using kiseki::webui::build_listen_url;
using kiseki::webui::index_html;

TEST_CASE("webui assets do not reference operational api routes") {
    const std::string html = std::string{index_html()};
    const std::string js = std::string{app_js()};
    const std::string combined = html + "\n" + js;

    REQUIRE(combined.find("/api/input") == std::string::npos);
    REQUIRE(combined.find("/api/screenshot") == std::string::npos);
    REQUIRE(combined.find("/api/execute") == std::string::npos);
    REQUIRE(combined.find("/api/notify") == std::string::npos);
    REQUIRE(combined.find("/api/daemon") == std::string::npos);
}

TEST_CASE("webui can load teaching bundles from local files") {
    const std::string html = std::string{index_html()};
    const std::string js = std::string{app_js()};

    REQUIRE(html.find("teach-files") != std::string::npos);
    REQUIRE(html.find("teach-video") != std::string::npos);
    REQUIRE(html.find("teach-audio") != std::string::npos);
    REQUIRE(html.find("teach-transcript") != std::string::npos);
    REQUIRE(js.find("manifest.json") != std::string::npos);
    REQUIRE(js.find("actions.json") != std::string::npos);
    REQUIRE(js.find("events.jsonl") != std::string::npos);
    REQUIRE(js.find("annotations.json") != std::string::npos);
    REQUIRE(js.find("videoKeyframes") != std::string::npos);
    REQUIRE(js.find("URL.createObjectURL") != std::string::npos);
}

TEST_CASE("webui listen url uses host and port") {
    REQUIRE(build_listen_url("127.0.0.1", 8787) == "http://127.0.0.1:8787");
    REQUIRE(build_listen_url("::1", 8787) == "http://[::1]:8787");
}

TEST_CASE("webui assets avoid innerHTML sinks and send CSRF token header") {
    const std::string js = std::string{app_js()};
    REQUIRE(js.find("innerHTML") == std::string::npos);
    REQUIRE(js.find("X-Kiseki-Token") != std::string::npos);
    REQUIRE(js.find("kiseki-token") != std::string::npos);
}

TEST_CASE("webui security guards enforce Host, Origin, constant-time token compare, and meta injection") {
    using kiseki::webui::constant_time_equals;
    using kiseki::webui::inject_csrf_token_html;
    using kiseki::webui::is_allowed_host_header;
    using kiseki::webui::is_allowed_origin_header;

    REQUIRE(is_allowed_host_header("127.0.0.1:8787", "127.0.0.1", 8787, false));
    REQUIRE(is_allowed_host_header("localhost:8787", "127.0.0.1", 8787, false));
    REQUIRE(is_allowed_host_header("[::1]:8787", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_host_header("evil.example:8787", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_host_header("127.0.0.1:9999", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_host_header("", "127.0.0.1", 8787, false));

    REQUIRE(is_allowed_origin_header("http://127.0.0.1:8787", "127.0.0.1", 8787, false));
    REQUIRE(is_allowed_origin_header("http://localhost:8787", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_origin_header("http://evil.example:8787", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_origin_header("https://127.0.0.1:8787", "127.0.0.1", 8787, false));
    REQUIRE_FALSE(is_allowed_origin_header("null", "127.0.0.1", 8787, false));

    REQUIRE(constant_time_equals("abcdef0123", "abcdef0123"));
    REQUIRE_FALSE(constant_time_equals("abcdef0123", "abcdef0124"));
    REQUIRE_FALSE(constant_time_equals("abcdef0123", "abcdef"));

    const std::string injected = inject_csrf_token_html("<html><head><title>x</title></head><body></body></html>", "deadbeef");
    REQUIRE(injected.find(R"(<meta name="kiseki-token" content="deadbeef">)") != std::string::npos);
}

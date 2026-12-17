#include <catch2/catch_all.hpp>

#include "lsp/Json.hpp"

TEST_CASE("LSP JSON decodes unicode escapes without skipping following characters") {
    const auto parsed = cial::lsp::Json::parse(
        "{\"text\":\"a \\u003d b \\u003d 0;\\nif (a \\u003d\\u003d 6) {}\",\"label\":\"\\u4e2d\\u6587x\"}");

    REQUIRE(parsed.isObject());
    CHECK(parsed.stringAt("text") == "a = b = 0;\nif (a == 6) {}");
    CHECK(parsed.stringAt("label") == "中文x");
}

TEST_CASE("LSP JSON decodes surrogate pairs without consuming the next character") {
    const auto parsed = cial::lsp::Json::parse("{\"value\":\"\\ud83d\\ude00x\"}");

    REQUIRE(parsed.isObject());
    CHECK(parsed.stringAt("value") == "😀x");
}

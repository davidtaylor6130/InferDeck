#include <catch2/catch_test_macros.hpp>

#include "gateway/streaming_sanitizer.hpp"

#include <string>

using inferdeck::gateway::InferenceDeltaUtf8Buffer;
using inferdeck::gateway::Utf8StreamBuffer;

TEST_CASE("Utf8StreamBuffer: complete text passes through", "[sanitizer][utf8]") {
    Utf8StreamBuffer buffer;
    REQUIRE(buffer.on_chunk("plain text") == "plain text");
    REQUIRE(buffer.empty());
    REQUIRE(buffer.finish().empty());
}

TEST_CASE("Utf8StreamBuffer: split multibyte sequences are held", "[sanitizer][utf8]") {
    Utf8StreamBuffer buffer;

    REQUIRE(buffer.on_chunk(std::string("A\xc3", 2)) == "A");
    REQUIRE(buffer.on_chunk(std::string("\xbc", 1)) == std::string("\xc3\xbc", 2));

    REQUIRE(buffer.on_chunk(std::string("\xe2\x82", 2)).empty());
    REQUIRE(buffer.on_chunk(std::string("\xac", 1)) == std::string("\xe2\x82\xac", 3));

    REQUIRE(buffer.on_chunk(std::string("\xf0\x9f\x92", 3)).empty());
    REQUIRE(buffer.on_chunk(std::string("\xa1", 1)) == std::string("\xf0\x9f\x92\xa1", 4));
    REQUIRE(buffer.empty());
}

TEST_CASE("Utf8StreamBuffer: malformed and incomplete bytes are not dropped", "[sanitizer][utf8]") {
    Utf8StreamBuffer buffer;
    REQUIRE(buffer.on_chunk(std::string("\x80", 1)) == std::string("\x80", 1));
    REQUIRE(buffer.on_chunk(std::string("\xe2\x82", 2)).empty());
    REQUIRE(buffer.finish() == std::string("\xe2\x82", 2));
    REQUIRE(buffer.empty());
}

TEST_CASE("InferenceDeltaUtf8Buffer: logprobs survive a split character", "[sanitizer][utf8][logprobs]") {
    InferenceDeltaUtf8Buffer buffer;
    inferdeck::model::InferenceDelta first;
    first.content = std::string("\xe2\x82", 2);
    first.logprobs.push_back({"a", -0.5f, {0xe2, 0x82}, {}});
    inferdeck::model::InferenceDelta second;
    second.content = std::string("\xac", 1);
    second.logprobs.push_back({"b", -0.25f, {0xac}, {}});

    CHECK(buffer.on_delta(first).logprobs.empty());
    const auto joined = buffer.on_delta(second);
    CHECK(joined.content == std::string("\xe2\x82\xac", 3));
    REQUIRE(joined.logprobs.size() == 2);
    CHECK(joined.logprobs[0].token == "a");
    CHECK(joined.logprobs[1].token == "b");

    CHECK(buffer.on_delta(first).logprobs.empty());
    CHECK(buffer.finish().logprobs.size() == 1);
}

#include "iroh/base/relay_url.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "iroh/base/postcard.hpp"

namespace iroh::base {
namespace {

TEST(RelayUrlTest, DebugDisplay) {
    auto url = RelayUrl::parse("https://example.com");
    ASSERT_TRUE(url.is_ok()) << url.error().message;
    EXPECT_EQ(url.value().debug_string(), R"(RelayUrl("https://example.com/"))");
    EXPECT_EQ(url.value().to_string(), "https://example.com/");
}

TEST(RelayUrlTest, AbsoluteDomainTrailingDot) {
    auto url = RelayUrl::parse("https://example.com").value();
    EXPECT_EQ(url.domain(), std::optional<std::string_view>("example.com"));

    auto url1 = RelayUrl::parse("https://example.com.").value();
    EXPECT_EQ(url1.domain(), std::optional<std::string_view>("example.com."));

    auto url2 = RelayUrl::parse("https://example.com./").value();
    EXPECT_EQ(url2.domain(), std::optional<std::string_view>("example.com."));

    auto url3 = RelayUrl::parse("https://example.com/").value();
    EXPECT_EQ(url3.domain(), std::optional<std::string_view>("example.com"));
}

TEST(RelayUrlTest, PathTrailingSlash) {
    EXPECT_EQ(RelayUrl::parse("https://example.com/prefix").value().as_str(),
              "https://example.com/prefix/");
    EXPECT_EQ(RelayUrl::parse("https://example.com/a/b?x=1").value().as_str(),
              "https://example.com/a/b/?x=1");
    EXPECT_EQ(RelayUrl::parse("https://example.com/prefix/").value().as_str(),
              "https://example.com/prefix/");
    EXPECT_EQ(RelayUrl::parse("https://example.com").value().as_str(), "https://example.com/");
}

TEST(RelayUrlTest, DeserializeTrailingSlashJsonAndPostcard) {
    auto j = nlohmann::json::parse(R"("https://example.com/prefix")");
    auto from_j = relay_url_from_json(j);
    ASSERT_TRUE(from_j.is_ok());
    EXPECT_EQ(from_j.value().as_str(), "https://example.com/prefix/");

    auto url = RelayUrl::parse("https://example.com/prefix/").value();
    PostcardEncoder enc;
    url.encode_postcard(enc);
    PostcardDecoder dec(enc.bytes());
    auto back = RelayUrl::decode_postcard(dec);
    ASSERT_TRUE(back.is_ok());
    EXPECT_TRUE(dec.finish().is_ok());
    EXPECT_EQ(back.value(), url);
}

TEST(RelayUrlTest, SignatureCanonical) {
    const std::vector<std::pair<std::string, std::string>> valid_cases = {
        {"https://relay.example.com", "https://relay.example.com/"},
        {"wss://Relay.Example.COM.:443/", "https://relay.example.com/"},
        {"ws://relay.example.com:80", "http://relay.example.com/"},
        {"https://user:pw@relay.example.com/a?q=1#f", "https://relay.example.com/a/"},
        {"https://relay.example.com:8443/a/", "https://relay.example.com:8443/a/"},
        {"https://Bücher.example/", "https://xn--bcher-kva.example/"},
        {"http://[0:0::1]:3340/", "http://[::1]:3340/"},
    };
    for (const auto& [input, expected] : valid_cases) {
        auto parsed = RelayUrl::parse(input);
        ASSERT_TRUE(parsed.is_ok()) << "failed to parse: " << input;
        EXPECT_EQ(parsed.value().signature_canonical(), std::optional<std::string>(expected))
            << "input: " << input;
    }

    const std::vector<std::string> invalid_cases = {
        "https://./",
        "https://relay.example.com../",
        "foo://relay.example.com/",
    };
    for (const auto& input : invalid_cases) {
        auto parsed = RelayUrl::parse(input);
        ASSERT_TRUE(parsed.is_ok()) << "failed to parse: " << input;
        EXPECT_EQ(parsed.value().signature_canonical(), std::nullopt) << "input: " << input;
    }
}

TEST(RelayUrlTest, JoinAndWebsocketUrl) {
    EXPECT_EQ(RelayUrl::parse("https://example.com").value().join("relay").value(),
              "https://example.com/relay");
    EXPECT_EQ(RelayUrl::parse("https://example.com/").value().join("ping").value(),
              "https://example.com/ping");
    EXPECT_EQ(RelayUrl::parse("https://example.com/prefix/").value().join("relay").value(),
              "https://example.com/prefix/relay");
    EXPECT_EQ(RelayUrl::parse("https://example.com/a/b/").value().join("ping").value(),
              "https://example.com/a/b/ping");

    auto n0 = RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value();
    EXPECT_EQ(n0.to_websocket_url("relay").value(), "wss://use1-1.relay.n0.iroh.link./relay");
    EXPECT_EQ(n0.to_websocket_url("relay", "my+tok/1").value(),
              "wss://use1-1.relay.n0.iroh.link./relay?token=my%2Btok%2F1");
    EXPECT_EQ(n0.signature_canonical(),
              std::optional<std::string>("https://use1-1.relay.n0.iroh.link/"));

    auto unknown_scheme = RelayUrl::parse("foo://relay.example.com/").value();
    EXPECT_TRUE(unknown_scheme.to_websocket_url("relay").is_err());
}

}  // namespace
}  // namespace iroh::base

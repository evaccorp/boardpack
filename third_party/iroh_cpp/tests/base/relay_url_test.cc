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
    EXPECT_TRUE(unknown_scheme.join("ping").is_err());
}

TEST(RelayUrlTest, SecurityHardeningRejectsParserDifferentialsAndInjection) {
    // 1. Backslash authority confusion & path backslashes rejected at parse().
    EXPECT_TRUE(RelayUrl::parse(R"(https://attacker.example\@trusted-relay.example/)").is_err());
    EXPECT_TRUE(RelayUrl::parse(R"(https://attacker.example:443\@trusted-relay.example/)").is_err());
    EXPECT_TRUE(RelayUrl::parse(R"(https://trusted-relay.example/foo\bar)").is_err());

    // 2. Embedded NUL bytes rejected (including leading/trailing and inside userinfo/path).
    EXPECT_TRUE(
        RelayUrl::parse(std::string_view("https://attacker.example\0@trusted.example/", 42))
            .is_err());
    EXPECT_TRUE(
        RelayUrl::parse(std::string_view("https://trusted.example/path\0/x", 31)).is_err());
    EXPECT_TRUE(RelayUrl::parse(std::string_view("\0https://trusted.example/", 25)).is_err());

    // 3. Embedded CR/LF/HTAB/space/control/DEL rejected across all URL components.
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/a\r\nX-Inject:1/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/a\nb/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/a\tb/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/a b/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://user\r\n@trusted.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/?q=a\r\nb").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://trusted.example/#frag\x7f").is_err());

    // 4. Percent-encoded hosts, forbidden host chars, empty leading/interior labels, and port 0.
    EXPECT_TRUE(RelayUrl::parse("https://%31%32%37.0.0.1/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://%61%74%74%61%63%6b%65%72.com/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://evil<host>.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://.example.com/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://a..b.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://example.com:0/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://[::1]:0/").is_err());

    // 5. Userinfo rejected by transport URL builders (to_websocket_url & join), even though
    //    RelayUrl::parse() and signature_canonical() remain compatible with upstream tests.
    auto with_ui = RelayUrl::parse("https://user:pw@relay.example.com/a").value();
    EXPECT_EQ(with_ui.signature_canonical(),
              std::optional<std::string>("https://relay.example.com/a/"));
    EXPECT_TRUE(with_ui.to_websocket_url("relay").is_err());
    EXPECT_TRUE(with_ui.join("ping").is_err());

    // 6. join() restricts schemes to http/https; invalid domain hosts rejected by builders.
    EXPECT_TRUE(RelayUrl::parse("ws://relay.example.com/").value().join("ping").is_err());
    EXPECT_TRUE(RelayUrl::parse("wss://relay.example.com/").value().join("ping").is_err());
    EXPECT_TRUE(RelayUrl::parse("file://relay.example.com/").value().join("ping").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://./").value().join("ping").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://./").value().to_websocket_url("relay").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://relay.example.com../").value().join("ping").is_err());
    EXPECT_TRUE(
        RelayUrl::parse("https://relay.example.com../").value().to_websocket_url("relay").is_err());

    // 7. Malformed relative_path rejected by join() and to_websocket_url().
    auto clean = RelayUrl::parse("https://relay.example.com/").value();
    EXPECT_TRUE(clean.join("ping\r\nX-Hdr:1").is_err());
    EXPECT_TRUE(clean.join(R"(ping\evil)").is_err());
    EXPECT_TRUE(clean.to_websocket_url("relay\r\n").is_err());
    EXPECT_TRUE(clean.to_websocket_url(R"(relay\evil)").is_err());
}

TEST(RelayUrlTest, NumericHostsIpv6WhatwgIdnaAndPathHardening) {
    // ASTRA6-BASE-6: host_ends_in_number + non-canonical/numeric IPv4 rejection.
    EXPECT_TRUE(host_ends_in_number("127.1"));
    EXPECT_TRUE(host_ends_in_number("127.0.0.1."));
    EXPECT_TRUE(host_ends_in_number("0x7f000001"));
    EXPECT_TRUE(host_ends_in_number("foo.0x"));
    EXPECT_TRUE(host_ends_in_number("foo.0X1f"));
    EXPECT_FALSE(host_ends_in_number("relay.example.com"));
    EXPECT_FALSE(host_ends_in_number("."));

    for (const char* bad : {
             "https://127.1/", "https://169.254.43518/", "https://0177.0.0.1/",
             "https://0x7f.0.0.1/", "https://2130706433/", "https://0x7f000001/",
             "https://127.0.0.1./", "https://foo.123/", "https://foo.0x/",
         }) {
        EXPECT_TRUE(RelayUrl::parse(bad).is_err()) << bad;
    }
    EXPECT_TRUE(RelayUrl::parse("https://127.0.0.1/").is_ok());

    // VERIFY-CROSS-1: WHATWG pure-hex IPv6 formatting in RelayUrl.
    auto v4mapped = RelayUrl::parse("https://[::ffff:127.0.0.1]/");
    ASSERT_TRUE(v4mapped.is_ok());
    EXPECT_EQ(v4mapped.value().host(), "::ffff:7f00:1");
    EXPECT_EQ(v4mapped.value().as_str(), "https://[::ffff:7f00:1]/");
    EXPECT_EQ(v4mapped.value().signature_canonical(),
              std::optional<std::string>("https://[::ffff:7f00:1]/"));

    // ASTRA6-BASE-7 + CROSS-29: host bounds, IDNA forbidden chars, ACE validation, trailing hyphen.
    EXPECT_TRUE(RelayUrl::parse("https://" + std::string(513, 'a') + "/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://" + std::string(64, 'a') + ".com/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://" + std::string(60, 'a') + "." + std::string(60, 'b') +
                                "." + std::string(60, 'c') + "." + std::string(60, 'd') + "." +
                                std::string(20, 'e') + "/")
                    .is_err());
    // IDNA dot separators, C1, bidi/ZWSP, fullwidth, combining mark.
    EXPECT_TRUE(RelayUrl::parse("https://a\xE3\x80\x82" "b/").is_err());  // U+3002
    EXPECT_TRUE(RelayUrl::parse("https://a\xEF\xBC\x8E" "b/").is_err());  // U+FF0E
    EXPECT_TRUE(RelayUrl::parse("https://a\xEF\xBD\xA1" "b/").is_err());  // U+FF61
    EXPECT_TRUE(RelayUrl::parse("https://a\xC2\x80" "b/").is_err());      // U+0080 C1
    EXPECT_TRUE(RelayUrl::parse("https://a\xE2\x80\x8B" "b/").is_err());  // U+200B ZWSP
    EXPECT_TRUE(RelayUrl::parse("https://a\xE2\x80\xAE" "b/").is_err());  // U+202E RLO
    EXPECT_TRUE(RelayUrl::parse("https://\xEF\xBC\xA1.com/").is_err());   // U+FF21 fullwidth A
    EXPECT_TRUE(RelayUrl::parse("https://a\xCC\x81.com/").is_err());      // U+0301 combining acute
    // ACE syntax checks
    EXPECT_TRUE(RelayUrl::parse("https://xn--.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://xn--abc-.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://xn--a.example/").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://xn--bcher-kva.example/").is_ok());
    // Trailing hyphen MUST remain accepted (http_and_map_test.cc:131).
    EXPECT_TRUE(RelayUrl::parse("https://hello-c-01-.com/").is_ok());

    // ASTRA6-BASE-8 + CROSS-28 + BASE-9: dot segments, path-unsafe chars, fragments.
    EXPECT_EQ(RelayUrl::parse("https://relay.example.com/a/./b/../c").value().as_str(),
              "https://relay.example.com/a/c/");
    EXPECT_EQ(RelayUrl::parse("https://relay.example.com/a/%2e%2e/b/%2E/c").value().as_str(),
              "https://relay.example.com/b/c/");
    EXPECT_EQ(RelayUrl::parse("https://relay.example.com/a/.%2E/b/%2e./c").value().as_str(),
              "https://relay.example.com/c/");
    EXPECT_TRUE(RelayUrl::parse(R"(https://relay.example.com/a"b)").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://relay.example.com/a<b>").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://relay.example.com/a`b").is_err());
    EXPECT_TRUE(RelayUrl::parse("https://relay.example.com/a{b}").is_err());

    auto base = RelayUrl::parse("https://relay.example.com/prefix/").value();
    EXPECT_TRUE(base.join("../admin").is_err());
    EXPECT_TRUE(base.join("%2e%2e/admin").is_err());
    EXPECT_TRUE(base.join("./relay").is_err());
    EXPECT_TRUE(base.join("relay#frag").is_err());
    EXPECT_TRUE(base.to_websocket_url("../relay").is_err());
    EXPECT_TRUE(base.to_websocket_url("%2e%2e/relay").is_err());
    EXPECT_TRUE(base.to_websocket_url("relay#frag", "secret").is_err());
    EXPECT_TRUE(base.to_websocket_url("relay/./x").is_err());
}

}  // namespace
}  // namespace iroh::base

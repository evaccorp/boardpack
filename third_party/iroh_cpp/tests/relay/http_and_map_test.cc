#include <gtest/gtest.h>

#include <chrono>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/ping_tracker.hpp"
#include "iroh/relay/relay_map.hpp"

namespace iroh::relay {
namespace {

using base::PublicKey;
using base::RelayUrl;
using base::SecretKey;

// -----------------------------------------------------------------------------
// http.rs tests
// -----------------------------------------------------------------------------

TEST(HttpTest, PathsJoinOntoTheRelayUrl) {
    auto join_relay = [](std::string_view base_str) {
        auto url = RelayUrl::parse(base_str);
        EXPECT_TRUE(url.is_ok()) << base_str;
        auto joined = url.value().join(RELAY_PATH);
        EXPECT_TRUE(joined.is_ok());
        return joined.value();
    };
    auto join_ping = [](std::string_view base_str) {
        auto url = RelayUrl::parse(base_str);
        EXPECT_TRUE(url.is_ok()) << base_str;
        auto joined = relay_ping_url(url.value());
        EXPECT_TRUE(joined.is_ok());
        return joined.value();
    };

    EXPECT_EQ(join_relay("https://example.com"), "https://example.com/relay");
    EXPECT_EQ(join_ping("https://example.com/"), "https://example.com/ping");
    EXPECT_EQ(join_relay("https://example.com/prefix/"), "https://example.com/prefix/relay");
    EXPECT_EQ(join_ping("https://example.com/a/b/"), "https://example.com/a/b/ping");

    // Verify relay_ws_url scheme mapping & query token behavior.
    auto https_url = RelayUrl::parse("https://example.com/prefix").value();
    auto ws_no_token = relay_ws_url(https_url);
    ASSERT_TRUE(ws_no_token.is_ok());
    EXPECT_EQ(ws_no_token.value(), "wss://example.com/prefix/relay");

    auto ws_header_mode = relay_ws_url(https_url, "my secret+token/=", /*use_query_token=*/false);
    ASSERT_TRUE(ws_header_mode.is_ok());
    EXPECT_EQ(ws_header_mode.value(), "wss://example.com/prefix/relay");

    auto ws_query_mode = relay_ws_url(https_url, "my secret+token/=", /*use_query_token=*/true);
    ASSERT_TRUE(ws_query_mode.is_ok());
    EXPECT_EQ(ws_query_mode.value(),
              "wss://example.com/prefix/relay?token=my%20secret%2Btoken%2F%3D");

    auto http_url = RelayUrl::parse("http://127.0.0.1:3340").value();
    auto ws_plain = relay_ws_url(http_url);
    ASSERT_TRUE(ws_plain.is_ok());
    EXPECT_EQ(ws_plain.value(), "ws://127.0.0.1:3340/relay");

    auto bad_scheme = RelayUrl::parse("foo://relay.example.com/").value();
    auto ws_bad = relay_ws_url(bad_scheme);
    ASSERT_TRUE(ws_bad.is_err());
    EXPECT_EQ(ws_bad.error().kind, HttpErrorKind::InvalidRelayUrl);
}

TEST(HttpTest, AllIsExhaustive) {
    EXPECT_EQ(protocol_version::ALL.size(), kProtocolVersionCount);
    EXPECT_EQ(kAllProtocolVersions.size(), 3U);

    // Newest first ordering.
    EXPECT_EQ(kAllProtocolVersions[0], ProtocolVersion::V3);
    EXPECT_EQ(kAllProtocolVersions[1], ProtocolVersion::V2);
    EXPECT_EQ(kAllProtocolVersions[2], ProtocolVersion::V1);
    EXPECT_LT(ProtocolVersion::V1, ProtocolVersion::V2);
    EXPECT_LT(ProtocolVersion::V2, ProtocolVersion::V3);

    for (ProtocolVersion v : protocol_version::ALL) {
        auto parsed = protocol_version::parse(protocol_version::to_str(v));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, v);
    }
    EXPECT_FALSE(parse_protocol_version("iroh-relay-v0").has_value());
    EXPECT_FALSE(parse_protocol_version("iroh-relay-v4").has_value());
    EXPECT_FALSE(parse_protocol_version("").has_value());

    // offered_protocols newest-first filtering.
    EXPECT_EQ(offered_protocols(ProtocolVersion::V1),
              (std::vector<std::string>{"iroh-relay-v3", "iroh-relay-v2", "iroh-relay-v1"}));
    EXPECT_EQ(offered_protocols(ProtocolVersion::V2),
              (std::vector<std::string>{"iroh-relay-v3", "iroh-relay-v2"}));
    EXPECT_EQ(offered_protocols(ProtocolVersion::V3), (std::vector<std::string>{"iroh-relay-v3"}));

    EXPECT_TRUE(is_allowed_min(ProtocolVersion::V3, ProtocolVersion::V1));
    EXPECT_TRUE(is_allowed_min(ProtocolVersion::V3, ProtocolVersion::V3));
    EXPECT_FALSE(is_allowed_min(ProtocolVersion::V2, ProtocolVersion::V3));
    EXPECT_FALSE(is_allowed_min(ProtocolVersion::V1, ProtocolVersion::V2));

    EXPECT_FALSE(binds_relay_url(ProtocolVersion::V1));
    EXPECT_FALSE(binds_relay_url(ProtocolVersion::V2));
    EXPECT_TRUE(binds_relay_url(ProtocolVersion::V3));
}

TEST(HttpTest, BearerAuthHeaderValidation) {
    auto ok = bearer_auth_header("secret_token-123.abc+=/");
    ASSERT_TRUE(ok.is_ok());
    EXPECT_EQ(ok.value(), "Bearer secret_token-123.abc+=/");

    // Reject CR, LF, NUL, DEL, and non-ASCII bytes.
    EXPECT_TRUE(bearer_auth_header("bad\r\ntoken").is_err());
    EXPECT_TRUE(bearer_auth_header("bad\ntoken").is_err());
    EXPECT_TRUE(bearer_auth_header("bad\rtoken").is_err());
    EXPECT_TRUE(bearer_auth_header(std::string_view("bad\0token", 9)).is_err());
    EXPECT_TRUE(bearer_auth_header("bad\x7ftoken").is_err());
    EXPECT_TRUE(bearer_auth_header("bad\x1ftoken").is_err());
    EXPECT_TRUE(bearer_auth_header("non-ascii-\xC3\xA9").is_err());

    auto err = bearer_auth_header("bad\r\n");
    ASSERT_TRUE(err.is_err());
    EXPECT_EQ(err.error().kind, HttpErrorKind::InvalidAuthToken);
}

// -----------------------------------------------------------------------------
// relay_map.rs tests
// -----------------------------------------------------------------------------

TEST(RelayMapTest, RelayMapExtend) {
    std::vector<RelayUrl> urls1 = {
        RelayUrl::parse("https://hello-a-01.com").value(),
        RelayUrl::parse("https://hello-b-01.com").value(),
        RelayUrl::parse("https://hello-c-01-.com").value(),
    };
    std::vector<RelayUrl> urls2 = {
        RelayUrl::parse("https://hello-a-02.com").value(),
        RelayUrl::parse("https://hello-b-02.com").value(),
        RelayUrl::parse("https://hello-c-02-.com").value(),
    };

    RelayMap map1 = RelayMap::from_urls(urls1);
    RelayMap map2 = RelayMap::from_urls(urls2);

    EXPECT_NE(map1, map2);
    EXPECT_EQ(map1.len(), 3U);
    EXPECT_FALSE(map1.is_empty());

    std::vector<RelayConfig> combined = map1.relays();
    auto relays2 = map2.relays();
    combined.insert(combined.end(), relays2.begin(), relays2.end());
    RelayMap map3 = RelayMap::from_configs(combined);
    EXPECT_EQ(map3.len(), 6U);

    map1.extend(map2);
    EXPECT_EQ(map3, map1);
}

TEST(RelayMapTest, ConstructorsAuthTokenAndJson) {
    RelayMap empty = RelayMap::empty();
    EXPECT_TRUE(empty.is_empty());
    EXPECT_EQ(empty.len(), 0U);

    auto map_res = RelayMap::try_from_strs({"https://relay1.example.com", "https://relay2.example.com"});
    ASSERT_TRUE(map_res.is_ok());
    RelayMap map = std::move(map_res).value();
    EXPECT_EQ(map.len(), 2U);

    auto u1 = RelayUrl::parse("https://relay1.example.com/").value();
    auto u2 = RelayUrl::parse("https://relay2.example.com/").value();
    auto u3 = RelayUrl::parse("https://relay3.example.com/").value();

    EXPECT_TRUE(map.contains(u1));
    ASSERT_TRUE(map.get(u1).has_value());
    ASSERT_TRUE(map.get(u1)->quic.has_value());
    EXPECT_EQ(map.get(u1)->quic->port, kDefaultRelayQuicPort);
    EXPECT_FALSE(map.get(u1)->auth_token.has_value());

    RelayMap with_tok = map.with_auth_token("tok-123");
    EXPECT_EQ(with_tok.get(u1)->auth_token, std::optional<std::string>("tok-123"));
    EXPECT_EQ(with_tok.get(u2)->auth_token, std::optional<std::string>("tok-123"));
    // Original map unaffected; entries added later don't retroactively receive the token.
    EXPECT_FALSE(map.get(u1)->auth_token.has_value());
    with_tok.insert(RelayConfig::from_url(u3));
    EXPECT_FALSE(with_tok.get(u3)->auth_token.has_value());

    auto removed = with_tok.remove(u3);
    EXPECT_TRUE(removed.has_value());
    EXPECT_FALSE(with_tok.contains(u3));

    // JSON roundtrip on RelayConfig.
    RelayConfig cfg = RelayConfig(u1, RelayQuicConfig(9000), "secret");
    nlohmann::json j = cfg;
    auto decoded = relay_config_from_json(j);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), cfg);
}

// -----------------------------------------------------------------------------
// key_cache.rs tests
// -----------------------------------------------------------------------------

TEST(KeyCacheTest, LruEvictionAndValidation) {
    KeyCache cache(/*capacity=*/2);
    EXPECT_TRUE(cache.is_enabled());
    EXPECT_EQ(cache.capacity(), 2U);

    std::array<uint8_t, 32> s1{}, s2{}, s3{};
    s1.fill(1);
    s2.fill(2);
    s3.fill(3);
    const PublicKey k1 = SecretKey::from_bytes(s1).public_key();
    const PublicKey k2 = SecretKey::from_bytes(s2).public_key();
    const PublicKey k3 = SecretKey::from_bytes(s3).public_key();

    // First lookup misses, second hits.
    auto r1 = cache.key_from_slice(k1.as_span());
    ASSERT_TRUE(r1.is_ok());
    EXPECT_EQ(r1.value(), k1);
    EXPECT_EQ(cache.misses(), 1U);
    EXPECT_EQ(cache.hits(), 0U);

    auto r1_again = cache.key_from_slice(k1.as_span());
    ASSERT_TRUE(r1_again.is_ok());
    EXPECT_EQ(r1_again.value(), k1);
    EXPECT_EQ(cache.hits(), 1U);

    // Insert k2, touch k1 so k2 becomes LRU, then insert k3 -> evicts k2, keeps k1 & k3.
    ASSERT_TRUE(cache.key_from_slice(k2.as_span()).is_ok());
    ASSERT_TRUE(cache.key_from_slice(k1.as_span()).is_ok());
    EXPECT_EQ(cache.hits(), 2U);
    EXPECT_EQ(cache.misses(), 2U);

    ASSERT_TRUE(cache.key_from_slice(k3.as_span()).is_ok());
    EXPECT_EQ(cache.len(), 2U);
    EXPECT_EQ(cache.misses(), 3U);

    // k1 is still cached (hit), k2 was evicted (miss).
    ASSERT_TRUE(cache.key_from_slice(k1.as_span()).is_ok());
    EXPECT_EQ(cache.hits(), 3U);
    ASSERT_TRUE(cache.key_from_slice(k2.as_span()).is_ok());
    EXPECT_EQ(cache.misses(), 4U);

    // Wrong length returns error matching PublicKey::try_from without polluting cache.
    std::array<uint8_t, 16> short_bytes{};
    auto short_res = cache.key_from_slice(short_bytes);
    ASSERT_TRUE(short_res.is_err());
    EXPECT_EQ(short_res.error().kind, PublicKey::try_from(short_bytes).error().kind);
    EXPECT_EQ(cache.len(), 2U);

    // Invalid off-curve 32-byte key is rejected and NOT cached.
    std::array<uint8_t, 32> invalid_point{};
    invalid_point[0] = 2;  // y = 2 is not a valid compressed Edwards25519 point.
    // Find a definitely off-curve point if y=2 happened to be on curve.
    while (PublicKey::from_bytes(invalid_point).is_ok()) {
        ++invalid_point[0];
    }
    const size_t len_before = cache.len();
    auto bad_res = cache.key_from_slice(invalid_point);
    EXPECT_TRUE(bad_res.is_err());
    EXPECT_EQ(cache.len(), len_before);
}

TEST(KeyCacheTest, DisabledCacheHasZeroOverhead) {
    KeyCache disabled = KeyCache::disabled();
    EXPECT_FALSE(disabled.is_enabled());
    EXPECT_EQ(disabled.capacity(), 0U);

    std::array<uint8_t, 32> seed{};
    seed.fill(42);
    const PublicKey k = SecretKey::from_bytes(seed).public_key();

    auto r = disabled.key_from_slice(k.as_span());
    ASSERT_TRUE(r.is_ok());
    EXPECT_EQ(r.value(), k);
    EXPECT_EQ(disabled.len(), 0U);
    EXPECT_EQ(disabled.hits(), 0U);
    EXPECT_EQ(disabled.misses(), 0U);
}

// -----------------------------------------------------------------------------
// ping_tracker.rs tests
// -----------------------------------------------------------------------------

TEST(PingTrackerTest, DynamicTimeoutClampingAndStalePongs) {
    using namespace std::chrono_literals;

    PingTracker tracker;
    EXPECT_EQ(tracker.max_timeout(), 5000ms);
    EXPECT_EQ(tracker.ping_timeout(), 5000ms);
    EXPECT_FALSE(tracker.has_pending_ping());
    EXPECT_FALSE(tracker.deadline().has_value());

    // First ping uses max_timeout (5000ms).
    const auto p1 = tracker.new_ping(1000ms);
    EXPECT_TRUE(tracker.has_pending_ping());
    EXPECT_EQ(tracker.deadline(), std::optional<std::chrono::microseconds>(6000ms));

    // Unrelated pong is ignored.
    std::array<uint8_t, 8> wrong = p1;
    wrong[0] ^= 0xFFU;
    EXPECT_FALSE(tracker.pong_received(wrong, 1010ms));
    EXPECT_TRUE(tracker.has_pending_ping());

    // Second ping supersedes the first; stale pong for p1 must be ignored.
    const auto p2 = tracker.new_ping(1100ms);
    EXPECT_FALSE(tracker.pong_received(p1, 1110ms));
    EXPECT_TRUE(tracker.has_pending_ping());

    // Matching p2 after 10ms -> RTT = 10ms -> 3x = 30ms -> clamped to MIN (500ms).
    EXPECT_TRUE(tracker.pong_received(p2, 1110ms));
    EXPECT_FALSE(tracker.has_pending_ping());
    EXPECT_EQ(tracker.last_rtt(), std::optional<std::chrono::microseconds>(10ms));
    EXPECT_EQ(tracker.ping_timeout(), 500ms);

    // RTT = 400ms -> 3x = 1200ms (within [500ms, 5000ms]).
    const auto p3 = tracker.new_ping(2000ms);
    EXPECT_EQ(tracker.deadline(), std::optional<std::chrono::microseconds>(2500ms));
    EXPECT_TRUE(tracker.pong_received(p3, 2400ms));
    EXPECT_EQ(tracker.last_rtt(), std::optional<std::chrono::microseconds>(400ms));
    EXPECT_EQ(tracker.ping_timeout(), 1200ms);

    // RTT = 3000ms -> 3x = 9000ms -> clamped to max_timeout (5000ms).
    const auto p4 = tracker.new_ping_with_timeout(3000ms, 4000ms);
    EXPECT_TRUE(tracker.pong_received(p4, 6000ms));
    EXPECT_EQ(tracker.last_rtt(), std::optional<std::chrono::microseconds>(3000ms));
    EXPECT_EQ(tracker.ping_timeout(), 5000ms);

    // Timeout check before & at deadline.
    (void)tracker.new_ping_with_timeout(10000ms, 1000ms);
    EXPECT_FALSE(tracker.check_timeout(10999ms));
    EXPECT_TRUE(tracker.has_pending_ping());
    EXPECT_TRUE(tracker.check_timeout(11000ms));
    EXPECT_FALSE(tracker.has_pending_ping());
    // Does not fire twice after clearing.
    EXPECT_FALSE(tracker.check_timeout(12000ms));
}

// -----------------------------------------------------------------------------
// Security regression tests (RELAY-1, RELAY-3, RELAY-4)
// -----------------------------------------------------------------------------

TEST(HttpTest, PingAndWsUrlRejectUnsafeSchemesAndUserinfo) {
    // relay_ping_url must strictly enforce http:// or https://.
    for (std::string_view bad : {
             "ws://relay.example.com/",
             "wss://relay.example.com/",
             "foo://relay.example.com/",
             "ftp://relay.example.com/",
             "file://relay.example.com/",
         }) {
        auto parsed = RelayUrl::parse(bad);
        if (parsed.is_ok()) {
            auto ping = relay_ping_url(parsed.value());
            EXPECT_TRUE(ping.is_err()) << "Expected ping rejection for: " << bad;
            EXPECT_EQ(ping.error().kind, HttpErrorKind::InvalidRelayUrl);
        }
    }

    // Empty default-constructed RelayUrl must be rejected by both helpers.
    const RelayUrl empty_url{};
    EXPECT_FALSE(is_safe_relay_url(empty_url));
    EXPECT_TRUE(relay_ws_url(empty_url).is_err());
    EXPECT_TRUE(relay_ping_url(empty_url).is_err());

    // Userinfo URLs (even if RelayUrl::parse permits user@host) must be rejected by
    // relay_ws_url and relay_ping_url to prevent authority confusion / v3 URL-binding bypass.
    auto with_userinfo = RelayUrl::parse("https://user:pass@relay.example.com/");
    if (with_userinfo.is_ok()) {
        EXPECT_FALSE(is_safe_relay_url(with_userinfo.value()));
        EXPECT_TRUE(relay_ws_url(with_userinfo.value()).is_err());
        EXPECT_TRUE(relay_ping_url(with_userinfo.value()).is_err());
    }
}

TEST(RelayMapTest, RejectsInvalidAndOverflowingQuicPortsInJson) {
    const auto base_url = RelayUrl::parse("https://relay.example.com/").value();

    // Out-of-range / zero / negative / wrong-type ports must fail relay_config_from_json
    // instead of silently truncating uint16_t.
    for (const nlohmann::json& bad_port : {
             nlohmann::json(0),
             nlohmann::json(65536),
             nlohmann::json(70000U),
             nlohmann::json(-1),
             nlohmann::json(7842.5),
             nlohmann::json(true),
             nlohmann::json("7842"),
         }) {
        nlohmann::json j = {{"url", base_url.as_str()}, {"quic", {{"port", bad_port}}}};
        auto res = relay_config_from_json(j);
        EXPECT_TRUE(res.is_err()) << "Expected rejection for port=" << bad_port.dump();
    }

    // Valid parsed & C++-constructed ports in 1..65535 succeed.
    auto parsed_ok = relay_config_from_json(
        nlohmann::json::parse(R"({"url":"https://relay.example.com/","quic":{"port":65535}})"));
    ASSERT_TRUE(parsed_ok.is_ok());
    ASSERT_TRUE(parsed_ok.value().quic.has_value());
    EXPECT_EQ(parsed_ok.value().quic->port, 65535U);

    // Direct from_json(RelayQuicConfig) falls back to default port on overflow instead of wrapping.
    RelayQuicConfig qcfg;
    from_json(nlohmann::json{{"port", 65536}}, qcfg);
    EXPECT_EQ(qcfg.port, kDefaultRelayQuicPort);
    from_json(nlohmann::json{{"port", 0}}, qcfg);
    EXPECT_EQ(qcfg.port, kDefaultRelayQuicPort);
    from_json(nlohmann::json{{"port", -5}}, qcfg);
    EXPECT_EQ(qcfg.port, kDefaultRelayQuicPort);
    from_json(nlohmann::json{{"port", 65535}}, qcfg);
    EXPECT_EQ(qcfg.port, 65535U);
}

TEST(KeyCacheTest, SeededHashHandlesManyDistinctValidKeysCleanly) {
    KeyCache cache(/*capacity=*/256);
    std::vector<PublicKey> keys;
    keys.reserve(300);
    for (uint32_t i = 0; i < 300; ++i) {
        std::array<uint8_t, 32> seed{};
        seed[0] = static_cast<uint8_t>(i & 0xFFU);
        seed[1] = static_cast<uint8_t>((i >> 8) & 0xFFU);
        seed[2] = 0x5AU;
        keys.push_back(SecretKey::from_bytes(seed).public_key());
        auto r = cache.key_from_slice(keys.back().as_span());
        ASSERT_TRUE(r.is_ok());
        EXPECT_EQ(r.value(), keys.back());
    }
    EXPECT_EQ(cache.len(), 256U);
    EXPECT_EQ(cache.misses(), 300U);
    // Most recent 256 keys hit cache.
    for (size_t i = 44; i < 300; ++i) {
        auto r = cache.key_from_slice(keys[i].as_span());
        ASSERT_TRUE(r.is_ok());
        EXPECT_EQ(r.value(), keys[i]);
    }
    EXPECT_EQ(cache.hits(), 256U);
}

TEST(KeyCacheTest, NonCopyableExplicitMovePreservesLruAndStats) {
    static_assert(!std::is_copy_constructible_v<KeyCache>);
    static_assert(!std::is_copy_assignable_v<KeyCache>);
    static_assert(std::is_move_constructible_v<KeyCache>);
    static_assert(std::is_move_assignable_v<KeyCache>);

    KeyCache cache(/*capacity=*/2);
    const PublicKey k1 = SecretKey::from_bytes(std::array<uint8_t, 32>{1}).public_key();
    const PublicKey k2 = SecretKey::from_bytes(std::array<uint8_t, 32>{2}).public_key();
    const PublicKey k3 = SecretKey::from_bytes(std::array<uint8_t, 32>{3}).public_key();
    ASSERT_TRUE(cache.key_from_slice(k1.as_span()).is_ok());
    ASSERT_TRUE(cache.key_from_slice(k2.as_span()).is_ok());
    ASSERT_TRUE(cache.key_from_slice(k1.as_span()).is_ok());  // hit; k2 is now LRU

    KeyCache moved(std::move(cache));
    EXPECT_EQ(cache.len(), 0U);
    EXPECT_EQ(cache.hits(), 0U);
    EXPECT_EQ(cache.misses(), 0U);
    EXPECT_EQ(moved.len(), 2U);
    EXPECT_EQ(moved.hits(), 1U);
    EXPECT_EQ(moved.misses(), 2U);

    // Inserting k3 evicts k2 (LRU), verifying moved LRU iterators remain valid.
    ASSERT_TRUE(moved.key_from_slice(k3.as_span()).is_ok());
    EXPECT_EQ(moved.len(), 2U);
    EXPECT_TRUE(moved.key_from_slice(k1.as_span()).is_ok());
    EXPECT_EQ(moved.hits(), 2U);

    KeyCache dst(/*capacity=*/1);
    dst = std::move(moved);
    EXPECT_EQ(moved.len(), 0U);
    EXPECT_EQ(moved.hits(), 0U);
    EXPECT_EQ(moved.misses(), 0U);
    EXPECT_EQ(dst.len(), 2U);
    EXPECT_EQ(dst.hits(), 2U);

    // Self-move must remain safe and valid.
    KeyCache* self_ptr = &dst;
    dst = std::move(*self_ptr);
    EXPECT_EQ(dst.len(), 2U);
}

TEST(PingTrackerTest, ExtremeTimestampsAndRttSaturateWithoutOverflow) {
    PingTracker tracker(std::chrono::microseconds{std::numeric_limits<int64_t>::max()});
    const auto now = std::chrono::microseconds{std::numeric_limits<int64_t>::min()};
    const std::array<uint8_t, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
    tracker.start_ping_with_payload(now, payload,
                                    std::chrono::microseconds{std::numeric_limits<int64_t>::max()});
    EXPECT_TRUE(tracker.pong_received(payload, std::chrono::microseconds{100}));
    EXPECT_EQ(tracker.ping_timeout().count(), std::numeric_limits<int64_t>::max());

    tracker.start_ping_with_payload(
        std::chrono::microseconds{std::numeric_limits<int64_t>::max() - 5},
        payload,
        std::chrono::microseconds{1000});
    ASSERT_TRUE(tracker.deadline().has_value());
    EXPECT_EQ(tracker.deadline()->count(), std::numeric_limits<int64_t>::max());
}

TEST(RelayMapTest, RejectsEmptyOrMismatchedUrlAndInvalidAuthTokenJson) {
    const RelayUrl u1 = RelayUrl::parse("https://one.relay.example.com/").value();
    const RelayUrl u2 = RelayUrl::parse("https://two.relay.example.com/").value();
    RelayMap map;

    EXPECT_FALSE(map.insert(RelayUrl{}, RelayConfig(u1)).has_value());
    EXPECT_EQ(map.size(), 0U);

    EXPECT_FALSE(map.insert(u1, RelayConfig(u2)).has_value());
    EXPECT_EQ(map.size(), 0U);

    RelayConfig empty_url_cfg{};
    empty_url_cfg.auth_token = "tok";
    EXPECT_FALSE(map.insert(u1, empty_url_cfg).has_value());
    ASSERT_TRUE(map.contains(u1));
    EXPECT_EQ(map.get(u1)->url, u1);
    EXPECT_EQ(map.get(u1)->auth_token, std::optional<std::string>("tok"));

    auto bad_tok = relay_config_from_json(
        nlohmann::json::parse(R"({"url":"https://one.relay.example.com/","auth_token":123})"));
    EXPECT_TRUE(bad_tok.is_err());

    auto null_tok = relay_config_from_json(
        nlohmann::json::parse(R"({"url":"https://one.relay.example.com/","auth_token":null})"));
    ASSERT_TRUE(null_tok.is_ok());
    EXPECT_FALSE(null_tok.value().auth_token.has_value());
}

}  // namespace
}  // namespace iroh::relay

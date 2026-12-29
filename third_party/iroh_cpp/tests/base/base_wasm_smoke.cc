#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "iroh/base/encoding.hpp"
#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/postcard.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/varint.hpp"

int main() {
    using namespace iroh::base;

    // 1. Keygen, sign, strict verify, Rust snapshot checks on 32-bit wasm32.
    std::array<uint8_t, 32> seed42{};
    seed42.fill(42);
    auto sk = SecretKey::from_bytes(seed42);
    auto pk = sk.public_key();
    if (pk.to_string() != "197f6b23e16c8532c6abc838facd5ea789be0c76b2920334039bfa8b3d368d61") {
        std::fprintf(stderr, "FAIL: pk42 mismatch\n");
        return 1;
    }
    const std::string msg = "wasm-base-check";
    auto msg_span =
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
    auto sig = sk.sign(msg_span);
    if (!pk.verify(msg_span, sig).is_ok()) {
        std::fprintf(stderr, "FAIL: verify failed\n");
        return 1;
    }
    std::array<uint8_t, 32> bad_pt{};
    bad_pt[0] = 2;
    if (PublicKey::from_bytes(bad_pt).is_ok()) {
        std::fprintf(stderr, "FAIL: invalid point accepted\n");
        return 1;
    }
    std::array<uint8_t, 32> zero_pt{};
    auto weak_pk = PublicKey::from_bytes(zero_pt);
    if (!weak_pk.is_ok() || weak_pk.value().verify(msg_span, sig).is_ok()) {
        std::fprintf(stderr, "FAIL: weak key check failed\n");
        return 1;
    }

    // 2. RelayUrl canonicalization + IDNA punycode + IPv6 compression.
    auto u1 = RelayUrl::parse("https://Bücher.example/");
    if (!u1.is_ok() || u1.value().signature_canonical() != "https://xn--bcher-kva.example/") {
        std::fprintf(stderr, "FAIL: punycode canonical failed\n");
        return 1;
    }
    auto u2 = RelayUrl::parse("http://[0:0::1]:3340/");
    if (!u2.is_ok() || u2.value().signature_canonical() != "http://[::1]:3340/") {
        std::fprintf(stderr, "FAIL: ipv6 canonical failed\n");
        return 1;
    }

    // 3. Postcard EndpointAddr + QUIC VarInt roundtrip.
    EndpointAddr ep(pk);
    ep.with_relay_url(RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value())
        .with_ip_addr(SocketAddr::parse("127.0.0.1:7842").value());
    PostcardEncoder enc;
    ep.encode_postcard(enc);
    PostcardDecoder dec(enc.bytes());
    auto back = EndpointAddr::decode_postcard(dec);
    if (!back.is_ok() || !dec.finish().is_ok() || back.value() != ep) {
        std::fprintf(stderr, "FAIL: EndpointAddr postcard roundtrip failed\n");
        return 1;
    }

    std::vector<uint8_t> vi;
    if (!quic_varint_encode(151288809941952652ULL, vi).is_ok()) {
        std::fprintf(stderr, "FAIL: varint encode failed\n");
        return 1;
    }
    std::span<const uint8_t> vi_sp(vi);
    auto vi_dec = quic_varint_decode(vi_sp);
    if (!vi_dec.is_ok() || vi_dec.value() != 151288809941952652ULL) {
        std::fprintf(stderr, "FAIL: varint decode failed\n");
        return 1;
    }

    std::printf("[base_wasm_smoke] PASS pk=%s spki=%zu\n", pk.fmt_short().c_str(),
                pk.to_spki_der().size());
    return 0;
}

#include "iroh/dns/pkarr.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <sstream>

namespace iroh::dns {
namespace {

constexpr uint64_t kMaxBep44Timestamp = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

std::atomic<uint64_t> g_last_timestamp{0};

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}  // namespace

// --- Timestamp ---

Timestamp Timestamp::now() noexcept {
    auto dur = std::chrono::system_clock::now().time_since_epoch();
    auto count = std::chrono::duration_cast<std::chrono::microseconds>(dur).count();
    uint64_t micros =
        (count < 0) ? 0u : std::min<uint64_t>(static_cast<uint64_t>(count), kMaxBep44Timestamp);
    uint64_t last = g_last_timestamp.load(std::memory_order_relaxed);
    while (true) {
        uint64_t bumped = (last >= kMaxBep44Timestamp) ? kMaxBep44Timestamp : (last + 1);
        uint64_t next = std::max(micros, bumped);
        if (g_last_timestamp.compare_exchange_weak(last, next, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
            return Timestamp(next);
        }
    }
}

std::array<uint8_t, 8> Timestamp::to_be_bytes() const noexcept {
    std::array<uint8_t, 8> out{};
    for (int i = 0; i < 8; ++i) {
        out[static_cast<size_t>(i)] = static_cast<uint8_t>((micros_ >> ((7 - i) * 8)) & 0xFFU);
    }
    return out;
}

Timestamp Timestamp::from_be_bytes(std::span<const uint8_t, 8> bytes) noexcept {
    uint64_t v = 0;
    for (uint8_t b : bytes) {
        v = (v << 8) | static_cast<uint64_t>(b);
    }
    return Timestamp(v);
}

// --- BEP-44 & Name Normalization ---

std::vector<uint8_t> bep44_signable(uint64_t timestamp, std::span<const uint8_t> encoded_dns) {
    std::string prefix =
        "3:seqi" + std::to_string(timestamp) + "e1:v" + std::to_string(encoded_dns.size()) + ":";
    std::vector<uint8_t> out;
    out.reserve(prefix.size() + encoded_dns.size());
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(prefix.data()),
               reinterpret_cast<const uint8_t*>(prefix.data()) + prefix.size());
    out.insert(out.end(), encoded_dns.begin(), encoded_dns.end());
    return out;
}

std::string normalize_pkarr_name(std::string_view origin, std::string_view name) {
    if (!name.empty() && name.back() == '.') {
        name.remove_suffix(1);
    }
    std::string origin_lower = ascii_lower(origin);
    std::string name_lower = ascii_lower(name);
    // Extract last label.
    size_t last_dot = name_lower.rfind('.');
    std::string_view last =
        (last_dot == std::string::npos) ? std::string_view(name_lower)
                                        : std::string_view(name_lower).substr(last_dot + 1);
    if (last == origin_lower) {
        return name_lower;
    }
    if (last == "@" || last.empty()) {
        return origin_lower;
    }
    return name_lower + "." + origin_lower;
}

// --- SignedPacket ---

Result<SignedPacket, SignedPacketBuildError> SignedPacket::from_txt_strings(
    const base::SecretKey& secret_key,
    std::string_view name,
    const std::vector<std::string>& values,
    uint32_t ttl,
    std::optional<Timestamp> timestamp_override) {
    const base::PublicKey pk = secret_key.public_key();
    const std::string origin = pk.to_z32();
    const std::string normalized = normalize_pkarr_name(origin, name);

    auto dns_res = encode_dns_txt_reply(normalized, values, ttl);
    if (dns_res.is_err()) {
        if (dns_res.error().kind == DnsWireErrorKind::PacketTooLarge) {
            return Err(SignedPacketBuildError{SignedPacketBuildErrorKind::PacketTooLarge,
                                              dns_res.error().message});
        }
        return Err(SignedPacketBuildError{SignedPacketBuildErrorKind::DnsError,
                                          dns_res.error().message});
    }
    const auto& encoded_packet = dns_res.value();
    if (encoded_packet.size() > kMaxDnsPacketSize) {
        return Err(SignedPacketBuildError{SignedPacketBuildErrorKind::PacketTooLarge,
                                          "DNS packet exceeds 1000 bytes"});
    }

    const Timestamp ts = timestamp_override.value_or(Timestamp::now());
    if (ts.as_micros() > kMaxBep44Timestamp) {
        return Err(SignedPacketBuildError{SignedPacketBuildErrorKind::DnsError,
                                          "timestamp exceeds BEP-44 INT64_MAX"});
    }
    const auto msg = bep44_signable(ts.as_micros(), encoded_packet);
    const base::Signature sig = secret_key.sign(msg);

    std::vector<uint8_t> bytes;
    bytes.reserve(kPkarrHeaderSize + encoded_packet.size());
    const auto& pk_bytes = pk.as_bytes();
    const auto& sig_bytes = sig.to_bytes();
    const auto ts_bytes = ts.to_be_bytes();
    bytes.insert(bytes.end(), pk_bytes.begin(), pk_bytes.end());
    bytes.insert(bytes.end(), sig_bytes.begin(), sig_bytes.end());
    bytes.insert(bytes.end(), ts_bytes.begin(), ts_bytes.end());
    bytes.insert(bytes.end(), encoded_packet.begin(), encoded_packet.end());

    return SignedPacket(std::move(bytes));
}

Result<SignedPacket, SignedPacketVerifyError> SignedPacket::from_bytes(
    std::span<const uint8_t> bytes) {
    if (bytes.size() < kPkarrHeaderSize) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooShort,
                                           "SignedPacket shorter than 104-byte header"});
    }
    if (bytes.size() > kMaxSignedPacketSize) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooLarge,
                                           "SignedPacket exceeds 1104-byte maximum"});
    }

    auto pk_res = base::PublicKey::try_from(bytes.subspan(0, 32));
    if (pk_res.is_err()) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::InvalidKey,
                                           pk_res.error().message});
    }
    const base::Signature sig =
        base::Signature::from_bytes(std::span<const uint8_t, 64>(bytes.data() + 32, 64));
    const Timestamp ts =
        Timestamp::from_be_bytes(std::span<const uint8_t, 8>(bytes.data() + 96, 8));
    if (ts.as_micros() > kMaxBep44Timestamp) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::InvalidTimestamp,
                                           "timestamp exceeds BEP-44 INT64_MAX"});
    }
    const auto encoded_dns = bytes.subspan(kPkarrHeaderSize);

    const auto msg = bep44_signable(ts.as_micros(), encoded_dns);
    auto verify_res = pk_res.value().verify(msg, sig);
    if (verify_res.is_err()) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::SignatureError,
                                           verify_res.error().message});
    }

    auto dns_res = decode_dns_packet(encoded_dns);
    if (dns_res.is_err()) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::DnsError,
                                           dns_res.error().message});
    }

    return SignedPacket(std::vector<uint8_t>(bytes.begin(), bytes.end()));
}

Result<SignedPacket, SignedPacketVerifyError> SignedPacket::from_relay_payload(
    const base::PublicKey& public_key,
    std::span<const uint8_t> payload) {
    if (payload.size() > kMaxSignedPacketSize - 32) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooLarge,
                                           "Pkarr relay payload exceeds 1072 bytes"});
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(32 + payload.size());
    const auto& pk_bytes = public_key.as_bytes();
    bytes.insert(bytes.end(), pk_bytes.begin(), pk_bytes.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return from_bytes(bytes);
}

Result<SignedPacket, SignedPacketVerifyError> SignedPacket::from_bytes_unchecked(
    std::span<const uint8_t> bytes) {
    if (bytes.size() < kPkarrHeaderSize) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooShort,
                                           "SignedPacket shorter than 104-byte header"});
    }
    if (bytes.size() > kMaxSignedPacketSize) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooLarge,
                                           "SignedPacket exceeds 1104-byte maximum"});
    }
    auto pk_res = base::PublicKey::try_from(bytes.subspan(0, 32));
    if (pk_res.is_err()) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::InvalidKey,
                                           pk_res.error().message});
    }
    const Timestamp ts =
        Timestamp::from_be_bytes(std::span<const uint8_t, 8>(bytes.data() + 96, 8));
    if (ts.as_micros() > kMaxBep44Timestamp) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::InvalidTimestamp,
                                           "timestamp exceeds BEP-44 INT64_MAX"});
    }
    auto dns_res = decode_dns_packet(bytes.subspan(kPkarrHeaderSize));
    if (dns_res.is_err()) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::DnsError,
                                           dns_res.error().message});
    }
    return SignedPacket(std::vector<uint8_t>(bytes.begin(), bytes.end()));
}

Result<SignedPacket, SignedPacketVerifyError> SignedPacket::from_parts_unchecked(
    std::span<const uint8_t> public_key,
    std::span<const uint8_t> signature,
    Timestamp timestamp,
    std::span<const uint8_t> encoded_packet) {
    if (public_key.size() != 32 || signature.size() != 64) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooShort,
                                           "expected 32B pubkey and 64B signature"});
    }
    if (encoded_packet.size() > kMaxDnsPacketSize) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::TooLarge,
                                           "encoded DNS packet > 1000 bytes"});
    }
    if (timestamp.as_micros() > kMaxBep44Timestamp) {
        return Err(SignedPacketVerifyError{SignedPacketVerifyErrorKind::InvalidTimestamp,
                                           "timestamp exceeds BEP-44 INT64_MAX"});
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(kPkarrHeaderSize + encoded_packet.size());
    const auto ts_bytes = timestamp.to_be_bytes();
    bytes.insert(bytes.end(), public_key.begin(), public_key.end());
    bytes.insert(bytes.end(), signature.begin(), signature.end());
    bytes.insert(bytes.end(), ts_bytes.begin(), ts_bytes.end());
    bytes.insert(bytes.end(), encoded_packet.begin(), encoded_packet.end());
    return from_bytes_unchecked(bytes);
}

std::vector<uint8_t> SignedPacket::to_relay_payload() const {
    if (bytes_.size() <= 32) return {};
    return std::vector<uint8_t>(bytes_.begin() + 32, bytes_.end());
}

base::PublicKey SignedPacket::public_key() const {
    if (bytes_.size() < kPkarrHeaderSize) {
        return base::PublicKey{};
    }
    auto pk = base::PublicKey::try_from(std::span<const uint8_t>(bytes_.data(), 32));
    if (pk.is_err()) {
        return base::PublicKey{};
    }
    return pk.value();
}

base::Signature SignedPacket::signature() const {
    if (bytes_.size() < kPkarrHeaderSize) {
        return base::Signature{};
    }
    return base::Signature::from_bytes(std::span<const uint8_t, 64>(bytes_.data() + 32, 64));
}

Timestamp SignedPacket::timestamp() const noexcept {
    if (bytes_.size() < kPkarrHeaderSize) {
        return Timestamp{};
    }
    return Timestamp::from_be_bytes(std::span<const uint8_t, 8>(bytes_.data() + 96, 8));
}

std::span<const uint8_t> SignedPacket::encoded_packet() const noexcept {
    if (bytes_.size() <= kPkarrHeaderSize) return {};
    return std::span<const uint8_t>(bytes_.data() + kPkarrHeaderSize,
                                    bytes_.size() - kPkarrHeaderSize);
}

std::vector<std::string> SignedPacket::txt_records(std::string_view name) const {
    std::vector<std::string> out;
    if (bytes_.size() < kPkarrHeaderSize) return out;
    const std::string origin = public_key().to_z32();
    const std::string name_lower = ascii_lower(name);
    const std::string normalized = normalize_pkarr_name(origin, name_lower);
    auto parsed = decode_dns_packet(encoded_packet());
    if (parsed.is_err()) return out;

    for (const auto& rr : parsed.value().txt_answers) {
        if (ascii_lower(rr.name) == normalized) {
            out.push_back(rr.joined_text());
        } else if (auto rel = strip_dns_zone(rr.name, origin);
                   rel.has_value() && ascii_lower(*rel) == name_lower) {
            out.push_back(rr.joined_text());
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> SignedPacket::all_txt_records() const {
    std::vector<std::pair<std::string, std::string>> out;
    if (bytes_.size() < kPkarrHeaderSize) return out;
    const std::string origin = public_key().to_z32();
    auto parsed = decode_dns_packet(encoded_packet());
    if (parsed.is_err()) return out;

    for (const auto& rr : parsed.value().txt_answers) {
        auto rel = strip_dns_zone(rr.name, origin);
        if (!rel.has_value()) {
            continue;
        }
        out.emplace_back(std::move(*rel), rr.joined_text());
    }
    return out;
}

bool SignedPacket::more_recent_than(const SignedPacket& other) const noexcept {
    if (timestamp() == other.timestamp()) {
        auto a = encoded_packet();
        auto b = other.encoded_packet();
        return std::lexicographical_compare(b.begin(), b.end(), a.begin(), a.end());
    }
    return timestamp() > other.timestamp();
}

std::string SignedPacket::to_string() const {
    if (bytes_.size() < kPkarrHeaderSize) {
        return "SignedPacket (<empty>)\n";
    }
    std::ostringstream oss;
    oss << "SignedPacket (" << public_key().to_z32() << "):\n";
    oss << "  timestamp: " << timestamp().as_micros() << "us\n";
    for (const auto& [rel, val] : all_txt_records()) {
        oss << "  " << rel << " TXT \"" << val << "\"\n";
    }
    return oss.str();
}

}  // namespace iroh::dns

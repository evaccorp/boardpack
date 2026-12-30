#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/result.hpp"

namespace iroh::dns {

/// Maximum size of the encoded DNS packet inside a Pkarr signed packet (BEP-44 limit).
inline constexpr size_t kMaxDnsPacketSize = 1000;
/// Maximum RFC 1035 wire DNS packet size accepted by `decode_dns_packet`.
inline constexpr size_t kMaxWireDnsPacketSize = 65535;
inline constexpr size_t kDnsHeaderSize = 12;
inline constexpr uint16_t kDnsTypeTxt = 16;
inline constexpr uint16_t kDnsClassIn = 1;

enum class DnsWireErrorKind {
    PacketTooShort,
    PacketTooLarge,
    InvalidHeader,
    InvalidName,
    CompressionLoop,
    InvalidPointer,
    TruncatedRecord,
    TrailingBytes,
    InvalidTxtRdata,
    InvalidUtf8,
};

struct DnsWireError {
    DnsWireErrorKind kind;
    std::string message;

    bool operator==(const DnsWireError& other) const = default;
};

/// A parsed or to-be-encoded DNS TXT answer record.
struct DnsTxtRecord {
    std::string name;
    uint32_t ttl = 30;
    std::vector<std::string> chunks;

    /// Concatenates all TXT character-strings into one string.
    [[nodiscard]] std::string joined_text() const;

    bool operator==(const DnsTxtRecord& other) const = default;
};

/// Minimal parsed RFC 1035 DNS packet (extracts TXT answers while validating all sections).
struct DnsPacket {
    uint16_t id = 0;
    uint16_t flags = 0x8000;  // QR = 1 (reply)
    std::vector<DnsTxtRecord> txt_answers;
};

/// Encodes a list of TXT answer records into a compressed RFC 1035 DNS reply packet.
/// Uses standard 0xC0 name pointer compression and enforces `<= kMaxDnsPacketSize` (1000 bytes).
[[nodiscard]] Result<std::vector<uint8_t>, DnsWireError> encode_dns_txt_reply(
    std::string_view record_name,
    const std::vector<std::string>& txt_values,
    uint32_t ttl);

/// Parses and validates an RFC 1035 DNS wire packet (with cycle-safe pointer decompression).
[[nodiscard]] Result<DnsPacket, DnsWireError> decode_dns_packet(std::span<const uint8_t> bytes);

/// Strips `zone` suffix from `name` (case-insensitive, ignoring optional trailing dots).
/// Example: `strip_dns_zone("_iroh.abc", "abc")` -> `"_iroh"`; `strip_dns_zone("abc", "abc")` -> `""`.
[[nodiscard]] std::optional<std::string> strip_dns_zone(std::string_view name,
                                                        std::string_view zone);

}  // namespace iroh::dns

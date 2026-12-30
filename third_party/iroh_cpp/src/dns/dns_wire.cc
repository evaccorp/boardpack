#include "iroh/dns/dns_wire.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unordered_map>

#include "iroh/base/postcard.hpp"

namespace iroh::dns {
namespace {

void put_u16_be(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void put_u32_be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

bool read_u16_be(std::span<const uint8_t> buf, size_t& pos, uint16_t& out) {
    if (pos + 2 > buf.size()) return false;
    out = static_cast<uint16_t>((static_cast<uint16_t>(buf[pos]) << 8) | buf[pos + 1]);
    pos += 2;
    return true;
}

bool read_u32_be(std::span<const uint8_t> buf, size_t& pos, uint32_t& out) {
    if (pos + 4 > buf.size()) return false;
    out = (static_cast<uint32_t>(buf[pos]) << 24) |
          (static_cast<uint32_t>(buf[pos + 1]) << 16) |
          (static_cast<uint32_t>(buf[pos + 2]) << 8) |
          static_cast<uint32_t>(buf[pos + 3]);
    pos += 4;
    return true;
}

std::string to_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

Result<std::vector<std::string_view>, DnsWireError> split_dns_labels(std::string_view name) {
    if (name.find('\0') != std::string_view::npos) {
        return Err(DnsWireError{DnsWireErrorKind::InvalidName, "NUL byte in DNS name"});
    }
    if (!base::is_valid_utf8(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(name.data()), name.size()))) {
        return Err(DnsWireError{DnsWireErrorKind::InvalidUtf8, "invalid UTF-8 in DNS name"});
    }
    if (!name.empty() && name.back() == '.') {
        name.remove_suffix(1);
    }
    std::vector<std::string_view> labels;
    if (name.empty()) {
        return labels;  // Root "."
    }
    size_t wire_len = 1;  // Final 0x00 root byte.
    size_t pos = 0;
    while (pos <= name.size()) {
        size_t dot = name.find('.', pos);
        std::string_view label =
            (dot == std::string_view::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
        if (label.empty() || label.size() > 63) {
            return Err(DnsWireError{DnsWireErrorKind::InvalidName, "invalid DNS label length"});
        }
        wire_len += 1 + label.size();
        if (wire_len > 255) {
            return Err(DnsWireError{DnsWireErrorKind::InvalidName, "DNS name exceeds 255 bytes"});
        }
        labels.push_back(label);
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    return labels;
}

Result<void, DnsWireError> write_compressed_name(
    const std::vector<std::string_view>& labels,
    std::vector<uint8_t>& out,
    std::unordered_map<std::string, uint16_t>& compression_table) {
    for (size_t i = 0; i < labels.size(); ++i) {
        // Build suffix key from label i..end.
        std::string suffix;
        for (size_t j = i; j < labels.size(); ++j) {
            if (j > i) suffix.push_back('.');
            suffix += to_ascii_lower(labels[j]);
        }
        auto it = compression_table.find(suffix);
        if (it != compression_table.end()) {
            put_u16_be(out, static_cast<uint16_t>(0xC000U | it->second));
            return Result<void, DnsWireError>::ok();
        }
        if (out.size() < 0x3FFFU) {
            compression_table.emplace(std::move(suffix), static_cast<uint16_t>(out.size()));
        }
        out.push_back(static_cast<uint8_t>(labels[i].size()));
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(labels[i].data()),
                   reinterpret_cast<const uint8_t*>(labels[i].data()) + labels[i].size());
    }
    out.push_back(0x00);
    return Result<void, DnsWireError>::ok();
}

Result<std::string, DnsWireError> decode_dns_name(std::span<const uint8_t> packet, size_t& pos) {
    constexpr size_t kMaxCompressionJumps = 128;

    std::string out;
    size_t cur = pos;
    bool jumped = false;
    size_t end_pos = pos;
    size_t wire_len = 0;
    size_t min_jump_target = packet.size();
    size_t jumps = 0;

    while (true) {
        if (cur >= packet.size()) {
            return Err(DnsWireError{DnsWireErrorKind::InvalidName, "truncated DNS name"});
        }

        uint8_t len = packet[cur];
        uint8_t tag = len & 0xC0U;
        if (tag == 0xC0U) {
            if (cur + 1 >= packet.size()) {
                return Err(DnsWireError{DnsWireErrorKind::InvalidPointer,
                                        "truncated DNS compression pointer"});
            }
            uint16_t ptr =
                static_cast<uint16_t>((static_cast<uint16_t>(len & 0x3FU) << 8) | packet[cur + 1]);
            if (ptr < kDnsHeaderSize || ptr >= packet.size()) {
                return Err(DnsWireError{DnsWireErrorKind::InvalidPointer,
                                        "DNS compression pointer out of bounds"});
            }
            // RFC 1035 §4.1.4: pointers must reference strictly earlier offsets; monotonic
            // `min_jump_target` also guarantees acyclicity in O(1) space.
            if (ptr >= cur || ptr >= min_jump_target || ++jumps > kMaxCompressionJumps) {
                return Err(DnsWireError{DnsWireErrorKind::CompressionLoop,
                                        "DNS name compression loop or forward pointer"});
            }
            if (!jumped) {
                end_pos = cur + 2;
                jumped = true;
            }
            min_jump_target = ptr;
            cur = ptr;
            continue;
        }
        if (tag != 0) {
            return Err(
                DnsWireError{DnsWireErrorKind::InvalidName, "unsupported DNS label type bits"});
        }
        if (len == 0) {
            wire_len += 1;
            if (wire_len > 255) {
                return Err(
                    DnsWireError{DnsWireErrorKind::InvalidName, "expanded DNS name > 255 bytes"});
            }
            if (!jumped) {
                end_pos = cur + 1;
            }
            break;
        }
        if (len > packet.size() - cur - 1) {
            return Err(DnsWireError{DnsWireErrorKind::InvalidName, "truncated DNS label"});
        }
        wire_len += 1 + len;
        if (wire_len > 255) {
            return Err(
                DnsWireError{DnsWireErrorKind::InvalidName, "expanded DNS name > 255 bytes"});
        }
        auto label_span = packet.subspan(cur + 1, len);
        if (!base::is_valid_utf8(label_span)) {
            return Err(DnsWireError{DnsWireErrorKind::InvalidUtf8, "non-UTF8 DNS label"});
        }
        for (uint8_t b : label_span) {
            if (b == '.' || b == '\0') {
                return Err(DnsWireError{DnsWireErrorKind::InvalidName,
                                        "DNS label contains forbidden '.' or NUL byte"});
            }
        }
        if (!out.empty()) out.push_back('.');
        out.append(reinterpret_cast<const char*>(label_span.data()), label_span.size());
        cur += 1 + len;
    }

    pos = end_pos;
    return out;
}

}  // namespace

std::string DnsTxtRecord::joined_text() const {
    std::string out;
    size_t total = 0;
    for (const auto& c : chunks) total += c.size();
    out.reserve(total);
    for (const auto& c : chunks) out += c;
    return out;
}

Result<std::vector<uint8_t>, DnsWireError> encode_dns_txt_reply(
    std::string_view record_name,
    const std::vector<std::string>& txt_values,
    uint32_t ttl) {
    auto labels_res = split_dns_labels(record_name);
    if (labels_res.is_err()) return Err(std::move(labels_res).error());
    const auto& labels = labels_res.value();

    if (txt_values.size() > 65535u) {
        return Err(DnsWireError{DnsWireErrorKind::PacketTooLarge, "too many TXT records"});
    }

    std::vector<uint8_t> out;
    out.reserve(256);

    // 12-byte DNS reply header: ID=0, Flags=0x8000 (QR=1), QD=0, AN=N, NS=0, AR=0.
    put_u16_be(out, 0x0000);
    put_u16_be(out, 0x8000);
    put_u16_be(out, 0);
    put_u16_be(out, static_cast<uint16_t>(txt_values.size()));
    put_u16_be(out, 0);
    put_u16_be(out, 0);

    std::unordered_map<std::string, uint16_t> compression_table;

    for (const auto& val : txt_values) {
        auto w = write_compressed_name(labels, out, compression_table);
        if (w.is_err()) return Err(std::move(w).error());

        // Pre-check TXT RDATA size and 1000-byte packet budget before allocating/copying.
        if (val.size() > 65535u) {
            return Err(DnsWireError{DnsWireErrorKind::PacketTooLarge, "TXT RDATA too large"});
        }
        size_t rdata_len = 1;
        if (!val.empty()) {
            const size_t num_chunks = (val.size() + 254u) / 255u;
            if (val.size() > 65535u - num_chunks) {
                return Err(DnsWireError{DnsWireErrorKind::PacketTooLarge, "TXT RDATA too large"});
            }
            rdata_len = val.size() + num_chunks;
        }
        // Account for 10B RR header + rdata_len bytes.
        if (out.size() > kMaxDnsPacketSize || 10u > kMaxDnsPacketSize - out.size() ||
            rdata_len > kMaxDnsPacketSize - out.size() - 10u) {
            return Err(DnsWireError{DnsWireErrorKind::PacketTooLarge,
                                    "DNS packet exceeds 1000-byte Pkarr limit"});
        }

        put_u16_be(out, kDnsTypeTxt);
        put_u16_be(out, kDnsClassIn);
        put_u32_be(out, ttl);
        put_u16_be(out, static_cast<uint16_t>(rdata_len));

        // Encode TXT RDATA directly as 1 or more <=255-byte character-strings.
        if (val.empty()) {
            out.push_back(0);
        } else {
            size_t off = 0;
            while (off < val.size()) {
                size_t chunk_len = std::min<size_t>(255, val.size() - off);
                out.push_back(static_cast<uint8_t>(chunk_len));
                out.insert(out.end(), reinterpret_cast<const uint8_t*>(val.data() + off),
                           reinterpret_cast<const uint8_t*>(val.data() + off + chunk_len));
                off += chunk_len;
            }
        }
    }

    return out;
}

Result<DnsPacket, DnsWireError> decode_dns_packet(std::span<const uint8_t> bytes) {
    if (bytes.size() < kDnsHeaderSize) {
        return Err(DnsWireError{DnsWireErrorKind::PacketTooShort, "DNS packet < 12 bytes"});
    }
    if (bytes.size() > kMaxWireDnsPacketSize) {
        return Err(DnsWireError{DnsWireErrorKind::PacketTooLarge, "DNS packet > 65535 bytes"});
    }

    DnsPacket pkt;
    size_t pos = 0;
    uint16_t qdcount = 0, ancount = 0, nscount = 0, arcount = 0;
    read_u16_be(bytes, pos, pkt.id);
    read_u16_be(bytes, pos, pkt.flags);
    read_u16_be(bytes, pos, qdcount);
    read_u16_be(bytes, pos, ancount);
    read_u16_be(bytes, pos, nscount);
    read_u16_be(bytes, pos, arcount);

    // Require QR=1 (response), OPCODE=0 (standard query), TC=0 (not truncated), RCODE=0 (NOERROR).
    // AA, RD, RA, AD, CD remain permitted.
    if ((pkt.flags & 0x8000u) == 0 || (pkt.flags & 0x7800u) != 0 ||
        (pkt.flags & 0x0200u) != 0 || (pkt.flags & 0x000Fu) != 0) {
        return Err(DnsWireError{DnsWireErrorKind::InvalidHeader,
                                "DNS packet header must have QR=1, OPCODE=0, TC=0, RCODE=0"});
    }

    // Parse Question section
    for (uint16_t i = 0; i < qdcount; ++i) {
        auto qname = decode_dns_name(bytes, pos);
        if (qname.is_err()) return Err(std::move(qname).error());
        uint16_t qtype = 0, qclass = 0;
        if (!read_u16_be(bytes, pos, qtype) || !read_u16_be(bytes, pos, qclass)) {
            return Err(DnsWireError{DnsWireErrorKind::TruncatedRecord, "truncated DNS question"});
        }
    }

    // Parse Answer, Authority, and Additional sections
    auto parse_rr = [&](bool collect_txt) -> Result<void, DnsWireError> {
        auto name = decode_dns_name(bytes, pos);
        if (name.is_err()) return Err(std::move(name).error());
        uint16_t rr_type = 0, rr_class = 0, rdlen = 0;
        uint32_t ttl = 0;
        if (!read_u16_be(bytes, pos, rr_type) || !read_u16_be(bytes, pos, rr_class) ||
            !read_u32_be(bytes, pos, ttl) || !read_u16_be(bytes, pos, rdlen)) {
            return Err(DnsWireError{DnsWireErrorKind::TruncatedRecord, "truncated DNS RR header"});
        }
        if (rdlen > bytes.size() - pos) {
            return Err(DnsWireError{DnsWireErrorKind::TruncatedRecord, "truncated DNS RDATA"});
        }
        auto rdata = bytes.subspan(pos, rdlen);
        pos += rdlen;

        if (rr_type == kDnsTypeTxt) {
            // RFC 1035 §3.3.14: TXT RDATA must contain at least one character-string (>= 1 byte).
            // Validating framing across all sections and classes prevents smuggling or dual
            // empty-TXT wire representations.
            if (rdlen == 0) {
                return Err(DnsWireError{DnsWireErrorKind::InvalidTxtRdata,
                                        "TXT RDATA must be at least 1 byte"});
            }
            const bool keep_record = collect_txt && rr_class == kDnsClassIn;
            DnsTxtRecord rec;
            if (keep_record) {
                rec.name = std::move(name).value();
                rec.ttl = ttl;
            }
            size_t rpos = 0;
            while (rpos < rdata.size()) {
                uint8_t slen = rdata[rpos++];
                if (slen > rdata.size() - rpos) {
                    return Err(DnsWireError{DnsWireErrorKind::InvalidTxtRdata,
                                            "TXT character-string extends past RDLENGTH"});
                }
                if (keep_record) {
                    auto chunk = rdata.subspan(rpos, slen);
                    rec.chunks.emplace_back(reinterpret_cast<const char*>(chunk.data()),
                                            chunk.size());
                }
                rpos += slen;
            }
            if (keep_record) {
                // Validate UTF-8 on concatenated TXT chunks (not per-255B chunk boundary).
                const std::string joined = rec.joined_text();
                if (!base::is_valid_utf8(std::span<const uint8_t>(
                        reinterpret_cast<const uint8_t*>(joined.data()), joined.size()))) {
                    return Err(
                        DnsWireError{DnsWireErrorKind::InvalidUtf8, "invalid UTF-8 in TXT record"});
                }
                pkt.txt_answers.push_back(std::move(rec));
            }
        }
        return Result<void, DnsWireError>::ok();
    };

    for (uint16_t i = 0; i < ancount; ++i) {
        auto r = parse_rr(true);
        if (r.is_err()) return Err(std::move(r).error());
    }
    for (uint16_t i = 0; i < nscount; ++i) {
        auto r = parse_rr(false);
        if (r.is_err()) return Err(std::move(r).error());
    }
    for (uint16_t i = 0; i < arcount; ++i) {
        auto r = parse_rr(false);
        if (r.is_err()) return Err(std::move(r).error());
    }

    if (pos != bytes.size()) {
        return Err(DnsWireError{DnsWireErrorKind::TrailingBytes,
                                "trailing bytes after DNS packet sections"});
    }

    return pkt;
}

std::optional<std::string> strip_dns_zone(std::string_view name, std::string_view zone) {
    if (!name.empty() && name.back() == '.') name.remove_suffix(1);
    if (!zone.empty() && zone.back() == '.') zone.remove_suffix(1);

    std::string lname = to_ascii_lower(name);
    std::string lzone = to_ascii_lower(zone);
    if (lzone.empty()) {
        return std::string(name);
    }
    if (lname == lzone) {
        return std::string{};
    }
    if (lname.size() > lzone.size() + 1 &&
        lname.compare(lname.size() - lzone.size(), lzone.size(), lzone) == 0 &&
        lname[lname.size() - lzone.size() - 1] == '.') {
        return std::string(name.substr(0, name.size() - zone.size() - 1));
    }
    return std::nullopt;
}

}  // namespace iroh::dns

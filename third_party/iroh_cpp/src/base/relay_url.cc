#include "iroh/base/relay_url.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"

namespace iroh::base {
namespace {

bool is_ascii_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_scheme_char(char c) {
    return is_ascii_alpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

char to_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::optional<uint16_t> default_port_for_scheme(std::string_view scheme) {
    if (scheme == "http" || scheme == "ws") return 80;
    if (scheme == "https" || scheme == "wss") return 443;
    return std::nullopt;
}

// Decode UTF-8 string into Unicode code points, rejecting invalid UTF-8.
bool utf8_to_codepoints(std::string_view s, std::vector<uint32_t>& out) {
    out.clear();
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 <= 0x7F) {
            out.push_back(b0);
            i += 1;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n) return false;
            uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            out.push_back(((uint32_t(b0 & 0x1F)) << 6) | uint32_t(b1 & 0x3F));
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= n) return false;
            uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            uint32_t cp = ((uint32_t(b0 & 0x0F)) << 12) | ((uint32_t(b1 & 0x3F)) << 6) |
                          uint32_t(b2 & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            out.push_back(cp);
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= n) return false;
            uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            uint32_t cp = ((uint32_t(b0 & 0x07)) << 18) | ((uint32_t(b1 & 0x3F)) << 12) |
                          ((uint32_t(b2 & 0x3F)) << 6) | uint32_t(b3 & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            out.push_back(cp);
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

// Simple Unicode case folding for ASCII + Latin-1 Supplement + Latin Extended-A / Greek / Cyrillic
// common domain characters (sufficient for UTS #46 case mapping in IDNA labels).
uint32_t fold_domain_codepoint(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    // Latin-1 Supplement uppercase: U+00C0..U+00D6, U+00D8..U+00DE -> +32
    if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE)) {
        return cp + 32;
    }
    // Greek uppercase U+0391..U+03AB -> +32
    if (cp >= 0x0391 && cp <= 0x03AB && cp != 0x03A2) return cp + 32;
    // Cyrillic uppercase U+0410..U+042F -> +32
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32;
    return cp;
}

bool is_forbidden_domain_codepoint(uint32_t cp) noexcept {
    // IDNA dot separators
    if (cp == 0x3002u || cp == 0xFF0Eu || cp == 0xFF61u) return true;
    // C1 controls
    if (cp >= 0x0080u && cp <= 0x009Fu) return true;
    // Bidi / invisible / ZWSP / variation selectors / BOM
    if (cp == 0x00ADu || cp == 0x034Fu || cp == 0x061Cu || cp == 0xFEFFu) return true;
    if (cp >= 0x200Bu && cp <= 0x200Fu) return true;
    if (cp >= 0x202Au && cp <= 0x202Eu) return true;
    if (cp >= 0x2060u && cp <= 0x206Fu) return true;
    if (cp >= 0xFE00u && cp <= 0xFE0Fu) return true;
    // Fullwidth/halfwidth compatibility chars
    if (cp >= 0xFF00u && cp <= 0xFFEFu) return true;
    // Combining marks
    if (cp >= 0x0300u && cp <= 0x036Fu) return true;
    if (cp >= 0x1AB0u && cp <= 0x1AFFu) return true;
    if (cp >= 0x1DC0u && cp <= 0x1DFFu) return true;
    if (cp >= 0x20D0u && cp <= 0x20FFu) return true;
    if (cp >= 0xFE20u && cp <= 0xFE2Fu) return true;
    return false;
}

uint32_t punycode_adapt(uint32_t delta, uint32_t numpoints, bool firsttime) noexcept {
    constexpr uint32_t kBase = 36;
    constexpr uint32_t kTmin = 1;
    constexpr uint32_t kTmax = 26;
    constexpr uint32_t kSkew = 38;
    constexpr uint32_t kDamp = 700;

    delta = firsttime ? (delta / kDamp) : (delta / 2);
    delta += delta / numpoints;
    uint32_t k = 0;
    while (delta > ((kBase - kTmin) * kTmax) / 2) {
        delta /= (kBase - kTmin);
        k += kBase;
    }
    return k + (((kBase - kTmin + 1) * delta) / (delta + kSkew));
}

// RFC 3492 Punycode encode a single Unicode label into "xn--<encoded>".
bool punycode_encode_label(const std::vector<uint32_t>& input, std::string& out) {
    constexpr uint32_t kBase = 36;
    constexpr uint32_t kTmin = 1;
    constexpr uint32_t kTmax = 26;
    constexpr uint32_t kInitialBias = 72;
    constexpr uint32_t kInitialN = 128;

    auto encode_digit = [](uint32_t d) -> char {
        return (d < 26) ? static_cast<char>('a' + d) : static_cast<char>('0' + (d - 26));
    };

    out = "xn--";
    uint32_t basic_count = 0;
    for (uint32_t cp : input) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
            ++basic_count;
        }
    }
    uint32_t h = basic_count;
    if (basic_count > 0) {
        out.push_back('-');
    }

    uint32_t n = kInitialN;
    uint32_t delta = 0;
    uint32_t bias = kInitialBias;
    const uint32_t total = static_cast<uint32_t>(input.size());

    while (h < total) {
        uint32_t m = std::numeric_limits<uint32_t>::max();
        for (uint32_t cp : input) {
            if (cp >= n && cp < m) {
                m = cp;
            }
        }
        if (m - n > (std::numeric_limits<uint32_t>::max() - delta) / (h + 1)) {
            return false;
        }
        delta += (m - n) * (h + 1);
        n = m;

        for (uint32_t cp : input) {
            if (cp < n) {
                if (delta == std::numeric_limits<uint32_t>::max()) return false;
                ++delta;
            } else if (cp == n) {
                uint32_t q = delta;
                for (uint32_t k = kBase;; k += kBase) {
                    uint32_t t = (k <= bias) ? kTmin : ((k >= bias + kTmax) ? kTmax : (k - bias));
                    if (q < t) {
                        out.push_back(encode_digit(q));
                        break;
                    }
                    out.push_back(encode_digit(t + ((q - t) % (kBase - t))));
                    q = (q - t) / (kBase - t);
                }
                bias = punycode_adapt(delta, h + 1, h == basic_count);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    return true;
}

// RFC 3492 Punycode decode the suffix after "xn--" with strict overflow & bounds checks.
bool punycode_decode_label(std::string_view encoded, std::vector<uint32_t>& out) {
    constexpr uint32_t kBase = 36;
    constexpr uint32_t kTmin = 1;
    constexpr uint32_t kTmax = 26;
    constexpr uint32_t kInitialBias = 72;
    constexpr uint32_t kInitialN = 128;
    constexpr size_t kMaxLabelCodepoints = 63;

    if (encoded.empty()) return false;

    auto decode_digit = [](char c) -> int {
        if (c >= 'a' && c <= 'z') return c - 'a';
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= '0' && c <= '9') return (c - '0') + 26;
        return -1;
    };

    out.clear();
    size_t pos = 0;
    size_t delim = encoded.rfind('-');
    if (delim != std::string_view::npos) {
        if (delim == 0 || delim > kMaxLabelCodepoints) return false;
        for (size_t idx = 0; idx < delim; ++idx) {
            unsigned char uc = static_cast<unsigned char>(encoded[idx]);
            if (uc >= 0x80) return false;
            out.push_back(uc);
        }
        pos = delim + 1;
        // Must have at least one encoded non-basic digit after delimiter.
        if (pos >= encoded.size()) return false;
    }

    uint32_t n = kInitialN;
    uint32_t i = 0;
    uint32_t bias = kInitialBias;
    while (pos < encoded.size()) {
        uint32_t oldi = i;
        uint32_t w = 1;
        for (uint32_t k = kBase;; k += kBase) {
            if (pos >= encoded.size()) return false;
            int digit = decode_digit(encoded[pos++]);
            if (digit < 0) return false;
            uint32_t d = static_cast<uint32_t>(digit);
            if (d > (std::numeric_limits<uint32_t>::max() - i) / w) return false;
            i += d * w;
            uint32_t t = (k <= bias) ? kTmin : ((k >= bias + kTmax) ? kTmax : (k - bias));
            if (d < t) break;
            if (w > std::numeric_limits<uint32_t>::max() / (kBase - t)) return false;
            w *= (kBase - t);
        }
        uint32_t out_len_plus_1 = static_cast<uint32_t>(out.size() + 1);
        bias = punycode_adapt(i - oldi, out_len_plus_1, oldi == 0);
        if (i / out_len_plus_1 > std::numeric_limits<uint32_t>::max() - n) return false;
        n += i / out_len_plus_1;
        i %= out_len_plus_1;
        if (n > 0x10FFFFu || (n >= 0xD800u && n <= 0xDFFFu)) return false;
        if (out.size() >= kMaxLabelCodepoints) return false;
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(i), n);
        ++i;
    }
    return true;
}

bool is_ascii_domain_label_char(char c) {
    return is_ascii_alpha(c) || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool has_ctl_or_non_ascii(std::string_view s) {
    for (char c : s) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20 || uc >= 0x7F) {
            return true;
        }
    }
    return false;
}

bool has_unsafe_path_char(std::string_view s) {
    for (char c : s) {
        if (c == '"' || c == '<' || c == '>' || c == '`' || c == '{' || c == '}') {
            return true;
        }
    }
    return false;
}

bool is_hex_digit_ci(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_pct_encoded_dot(std::string_view s) noexcept {
    return s.size() == 3 && s[0] == '%' && s[1] == '2' && (s[2] == 'e' || s[2] == 'E');
}

bool is_single_dot_segment(std::string_view seg) noexcept {
    return seg == "." || is_pct_encoded_dot(seg);
}

bool is_double_dot_segment(std::string_view seg) noexcept {
    if (seg == "..") return true;
    if (seg.size() == 4) {
        return (seg[0] == '.' && is_pct_encoded_dot(seg.substr(1, 3))) ||
               (is_pct_encoded_dot(seg.substr(0, 3)) && seg[3] == '.');
    }
    if (seg.size() == 6) {
        return is_pct_encoded_dot(seg.substr(0, 3)) && is_pct_encoded_dot(seg.substr(3, 3));
    }
    return false;
}

bool is_dot_segment(std::string_view seg) noexcept {
    return is_single_dot_segment(seg) || is_double_dot_segment(seg);
}

bool has_dot_segment(std::string_view rel_path) noexcept {
    size_t cut = rel_path.find_first_of("?#");
    if (cut != std::string_view::npos) {
        rel_path = rel_path.substr(0, cut);
    }
    size_t pos = 0;
    while (pos <= rel_path.size()) {
        size_t slash = rel_path.find('/', pos);
        std::string_view seg = (slash == std::string_view::npos)
                                   ? rel_path.substr(pos)
                                   : rel_path.substr(pos, slash - pos);
        if (is_dot_segment(seg)) return true;
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return false;
}

std::string normalize_url_path(std::string_view raw_path) {
    std::vector<std::string_view> segs;
    size_t pos = (!raw_path.empty() && raw_path.front() == '/') ? 1 : 0;
    while (pos <= raw_path.size()) {
        size_t slash = raw_path.find('/', pos);
        bool is_last = (slash == std::string_view::npos);
        std::string_view seg = is_last ? raw_path.substr(pos) : raw_path.substr(pos, slash - pos);
        if (is_double_dot_segment(seg)) {
            if (!segs.empty()) segs.pop_back();
        } else if (is_single_dot_segment(seg)) {
            // Drop single-dot segment.
        } else if (!(is_last && seg.empty())) {
            segs.push_back(seg);
        }
        if (is_last) break;
        pos = slash + 1;
    }
    std::string out = "/";
    for (std::string_view seg : segs) {
        out.append(seg.data(), seg.size());
        out.push_back('/');
    }
    return out;
}

// WHATWG §3.5.3 pure-hex IPv6 serializer (never uses dotted-quad IPv4-mapped suffix).
std::string format_ipv6_whatwg(const Ipv6Addr& ip) {
    std::array<uint16_t, 8> words{};
    for (size_t i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>((uint16_t(ip.octets[i * 2]) << 8) | ip.octets[i * 2 + 1]);
    }
    size_t best_start = 8;
    size_t best_len = 0;
    size_t cur_start = 0;
    size_t cur_len = 0;
    for (size_t i = 0; i < 8; ++i) {
        if (words[i] == 0) {
            if (cur_len == 0) cur_start = i;
            ++cur_len;
            if (cur_len > best_len) {
                best_len = cur_len;
                best_start = cur_start;
            }
        } else {
            cur_len = 0;
        }
    }
    if (best_len < 2) {
        best_start = 8;
        best_len = 0;
    }
    std::string out;
    for (size_t i = 0; i < 8;) {
        if (i == best_start) {
            out += "::";
            i += best_len;
            continue;
        }
        if (i > 0 && i != best_start + best_len) {
            out.push_back(':');
        }
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%x", static_cast<unsigned>(words[i]));
        out += buf;
        ++i;
    }
    return out;
}

bool has_valid_domain_host(std::string_view host) {
    if (!host.empty() && host.back() == '.') {
        host.remove_suffix(1);
    }
    if (host.empty() || host.front() == '.' || host.back() == '.') {
        return false;
    }
    return host.find("..") == std::string_view::npos;
}

Result<std::string, RelayUrlParseError> normalize_domain_idna(std::string_view raw_domain) {
    constexpr size_t kMaxRawHostBytes = 512;
    constexpr size_t kMaxDnsLabelBytes = 63;
    constexpr size_t kMaxDnsHostBytes = 253;

    if (raw_domain.empty()) {
        return Err(RelayUrlParseError{"empty host"});
    }
    if (raw_domain.size() > kMaxRawHostBytes) {
        return Err(RelayUrlParseError{"domain host exceeds maximum raw length"});
    }
    // Reject empty leading or interior labels (e.g. ".example.com", "a..b"), while permitting
    // bare "." and trailing ".." in parse() so signature_canonical()/transport builders reject them
    // cleanly (preserving RelayUrlTest::SignatureCanonical parity).
    if (raw_domain != ".") {
        if (raw_domain.front() == '.') {
            return Err(RelayUrlParseError{"empty leading label in domain host"});
        }
        std::string_view trimmed = raw_domain;
        while (!trimmed.empty() && trimmed.back() == '.') {
            trimmed.remove_suffix(1);
        }
        if (trimmed.find("..") != std::string_view::npos) {
            return Err(RelayUrlParseError{"empty interior label in domain host"});
        }
    }

    std::string out;
    size_t pos = 0;
    while (pos <= raw_domain.size()) {
        size_t dot = raw_domain.find('.', pos);
        std::string_view label =
            (dot == std::string_view::npos) ? raw_domain.substr(pos) : raw_domain.substr(pos, dot - pos);

        bool has_non_ascii = false;
        for (char c : label) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc >= 0x80) {
                has_non_ascii = true;
            } else if (!is_ascii_domain_label_char(c)) {
                return Err(RelayUrlParseError{"invalid character in domain host"});
            }
        }

        if (!has_non_ascii) {
            if (label.size() > kMaxDnsLabelBytes) {
                return Err(RelayUrlParseError{"domain label exceeds 63 bytes"});
            }
            std::string lower_label;
            lower_label.reserve(label.size());
            for (char c : label) {
                lower_label.push_back(to_ascii_lower(c));
            }
            if (lower_label.size() >= 4 && lower_label.compare(0, 4, "xn--") == 0) {
                std::vector<uint32_t> decoded_cps;
                if (!punycode_decode_label(std::string_view(lower_label).substr(4), decoded_cps)) {
                    return Err(RelayUrlParseError{"invalid punycode ACE label in domain host"});
                }
                bool decoded_has_non_ascii = false;
                for (uint32_t cp : decoded_cps) {
                    if (is_forbidden_domain_codepoint(cp) || fold_domain_codepoint(cp) != cp) {
                        return Err(RelayUrlParseError{"forbidden Unicode character in ACE label"});
                    }
                    if (cp < 0x80) {
                        if (!is_ascii_domain_label_char(static_cast<char>(cp))) {
                            return Err(RelayUrlParseError{"invalid ASCII character in ACE label"});
                        }
                    } else {
                        decoded_has_non_ascii = true;
                    }
                }
                if (!decoded_has_non_ascii) {
                    return Err(RelayUrlParseError{"ACE label must contain non-ASCII code points"});
                }
                std::string reencoded;
                if (!punycode_encode_label(decoded_cps, reencoded) || reencoded != lower_label) {
                    return Err(RelayUrlParseError{"non-canonical punycode ACE label in domain host"});
                }
            }
            out += lower_label;
        } else {
            std::vector<uint32_t> cps;
            if (!utf8_to_codepoints(label, cps)) {
                return Err(RelayUrlParseError{"invalid UTF-8 in domain host"});
            }
            if (cps.size() > kMaxDnsLabelBytes) {
                return Err(RelayUrlParseError{"domain label exceeds 63 characters"});
            }
            for (uint32_t& cp : cps) {
                if (is_forbidden_domain_codepoint(cp)) {
                    return Err(RelayUrlParseError{"forbidden Unicode character in domain host"});
                }
                if (cp < 0x80 && !is_ascii_domain_label_char(static_cast<char>(cp))) {
                    return Err(RelayUrlParseError{"invalid character in domain host"});
                }
                cp = fold_domain_codepoint(cp);
                if (is_forbidden_domain_codepoint(cp)) {
                    return Err(RelayUrlParseError{"forbidden Unicode character in domain host"});
                }
            }
            std::string puny;
            if (!punycode_encode_label(cps, puny)) {
                return Err(RelayUrlParseError{"punycode encoding failed"});
            }
            if (puny.size() > kMaxDnsLabelBytes) {
                return Err(RelayUrlParseError{"encoded domain label exceeds 63 bytes"});
            }
            out += puny;
        }

        if (dot == std::string_view::npos) {
            break;
        }
        out.push_back('.');
        pos = dot + 1;
    }

    std::string_view total_check = out;
    if (!total_check.empty() && total_check.back() == '.') {
        total_check.remove_suffix(1);
    }
    if (total_check.size() > kMaxDnsHostBytes) {
        return Err(RelayUrlParseError{"domain host exceeds 253 bytes"});
    }
    return out;
}

bool is_unreserved_query_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~';
}

}  // namespace

bool host_ends_in_number(std::string_view host) noexcept {
    if (!host.empty() && host.back() == '.') {
        host.remove_suffix(1);
    }
    if (host.empty()) {
        return false;
    }
    size_t dot = host.rfind('.');
    std::string_view last = (dot == std::string_view::npos) ? host : host.substr(dot + 1);
    if (last.empty()) {
        return false;
    }
    bool all_digits = true;
    for (char c : last) {
        if (c < '0' || c > '9') {
            all_digits = false;
            break;
        }
    }
    if (all_digits) {
        return true;
    }
    if (last.size() >= 2 && last[0] == '0' && (last[1] == 'x' || last[1] == 'X')) {
        for (size_t i = 2; i < last.size(); ++i) {
            if (!is_hex_digit_ci(last[i])) {
                return false;
            }
        }
        return true;
    }
    return false;
}

std::string percent_encode_query_component(std::string_view value) {
    static constexpr char kHexUpper[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (is_unreserved_query_char(uc)) {
            out.push_back(c);
        } else {
            out.push_back('%');
            out.push_back(kHexUpper[uc >> 4]);
            out.push_back(kHexUpper[uc & 0x0FU]);
        }
    }
    return out;
}

Result<RelayUrl, RelayUrlParseError> RelayUrl::parse(std::string_view input) {
    // Reject embedded NUL anywhere before trimming so C-string truncation cannot occur.
    if (input.find('\0') != std::string_view::npos) {
        return Err(RelayUrlParseError{"NUL byte not permitted in relay URL"});
    }

    // Trim leading/trailing ASCII whitespace (SP, HTAB, LF, CR).
    while (!input.empty() && (input.front() == ' ' || input.front() == '\t' ||
                              input.front() == '\r' || input.front() == '\n')) {
        input.remove_prefix(1);
    }
    while (!input.empty() && (input.back() == ' ' || input.back() == '\t' ||
                              input.back() == '\r' || input.back() == '\n')) {
        input.remove_suffix(1);
    }

    // Reject C0 controls, spaces, and DEL anywhere inside the URL.
    for (char c : input) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20 || uc == 0x7F) {
            return Err(RelayUrlParseError{"control or whitespace character in relay URL"});
        }
    }

    size_t scheme_end = input.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return Err(RelayUrlParseError{"missing scheme or '://' in relay URL"});
    }
    std::string_view raw_scheme = input.substr(0, scheme_end);
    if (!is_ascii_alpha(raw_scheme[0])) {
        return Err(RelayUrlParseError{"invalid scheme start in relay URL"});
    }
    std::string scheme;
    scheme.reserve(raw_scheme.size());
    for (char c : raw_scheme) {
        if (!is_scheme_char(c)) {
            return Err(RelayUrlParseError{"invalid character in scheme"});
        }
        scheme.push_back(to_ascii_lower(c));
    }

    std::string_view rest = input.substr(scheme_end + 3);

    // Split off fragment (#...)
    std::optional<std::string> fragment;
    if (size_t hash = rest.find('#'); hash != std::string_view::npos) {
        std::string_view frag_sv = rest.substr(hash + 1);
        if (has_ctl_or_non_ascii(frag_sv)) {
            return Err(RelayUrlParseError{"invalid character in fragment"});
        }
        fragment = std::string(frag_sv);
        rest = rest.substr(0, hash);
    }

    // Split off query (?...)
    std::optional<std::string> query;
    if (size_t qmark = rest.find('?'); qmark != std::string_view::npos) {
        std::string_view query_sv = rest.substr(qmark + 1);
        if (has_ctl_or_non_ascii(query_sv)) {
            return Err(RelayUrlParseError{"invalid character in query"});
        }
        query = std::string(query_sv);
        rest = rest.substr(0, qmark);
    }

    // Reject backslash in authority or path (prevents WHATWG special-scheme authority confusion).
    if (rest.find('\\') != std::string_view::npos) {
        return Err(RelayUrlParseError{"backslash not permitted in relay URL authority or path"});
    }

    // Split authority and path
    std::string_view authority = rest;
    std::string_view raw_path = "/";
    if (size_t slash = rest.find('/'); slash != std::string_view::npos) {
        authority = rest.substr(0, slash);
        raw_path = rest.substr(slash);
    }

    if (has_ctl_or_non_ascii(raw_path) || has_unsafe_path_char(raw_path)) {
        return Err(RelayUrlParseError{"invalid character in path"});
    }

    if (authority.empty()) {
        return Err(RelayUrlParseError{"empty host in relay URL"});
    }

    // Split optional userinfo@
    std::optional<std::string> userinfo;
    std::string_view hostport = authority;
    if (size_t at = authority.rfind('@'); at != std::string_view::npos) {
        std::string_view ui_sv = authority.substr(0, at);
        if (has_ctl_or_non_ascii(ui_sv) || ui_sv.find('@') != std::string_view::npos ||
            ui_sv.find('\\') != std::string_view::npos ||
            ui_sv.find('/') != std::string_view::npos) {
            return Err(RelayUrlParseError{"invalid character in userinfo"});
        }
        userinfo = std::string(ui_sv);
        hostport = authority.substr(at + 1);
    }

    if (hostport.empty()) {
        return Err(RelayUrlParseError{"empty host after userinfo"});
    }

    HostKind host_kind = HostKind::Domain;
    std::string host;
    std::optional<uint16_t> port;

    if (hostport.front() == '[') {
        // IPv6 literal
        size_t close_bracket = hostport.find(']');
        if (close_bracket == std::string_view::npos) {
            return Err(RelayUrlParseError{"unclosed '[' in IPv6 host"});
        }
        std::string_view ipv6_str = hostport.substr(1, close_bracket - 1);
        auto v6 = Ipv6Addr::parse(ipv6_str);
        if (v6.is_err()) {
            return Err(RelayUrlParseError{"invalid IPv6 address in relay URL"});
        }
        host_kind = HostKind::Ipv6;
        host = format_ipv6_whatwg(v6.value());

        std::string_view after = hostport.substr(close_bracket + 1);
        if (!after.empty()) {
            if (after.front() != ':') {
                return Err(RelayUrlParseError{"unexpected characters after IPv6 host"});
            }
            std::string_view port_str = after.substr(1);
            if (!port_str.empty()) {
                uint32_t p = 0;
                auto [ptr, ec] =
                    std::from_chars(port_str.data(), port_str.data() + port_str.size(), p);
                if (ec != std::errc{} || ptr != port_str.data() + port_str.size() || p == 0 ||
                    p > 65535) {
                    return Err(RelayUrlParseError{"invalid port number"});
                }
                port = static_cast<uint16_t>(p);
            }
        }
    } else {
        std::string_view raw_host = hostport;
        if (size_t colon = hostport.rfind(':'); colon != std::string_view::npos) {
            raw_host = hostport.substr(0, colon);
            std::string_view port_str = hostport.substr(colon + 1);
            if (!port_str.empty()) {
                uint32_t p = 0;
                auto [ptr, ec] =
                    std::from_chars(port_str.data(), port_str.data() + port_str.size(), p);
                if (ec != std::errc{} || ptr != port_str.data() + port_str.size() || p == 0 ||
                    p > 65535) {
                    return Err(RelayUrlParseError{"invalid port number"});
                }
                port = static_cast<uint16_t>(p);
            }
        }
        if (raw_host.empty()) {
            return Err(RelayUrlParseError{"empty host"});
        }
        // Check if IPv4 literal first
        auto v4 = Ipv4Addr::parse(raw_host);
        if (v4.is_ok()) {
            host_kind = HostKind::Ipv4;
            host = v4.value().to_string();
        } else {
            if (host_ends_in_number(raw_host)) {
                return Err(
                    RelayUrlParseError{"non-canonical or numeric IPv4 host not permitted"});
            }
            auto dom = normalize_domain_idna(raw_host);
            if (dom.is_err()) return Err(std::move(dom).error());
            host_kind = HostKind::Domain;
            host = std::move(dom).value();
        }
    }

    // Drop explicit port if it matches the scheme's known default port (WHATWG URL normalization).
    if (port.has_value()) {
        auto def = default_port_for_scheme(scheme);
        if (def.has_value() && *port == *def) {
            port.reset();
        }
    }

    // Normalize path: collapse dot segments (incl. %2e variants) and ensure leading/trailing '/'.
    std::string path = normalize_url_path(raw_path);

    // Reconstruct canonical serialized URL string.
    std::string serialized;
    serialized += scheme;
    serialized += "://";
    if (userinfo.has_value()) {
        serialized += *userinfo;
        serialized += '@';
    }
    if (host_kind == HostKind::Ipv6) {
        serialized += '[';
        serialized += host;
        serialized += ']';
    } else {
        serialized += host;
    }
    if (port.has_value()) {
        serialized += ':';
        serialized += std::to_string(*port);
    }
    serialized += path;
    if (query.has_value()) {
        serialized += '?';
        serialized += *query;
    }
    if (fragment.has_value()) {
        serialized += '#';
        serialized += *fragment;
    }

    RelayUrl url;
    url.serialized_ = std::move(serialized);
    url.scheme_ = std::move(scheme);
    url.userinfo_ = std::move(userinfo);
    url.host_kind_ = host_kind;
    url.host_ = std::move(host);
    url.port_ = port;
    url.path_ = std::move(path);
    url.query_ = std::move(query);
    url.fragment_ = std::move(fragment);
    return url;
}

std::optional<std::string_view> RelayUrl::domain() const noexcept {
    if (host_kind_ == HostKind::Domain) {
        return host_;
    }
    return std::nullopt;
}

std::optional<uint16_t> RelayUrl::port_or_known_default() const noexcept {
    if (port_.has_value()) return port_;
    return default_port_for_scheme(scheme_);
}

std::optional<std::string> RelayUrl::signature_canonical() const {
    std::string_view canon_scheme;
    uint16_t default_port = 0;
    if (scheme_ == "http" || scheme_ == "ws") {
        canon_scheme = "http";
        default_port = 80;
    } else if (scheme_ == "https" || scheme_ == "wss") {
        canon_scheme = "https";
        default_port = 443;
    } else {
        return std::nullopt;
    }

    std::string canon_host;
    switch (host_kind_) {
        case HostKind::Domain: {
            if (!has_valid_domain_host(host_)) {
                return std::nullopt;
            }
            std::string_view d = host_;
            if (!d.empty() && d.back() == '.') {
                d.remove_suffix(1);
            }
            canon_host = std::string(d);
            break;
        }
        case HostKind::Ipv4:
            canon_host = host_;
            break;
        case HostKind::Ipv6:
            canon_host = "[" + host_ + "]";
            break;
    }

    std::string port_str;
    auto eff_port = port_or_known_default();
    if (eff_port.has_value() && *eff_port != default_port) {
        port_str = ":" + std::to_string(*eff_port);
    }

    std::string out;
    out += canon_scheme;
    out += "://";
    out += canon_host;
    out += port_str;
    out += path_;
    if (out.back() != '/') {
        out.push_back('/');
    }
    return out;
}

Result<std::string, RelayUrlParseError> RelayUrl::join(std::string_view relative_path) const {
    if (scheme_.empty() || host_.empty()) {
        return Err(RelayUrlParseError{"cannot join onto empty RelayUrl"});
    }
    if (scheme_ != "http" && scheme_ != "https") {
        return Err(RelayUrlParseError{"unsupported scheme for HTTP URL join: " + scheme_});
    }
    if (userinfo_.has_value()) {
        return Err(RelayUrlParseError{"userinfo is not permitted in relay transport URL"});
    }
    if (host_kind_ == HostKind::Domain && !has_valid_domain_host(host_)) {
        return Err(RelayUrlParseError{"invalid domain host in RelayUrl"});
    }
    if (has_ctl_or_non_ascii(relative_path) ||
        relative_path.find('\\') != std::string_view::npos ||
        relative_path.find('#') != std::string_view::npos) {
        return Err(RelayUrlParseError{"invalid character in relative path"});
    }
    {
        size_t q = relative_path.find('?');
        std::string_view path_only =
            (q == std::string_view::npos) ? relative_path : relative_path.substr(0, q);
        if (has_unsafe_path_char(path_only)) {
            return Err(RelayUrlParseError{"unsafe character in relative path"});
        }
        if (has_dot_segment(path_only)) {
            return Err(RelayUrlParseError{"dot segment not permitted in relative path"});
        }
    }
    std::string out;
    out += scheme_;
    out += "://";
    if (host_kind_ == HostKind::Ipv6) {
        out += '[';
        out += host_;
        out += ']';
    } else {
        out += host_;
    }
    if (port_.has_value()) {
        out += ':';
        out += std::to_string(*port_);
    }
    if (!relative_path.empty() && relative_path.front() == '/') {
        out += relative_path;
    } else {
        out += path_;  // Guaranteed to end with '/'
        out += relative_path;
    }
    return out;
}

Result<std::string, RelayUrlParseError> RelayUrl::to_websocket_url(
    std::string_view relative_path,
    std::optional<std::string_view> auth_token_query) const {
    if (scheme_.empty() || host_.empty()) {
        return Err(RelayUrlParseError{"cannot build WebSocket URL from empty RelayUrl"});
    }
    if (userinfo_.has_value()) {
        return Err(RelayUrlParseError{"userinfo is not permitted in WebSocket URL"});
    }
    if (host_kind_ == HostKind::Domain && !has_valid_domain_host(host_)) {
        return Err(RelayUrlParseError{"invalid domain host in RelayUrl"});
    }
    if (has_ctl_or_non_ascii(relative_path) ||
        relative_path.find('\\') != std::string_view::npos ||
        relative_path.find('#') != std::string_view::npos) {
        return Err(RelayUrlParseError{"invalid character in relative path"});
    }
    {
        size_t q = relative_path.find('?');
        std::string_view path_only =
            (q == std::string_view::npos) ? relative_path : relative_path.substr(0, q);
        if (has_unsafe_path_char(path_only)) {
            return Err(RelayUrlParseError{"unsafe character in relative path"});
        }
        if (has_dot_segment(path_only)) {
            return Err(RelayUrlParseError{"dot segment not permitted in relative path"});
        }
    }
    std::string_view ws_scheme;
    if (scheme_ == "http" || scheme_ == "ws") {
        ws_scheme = "ws";
    } else if (scheme_ == "https" || scheme_ == "wss") {
        ws_scheme = "wss";
    } else {
        return Err(RelayUrlParseError{"unsupported scheme for WebSocket URL: " + scheme_});
    }
    std::string out;
    out += ws_scheme;
    out += "://";
    if (host_kind_ == HostKind::Ipv6) {
        out += '[';
        out += host_;
        out += ']';
    } else {
        out += host_;
    }
    if (port_.has_value()) {
        out += ':';
        out += std::to_string(*port_);
    }
    if (!relative_path.empty() && relative_path.front() == '/') {
        out += relative_path;
    } else {
        out += path_;
        out += relative_path;
    }
    if (auth_token_query.has_value()) {
        out += (out.find('?') == std::string::npos) ? "?token=" : "&token=";
        out += percent_encode_query_component(*auth_token_query);
    }
    return out;
}

void RelayUrl::encode_postcard(PostcardEncoder& enc) const {
    enc.write_string(serialized_);
}

Result<RelayUrl, PostcardError> RelayUrl::decode_postcard(PostcardDecoder& dec) {
    auto s = dec.read_string();
    if (s.is_err()) return Err(std::move(s).error());
    auto parsed = RelayUrl::parse(s.value());
    if (parsed.is_err()) {
        return Err(PostcardError{PostcardErrorKind::InvalidValue, parsed.error().message});
    }
    return parsed.value();
}

std::ostream& operator<<(std::ostream& os, const RelayUrl& url) {
    return os << url.as_str();
}

void to_json(nlohmann::json& j, const RelayUrl& url) {
    j = url.as_str();
}

Result<RelayUrl, RelayUrlParseError> relay_url_from_json(const nlohmann::json& j) {
    if (!j.is_string()) {
        return Err(RelayUrlParseError{"expected string for RelayUrl"});
    }
    return RelayUrl::parse(j.get<std::string>());
}

}  // namespace iroh::base

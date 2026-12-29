#pragma once

#include <compare>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/dns/attrs.hpp"
#include "iroh/dns/pkarr.hpp"

namespace iroh::dns {

struct MaxLengthExceededError {
    std::string message;

    bool operator==(const MaxLengthExceededError& other) const = default;
};

/// Application-defined UTF-8 metadata published via discovery (max 245 bytes).
class UserData {
public:
    /// 255 max DNS TXT character-string minus 10 bytes for `"user-data="`.
    static constexpr size_t kMaxLength = 245;

    UserData() = default;

    [[nodiscard]] static Result<UserData, MaxLengthExceededError> from_str(std::string_view s);

    [[nodiscard]] std::string_view as_str() const noexcept { return value_; }
    [[nodiscard]] const std::string& to_string() const noexcept { return value_; }

    auto operator<=>(const UserData& other) const = default;

private:
    explicit UserData(std::string value) : value_(std::move(value)) {}
    std::string value_;
};

/// Filter / reorder function applied to transport addresses before publishing.
class AddrFilter {
public:
    using FilterFn =
        std::function<std::vector<base::TransportAddr>(const std::vector<base::TransportAddr>&)>;

    /// Default filter is identity (unfiltered).
    AddrFilter() = default;
    explicit AddrFilter(FilterFn fn) : fn_(std::move(fn)) {}

    [[nodiscard]] static AddrFilter unfiltered();
    [[nodiscard]] static AddrFilter relay_only();
    [[nodiscard]] static AddrFilter ip_only();

    [[nodiscard]] std::vector<base::TransportAddr> apply(
        const std::vector<base::TransportAddr>& addrs) const;

private:
    FilterFn fn_;
};

/// Addressing & user-data metadata for an endpoint (without the EndpointId).
/// Preserves address insertion order while deduplicating entries.
class EndpointData {
public:
    EndpointData() = default;
    explicit EndpointData(std::vector<base::TransportAddr> addrs);

    [[nodiscard]] static EndpointData from_endpoint_addr(const base::EndpointAddr& addr);

    EndpointData& with_user_data(UserData user_data);
    void set_user_data(std::optional<UserData> user_data);

    void add_relay_url(base::RelayUrl url);
    void add_ip_addrs(const std::vector<base::SocketAddr>& addrs);
    void add_addrs(const std::vector<base::TransportAddr>& addrs);

    void clear_ip_addrs();
    void clear_relay_urls();

    [[nodiscard]] const std::vector<base::TransportAddr>& addrs() const noexcept { return addrs_; }
    [[nodiscard]] std::vector<base::RelayUrl> relay_urls() const;
    [[nodiscard]] std::vector<base::SocketAddr> ip_addrs() const;
    [[nodiscard]] std::vector<base::CustomAddr> custom_addrs() const;
    [[nodiscard]] const std::optional<UserData>& user_data() const noexcept { return user_data_; }
    [[nodiscard]] bool has_addrs() const noexcept { return !addrs_.empty(); }

    [[nodiscard]] std::vector<base::TransportAddr> filtered_addrs(const AddrFilter& filter) const;
    [[nodiscard]] EndpointData apply_filter(const AddrFilter& filter) const;

    bool operator==(const EndpointData& other) const = default;

private:
    std::vector<base::TransportAddr> addrs_;
    std::optional<UserData> user_data_;
};

/// Couples an `EndpointId` with its discoverable `EndpointData`.
struct EndpointInfo {
    base::EndpointId endpoint_id;
    EndpointData data;

    EndpointInfo() = default;
    explicit EndpointInfo(base::EndpointId id) : endpoint_id(id) {}
    EndpointInfo(base::EndpointId id, EndpointData d) : endpoint_id(id), data(std::move(d)) {}

    [[nodiscard]] static EndpointInfo from_parts(base::EndpointId id, EndpointData d) {
        return EndpointInfo(id, std::move(d));
    }
    [[nodiscard]] static EndpointInfo from_endpoint_addr(const base::EndpointAddr& addr);

    EndpointInfo& with_relay_url(base::RelayUrl url);
    EndpointInfo& with_ip_addrs(const std::vector<base::SocketAddr>& addrs);
    EndpointInfo& with_custom_addrs(const std::vector<base::CustomAddr>& addrs);
    EndpointInfo& with_user_data(std::optional<UserData> user_data);

    [[nodiscard]] base::EndpointAddr to_endpoint_addr() const;

    [[nodiscard]] const std::vector<base::TransportAddr>& addrs() const noexcept {
        return data.addrs();
    }
    [[nodiscard]] std::vector<base::RelayUrl> relay_urls() const { return data.relay_urls(); }
    [[nodiscard]] std::vector<base::SocketAddr> ip_addrs() const { return data.ip_addrs(); }
    [[nodiscard]] const std::optional<UserData>& user_data() const noexcept {
        return data.user_data();
    }

    [[nodiscard]] TxtAttrs to_txt_attrs() const;
    [[nodiscard]] static EndpointInfo from_txt_attrs(const TxtAttrs& attrs);

    [[nodiscard]] std::vector<std::string> to_txt_strings() const;

    [[nodiscard]] static Result<EndpointInfo, ParseError> from_txt_lookup(
        std::string_view domain_name,
        const std::vector<std::string>& lookup_values);

    [[nodiscard]] static Result<EndpointInfo, ParseError> from_pkarr_signed_packet(
        const SignedPacket& packet);

    [[nodiscard]] Result<SignedPacket, EncodingError> to_pkarr_signed_packet(
        const base::SecretKey& secret_key,
        uint32_t ttl,
        std::optional<Timestamp> timestamp_override = std::nullopt) const;

    bool operator==(const EndpointInfo& other) const = default;
};

}  // namespace iroh::dns

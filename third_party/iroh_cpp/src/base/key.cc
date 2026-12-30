#include "iroh/base/key.hpp"

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "iroh/base/encoding.hpp"

namespace iroh::base {
namespace {

struct BnDeleter {
    void operator()(BIGNUM* bn) const { BN_free(bn); }
};
struct BnCtxDeleter {
    void operator()(BN_CTX* ctx) const { BN_CTX_free(ctx); }
};
struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* pkey) const { EVP_PKEY_free(pkey); }
};
struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const { EVP_MD_CTX_free(ctx); }
};

using UniqueBn = std::unique_ptr<BIGNUM, BnDeleter>;
using UniqueBnCtx = std::unique_ptr<BN_CTX, BnCtxDeleter>;
using UniqueEvpPkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using UniqueEvpMdCtx = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

struct Ed25519Params {
    UniqueBn p;          // 2^255 - 19
    UniqueBn d;          // -121665 / 121666 mod p
    UniqueBn exp_p5_8;   // (p + 3) / 8 = 2^252 - 2
    UniqueBn sqrt_m1;    // 2^((p - 1) / 4) mod p
    UniqueBn l_order;    // 2^252 + 27742317777372353535851937790883648493
    bool valid = false;

    Ed25519Params() {
        UniqueBnCtx ctx(BN_CTX_new());
        if (!ctx) return;

        p.reset(BN_new());
        if (!p || BN_set_bit(p.get(), 255) != 1 || BN_sub_word(p.get(), 19) != 1) return;

        // d = (p - 121665) * 121666^-1 mod p
        UniqueBn num(BN_dup(p.get()));
        if (!num || BN_sub_word(num.get(), 121665) != 1) return;
        UniqueBn den(BN_new());
        if (!den || BN_set_word(den.get(), 121666) != 1) return;
        UniqueBn den_inv(BN_mod_inverse(nullptr, den.get(), p.get(), ctx.get()));
        if (!den_inv) return;
        d.reset(BN_new());
        if (!d || BN_mod_mul(d.get(), num.get(), den_inv.get(), p.get(), ctx.get()) != 1) return;

        // (p + 3) / 8
        exp_p5_8.reset(BN_dup(p.get()));
        if (!exp_p5_8 || BN_add_word(exp_p5_8.get(), 3) != 1 ||
            BN_rshift(exp_p5_8.get(), exp_p5_8.get(), 3) != 1) {
            return;
        }

        // sqrt(-1) = 2^((p - 1) / 4) mod p
        UniqueBn two(BN_new());
        if (!two || BN_set_word(two.get(), 2) != 1) return;
        UniqueBn exp_q(BN_dup(p.get()));
        if (!exp_q || BN_sub_word(exp_q.get(), 1) != 1 ||
            BN_rshift(exp_q.get(), exp_q.get(), 2) != 1) {
            return;
        }
        sqrt_m1.reset(BN_new());
        if (!sqrt_m1 ||
            BN_mod_exp(sqrt_m1.get(), two.get(), exp_q.get(), p.get(), ctx.get()) != 1) {
            return;
        }

        // L = 2^252 + 27742317777372353535851937790883648493
        BIGNUM* l_raw = nullptr;
        int l_rc =
            BN_hex2bn(&l_raw, "1000000000000000000000000000000014DEF9DEA2F79CD65812631A5CF5D3ED");
        l_order.reset(l_raw);
        if (l_rc == 0 || !l_order) return;

        valid = true;
    }
};

const Ed25519Params& ed25519_params() {
    static const Ed25519Params kParams;
    return kParams;
}

// Decompresses a 32-byte little-endian compressed Edwards25519 point into affine (x, y) mod p.
// Enforces RFC 8032 §5.1.3 canonicality: rejects y >= p and negative zero (x == 0 && sign_bit == 1),
// and verifies that x^2 = (y^2 - 1) / (d*y^2 + 1) has a square root mod p.
bool decompress_edwards_point(std::span<const uint8_t, 32> bytes,
                              BIGNUM* out_x,
                              BIGNUM* out_y,
                              BN_CTX* ctx) {
    if (ctx == nullptr) {
        return false;
    }
    const auto& params = ed25519_params();
    if (!params.valid) {
        return false;
    }

    std::array<uint8_t, 32> le{};
    std::memcpy(le.data(), bytes.data(), 32);
    const bool sign_bit = (le[31] & 0x80U) != 0;
    le[31] &= 0x7FU;

    // RFC 8032 §5.1.3: reject non-canonical y >= p.
    UniqueBn y(BN_lebin2bn(le.data(), 32, nullptr));
    if (!y || BN_cmp(y.get(), params.p.get()) >= 0) {
        return false;
    }

    // y2 = y^2 mod p
    UniqueBn y2(BN_new());
    if (!y2 || BN_mod_sqr(y2.get(), y.get(), params.p.get(), ctx) != 1) return false;

    // u = y^2 - 1 mod p
    UniqueBn u(BN_dup(y2.get()));
    if (!u) return false;
    if (BN_is_zero(u.get())) {
        if (!BN_copy(u.get(), params.p.get())) return false;
    }
    if (BN_sub_word(u.get(), 1) != 1) return false;

    // v = d * y^2 + 1 mod p
    UniqueBn v(BN_new());
    if (!v || BN_mod_mul(v.get(), params.d.get(), y2.get(), params.p.get(), ctx) != 1 ||
        BN_add_word(v.get(), 1) != 1 ||
        BN_nnmod(v.get(), v.get(), params.p.get(), ctx) != 1) {
        return false;
    }

    // x2 = u * v^-1 mod p
    UniqueBn v_inv(BN_mod_inverse(nullptr, v.get(), params.p.get(), ctx));
    if (!v_inv) {
        return false;
    }
    UniqueBn x2(BN_new());
    if (!x2 || BN_mod_mul(x2.get(), u.get(), v_inv.get(), params.p.get(), ctx) != 1) return false;

    UniqueBn x(BN_new());
    if (!x) return false;
    if (BN_is_zero(x2.get())) {
        BN_zero(x.get());
    } else {
        // Candidate square root: x = x2^((p + 3) / 8) mod p
        if (BN_mod_exp(x.get(), x2.get(), params.exp_p5_8.get(), params.p.get(), ctx) != 1) {
            return false;
        }

        UniqueBn check(BN_new());
        if (!check || BN_mod_sqr(check.get(), x.get(), params.p.get(), ctx) != 1) return false;
        if (BN_cmp(check.get(), x2.get()) != 0) {
            // Try x = x * sqrt(-1) mod p
            if (BN_mod_mul(x.get(), x.get(), params.sqrt_m1.get(), params.p.get(), ctx) != 1 ||
                BN_mod_sqr(check.get(), x.get(), params.p.get(), ctx) != 1) {
                return false;
            }
            if (BN_cmp(check.get(), x2.get()) != 0) {
                return false;
            }
        }
    }

    // RFC 8032 §5.1.3: if x == 0 and sign_bit == 1, decoding MUST fail.
    if (BN_is_zero(x.get())) {
        if (sign_bit) {
            return false;
        }
    } else {
        const bool x_is_odd = BN_is_odd(x.get()) != 0;
        if (x_is_odd != sign_bit) {
            if (BN_sub(x.get(), params.p.get(), x.get()) != 1) return false;
        }
    }

    if (out_x != nullptr && !BN_copy(out_x, x.get())) return false;
    if (out_y != nullptr && !BN_copy(out_y, y.get())) return false;
    return true;
}

// Doubles a projective Edwards25519 point (X:Y:Z) in-place on -x^2 + y^2 = 1 + d*x^2*y^2.
bool edwards_projective_double(BIGNUM* X, BIGNUM* Y, BIGNUM* Z, BN_CTX* ctx) {
    const auto& params = ed25519_params();
    if (!params.valid || !ctx || !X || !Y || !Z) return false;
    const BIGNUM* p = params.p.get();

    UniqueBn B(BN_new());
    UniqueBn C(BN_new());
    UniqueBn D(BN_new());
    UniqueBn E(BN_new());
    UniqueBn F(BN_new());
    UniqueBn H(BN_new());
    UniqueBn J(BN_new());
    UniqueBn tmp(BN_new());
    if (!B || !C || !D || !E || !F || !H || !J || !tmp) return false;

    // B = (X + Y)^2
    if (BN_mod_add(tmp.get(), X, Y, p, ctx) != 1 ||
        BN_mod_sqr(B.get(), tmp.get(), p, ctx) != 1) {
        return false;
    }

    // C = X^2, D = Y^2
    if (BN_mod_sqr(C.get(), X, p, ctx) != 1 || BN_mod_sqr(D.get(), Y, p, ctx) != 1) {
        return false;
    }

    // E = -C mod p
    if (BN_is_zero(C.get())) {
        BN_zero(E.get());
    } else {
        if (BN_sub(E.get(), p, C.get()) != 1) return false;
    }

    // F = E + D mod p
    if (BN_mod_add(F.get(), E.get(), D.get(), p, ctx) != 1) return false;

    // H = Z^2, J = F - 2*H mod p
    if (BN_mod_sqr(H.get(), Z, p, ctx) != 1 ||
        BN_mod_add(tmp.get(), H.get(), H.get(), p, ctx) != 1 ||
        BN_mod_sub(J.get(), F.get(), tmp.get(), p, ctx) != 1) {
        return false;
    }

    // X2 = (B - C - D) * J mod p
    if (BN_mod_sub(tmp.get(), B.get(), C.get(), p, ctx) != 1 ||
        BN_mod_sub(tmp.get(), tmp.get(), D.get(), p, ctx) != 1 ||
        BN_mod_mul(X, tmp.get(), J.get(), p, ctx) != 1) {
        return false;
    }

    // Y2 = F * (E - D) mod p
    if (BN_mod_sub(tmp.get(), E.get(), D.get(), p, ctx) != 1 ||
        BN_mod_mul(Y, F.get(), tmp.get(), p, ctx) != 1) {
        return false;
    }

    // Z2 = F * J mod p
    if (BN_mod_mul(Z, F.get(), J.get(), p, ctx) != 1) return false;
    return true;
}

// Returns true if compressed Edwards25519 point P is invalid OR has small order ([8]P == identity).
bool is_small_order_or_invalid(std::span<const uint8_t, 32> bytes) noexcept {
    const auto& params = ed25519_params();
    if (!params.valid) {
        return true;
    }
    UniqueBnCtx ctx(BN_CTX_new());
    UniqueBn X(BN_new());
    UniqueBn Y(BN_new());
    UniqueBn Z(BN_new());
    if (!ctx || !X || !Y || !Z) {
        return true;
    }
    if (!decompress_edwards_point(bytes, X.get(), Y.get(), ctx.get())) {
        return true;
    }
    if (BN_one(Z.get()) != 1) {
        return true;
    }
    // Compute [8]P by doubling 3 times.
    for (int i = 0; i < 3; ++i) {
        if (!edwards_projective_double(X.get(), Y.get(), Z.get(), ctx.get())) {
            return true;
        }
    }
    // Identity (0, 1) in projective coords: X == 0 and Y == Z (mod p).
    const BIGNUM* p = params.p.get();
    if (BN_nnmod(X.get(), X.get(), p, ctx.get()) != 1 ||
        BN_nnmod(Y.get(), Y.get(), p, ctx.get()) != 1 ||
        BN_nnmod(Z.get(), Z.get(), p, ctx.get()) != 1) {
        return true;
    }
    return BN_is_zero(X.get()) && (BN_cmp(Y.get(), Z.get()) == 0);
}

bool is_canonical_scalar(std::span<const uint8_t, 32> s_le) {
    const auto& params = ed25519_params();
    if (!params.valid) return false;
    UniqueBn s(BN_lebin2bn(s_le.data(), 32, nullptr));
    if (!s) return false;
    return BN_cmp(s.get(), params.l_order.get()) < 0;
}

struct ScopedCleanseBuf {
    std::span<uint8_t, 32> buf;
    bool active = true;
    ~ScopedCleanseBuf() {
        if (active) {
            OPENSSL_cleanse(buf.data(), buf.size());
        }
    }
};

int base32_std_val_ci(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= '2' && c <= '7') return (c - '2') + 26;
    return -1;
}

int hex_lower_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

Result<void, KeyParsingError> decode_base32_or_hex_into(std::string_view s,
                                                        std::span<uint8_t, 32> out,
                                                        bool cleanse_on_error) {
    ScopedCleanseBuf guard{out, cleanse_on_error};
    if (s.size() == PublicKey::kLength * 2) {
        for (size_t i = 0; i < 32; ++i) {
            int hi = hex_lower_nibble(s[i * 2]);
            int lo = hex_lower_nibble(s[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                return Err(KeyParsingError{KeyParsingErrorKind::FailedToDecodeHex,
                                           "failed to decode hex string"});
            }
            out[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        guard.active = false;
        return Result<void, KeyParsingError>::ok();
    }
    // Base32 unpadded (52 characters for 32 bytes: 52*5 = 260 bits = 256 data + 4 zero pad bits).
    if (s.size() != 52) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidLength, "invalid length"});
    }
    uint32_t buffer = 0;
    int bits = 0;
    size_t idx = 0;
    for (char c : s) {
        int val = base32_std_val_ci(c);
        if (val < 0) {
            return Err(KeyParsingError{KeyParsingErrorKind::FailedToDecodeBase32,
                                       "failed to decode base32 string"});
        }
        buffer = (buffer << 5) | static_cast<uint32_t>(val);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            if (idx >= 32) {
                return Err(KeyParsingError{KeyParsingErrorKind::InvalidLength, "invalid length"});
            }
            out[idx++] = static_cast<uint8_t>((buffer >> bits) & 0xFFU);
        }
    }
    if (idx != 32 || (bits > 0 && (buffer & ((uint32_t{1} << bits) - 1)) != 0)) {
        return Err(KeyParsingError{KeyParsingErrorKind::FailedToDecodeBase32,
                                   "failed to decode base32 string"});
    }
    guard.active = false;
    return Result<void, KeyParsingError>::ok();
}

}  // namespace

// --- Signature ---

Signature Signature::from_bytes(std::span<const uint8_t, kLength> bytes) {
    std::array<uint8_t, kLength> arr{};
    std::memcpy(arr.data(), bytes.data(), kLength);
    return Signature(arr);
}

Result<Signature, SignatureParsingError> Signature::try_from(std::span<const uint8_t> bytes) {
    if (bytes.size() != kLength) {
        return Err(SignatureParsingError{"Could not parse ed25519 signature: invalid length"});
    }
    std::array<uint8_t, kLength> arr{};
    std::memcpy(arr.data(), bytes.data(), kLength);
    return Signature(arr);
}

std::string Signature::to_string() const {
    return hex_encode_lower(bytes_);
}

void Signature::encode_postcard(PostcardEncoder& enc) const {
    enc.write_fixed_bytes(bytes_);
}

Result<Signature, PostcardError> Signature::decode_postcard(PostcardDecoder& dec) {
    auto arr = dec.read_fixed_array<kLength>();
    if (arr.is_err()) return Err(std::move(arr).error());
    return Signature(arr.value());
}

// --- PublicKey ---

Result<PublicKey, KeyParsingError> PublicKey::from_bytes(std::span<const uint8_t, kLength> bytes) {
    UniqueBnCtx ctx(BN_CTX_new());
    if (!decompress_edwards_point(bytes, nullptr, nullptr, ctx.get())) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidKeyData,
                                   "data is not a valid public key"});
    }
    std::array<uint8_t, kLength> arr{};
    std::memcpy(arr.data(), bytes.data(), kLength);
    return PublicKey(arr);
}

Result<PublicKey, KeyParsingError> PublicKey::try_from(std::span<const uint8_t> bytes) {
    if (bytes.size() != kLength) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidKeyData,
                                   "data is not a valid public key"});
    }
    return from_bytes(std::span<const uint8_t, kLength>(bytes.data(), kLength));
}

Result<PublicKey, KeyParsingError> PublicKey::from_str(std::string_view s) {
    std::array<uint8_t, 32> bytes{};
    auto res = decode_base32_or_hex_into(s, bytes, /*cleanse_temp=*/false);
    if (res.is_err()) return Err(std::move(res).error());
    return from_bytes(bytes);
}

Result<PublicKey, KeyParsingError> PublicKey::from_z32(std::string_view s) {
    auto decoded = z32_decode(s);
    if (decoded.is_err()) {
        return Err(KeyParsingError{KeyParsingErrorKind::FailedToDecodeBase32,
                                   "failed to decode base32 string"});
    }
    return try_from(decoded.value());
}

Result<PublicKey, KeyParsingError> PublicKey::from_spki_der(std::span<const uint8_t> der) {
    if (der.size() != kSpkiDerLength) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidLength,
                                   "invalid Ed25519 SPKI DER length"});
    }
    if (std::memcmp(der.data(), kEd25519SpkiPrefix.data(), kEd25519SpkiPrefix.size()) != 0) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidKeyData,
                                   "invalid Ed25519 SPKI DER prefix"});
    }
    return from_bytes(std::span<const uint8_t, kLength>(der.data() + 12, kLength));
}

std::string PublicKey::to_string() const {
    return hex_encode_lower(bytes_);
}

std::string PublicKey::fmt_short() const {
    return hex_encode_lower(std::span<const uint8_t>(bytes_.data(), 5));
}

std::string PublicKey::to_z32() const {
    return z32_encode(bytes_);
}

std::array<uint8_t, PublicKey::kSpkiDerLength> PublicKey::to_spki_der() const noexcept {
    std::array<uint8_t, kSpkiDerLength> out{};
    std::memcpy(out.data(), kEd25519SpkiPrefix.data(), kEd25519SpkiPrefix.size());
    std::memcpy(out.data() + kEd25519SpkiPrefix.size(), bytes_.data(), kLength);
    return out;
}

Result<void, SignatureError> PublicKey::verify(std::span<const uint8_t> message,
                                               const Signature& signature) const {
    // 1. Strict checks matching ed25519-dalek::verify_strict:
    //    - Reject small-order public key A (e.g. [0; 32], identity, torsion points).
    //    - Reject small-order or invalid signature commitment R (sig[0..32]).
    //    - Reject non-canonical scalar S >= L (sig[32..64]).
    const auto& sig_bytes = signature.to_bytes();
    auto r_span = std::span<const uint8_t, 32>(sig_bytes.data(), 32);
    auto s_span = std::span<const uint8_t, 32>(sig_bytes.data() + 32, 32);

    if (is_small_order_or_invalid(bytes_) || is_small_order_or_invalid(r_span) ||
        !is_canonical_scalar(s_span)) {
        return Err(SignatureError{"Invalid signature"});
    }

    // 2. Cofactorless RFC 8032 Ed25519 verification via OpenSSL.
    UniqueEvpPkey pkey(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, bytes_.data(), bytes_.size()));
    if (!pkey) {
        return Err(SignatureError{"Invalid signature"});
    }
    UniqueEvpMdCtx md_ctx(EVP_MD_CTX_new());
    if (!md_ctx) {
        return Err(SignatureError{"Invalid signature"});
    }
    if (EVP_DigestVerifyInit(md_ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1) {
        return Err(SignatureError{"Invalid signature"});
    }
    int ok = EVP_DigestVerify(md_ctx.get(), sig_bytes.data(), sig_bytes.size(),
                              message.empty() ? reinterpret_cast<const uint8_t*>("")
                                              : message.data(),
                              message.size());
    if (ok != 1) {
        return Err(SignatureError{"Invalid signature"});
    }
    return Result<void, SignatureError>::ok();
}

bool PublicKey::is_small_order() const noexcept {
    return is_small_order_or_invalid(bytes_);
}

void PublicKey::encode_postcard(PostcardEncoder& enc) const {
    enc.write_fixed_bytes(bytes_);
}

Result<PublicKey, PostcardError> PublicKey::decode_postcard(PostcardDecoder& dec) {
    auto arr = dec.read_fixed_array<kLength>();
    if (arr.is_err()) return Err(std::move(arr).error());
    auto pk = PublicKey::from_bytes(arr.value());
    if (pk.is_err()) {
        return Err(PostcardError{PostcardErrorKind::InvalidValue, pk.error().message});
    }
    return pk.value();
}

// --- SecretKey ---

SecretKey::SecretKey() = default;

SecretKey::~SecretKey() {
    zeroize();
}

SecretKey::SecretKey(const SecretKey& other) : seed_(other.seed_) {}

SecretKey& SecretKey::operator=(const SecretKey& other) {
    if (this != &other) {
        zeroize();
        seed_ = other.seed_;
    }
    return *this;
}

SecretKey::SecretKey(SecretKey&& other) noexcept : seed_(other.seed_) {
    other.zeroize();
}

SecretKey& SecretKey::operator=(SecretKey&& other) noexcept {
    if (this != &other) {
        zeroize();
        seed_ = other.seed_;
        other.zeroize();
    }
    return *this;
}

void SecretKey::zeroize() noexcept {
    OPENSSL_cleanse(seed_.data(), seed_.size());
}

SecretKey SecretKey::generate() {
    SecretKey key;
    if (RAND_bytes(key.seed_.data(), static_cast<int>(key.seed_.size())) != 1) {
        key.zeroize();
        std::abort();
    }
    return key;
}

SecretKey SecretKey::from_bytes(std::span<const uint8_t, kLength> bytes) {
    SecretKey key;
    std::memcpy(key.seed_.data(), bytes.data(), kLength);
    return key;
}

Result<SecretKey, KeyParsingError> SecretKey::try_from(std::span<const uint8_t> bytes) {
    if (bytes.size() != kLength) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidLength, "invalid length"});
    }
    return from_bytes(std::span<const uint8_t, kLength>(bytes.data(), kLength));
}

Result<SecretKey, KeyParsingError> SecretKey::from_str(std::string_view s) {
    std::array<uint8_t, kLength> seed{};
    ScopedCleanseBuf guard{seed, true};
    auto res = decode_base32_or_hex_into(s, seed, /*cleanse_on_error=*/true);
    if (res.is_err()) {
        return Err(std::move(res).error());
    }
    SecretKey key;
    std::memcpy(key.seed_.data(), seed.data(), kLength);
    return key;
}

PublicKey SecretKey::public_key() const {
    UniqueEvpPkey pkey(
        EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed_.data(), seed_.size()));
    if (!pkey) {
        std::abort();
    }
    std::array<uint8_t, PublicKey::kLength> pub{};
    size_t pub_len = pub.size();
    if (EVP_PKEY_get_raw_public_key(pkey.get(), pub.data(), &pub_len) != 1 ||
        pub_len != PublicKey::kLength) {
        std::abort();
    }
    return PublicKey(pub);
}

Signature SecretKey::sign(std::span<const uint8_t> message) const {
    UniqueEvpPkey pkey(
        EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed_.data(), seed_.size()));
    if (!pkey) {
        std::abort();
    }
    UniqueEvpMdCtx md_ctx(EVP_MD_CTX_new());
    if (!md_ctx) {
        std::abort();
    }
    if (EVP_DigestSignInit(md_ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1) {
        std::abort();
    }
    std::array<uint8_t, Signature::kLength> sig{};
    size_t sig_len = sig.size();
    if (EVP_DigestSign(
            md_ctx.get(), sig.data(), &sig_len,
            message.empty() ? reinterpret_cast<const uint8_t*>("") : message.data(),
            message.size()) != 1 ||
        sig_len != Signature::kLength) {
        std::abort();
    }
    return Signature::from_bytes(sig);
}

bool SecretKey::operator==(const SecretKey& other) const noexcept {
    return CRYPTO_memcmp(seed_.data(), other.seed_.data(), seed_.size()) == 0;
}

std::ostream& operator<<(std::ostream& os, const PublicKey& key) {
    return os << key.to_string();
}

std::ostream& operator<<(std::ostream& os, const Signature& sig) {
    return os << sig.to_string();
}

void to_json(nlohmann::json& j, const PublicKey& key) {
    j = key.to_string();
}

Result<PublicKey, KeyParsingError> public_key_from_json(const nlohmann::json& j) {
    if (!j.is_string()) {
        return Err(KeyParsingError{KeyParsingErrorKind::InvalidKeyData,
                                   "expected hex string for PublicKey"});
    }
    return PublicKey::from_str(j.get<std::string>());
}

}  // namespace iroh::base

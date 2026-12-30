#include "src/io/native/tls_context.hpp"

#include <cstring>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <windows.h>
#  include <wincrypt.h>
// Avoid macro collisions between wincrypt.h and OpenSSL headers.
#  undef X509_NAME
#  undef X509_EXTENSIONS
#  undef PKCS7_SIGNER_INFO
#  undef OCSP_REQUEST
#  undef OCSP_RESPONSE
#endif

#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace iroh::io::native_detail {

#ifdef _WIN32
#ifndef CERT_DISALLOWED_FILETIME_PROP_ID
#  define CERT_DISALLOWED_FILETIME_PROP_ID 104
#endif
#ifndef CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID
#  define CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID 122
#endif
#ifndef CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE
#  define CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE 0x00000100
#endif
#ifndef CERT_CHAIN_DISABLE_AIA
#  define CERT_CHAIN_DISABLE_AIA 0x00002000
#endif
#ifndef SECURITY_FLAG_IGNORE_CERT_CN_INVALID
#  define SECURITY_FLAG_IGNORE_CERT_CN_INVALID 0x00001000
#endif

namespace {

bool IsWindowsRootCertTrustedForServerAuth(
    PCCERT_CONTEXT cert_ctx,
    const std::unordered_set<std::string>& disallowed_der) {
  if (!cert_ctx || !cert_ctx->pbCertEncoded || cert_ctx->cbCertEncoded == 0 ||
      (cert_ctx->dwCertEncodingType & X509_ASN_ENCODING) == 0) {
    return false;
  }

  // Exclude any root present in the Windows "Disallowed" store.
  if (disallowed_der.count(std::string(
          reinterpret_cast<const char*>(cert_ctx->pbCertEncoded),
          cert_ctx->cbCertEncoded)) > 0) {
    return false;
  }

  // Reject globally disallowed roots (prop 104, even when cb == 0).
  // Fail closed if the property query fails with anything other than NOT_FOUND.
  DWORD disallowed_cb = 0;
  if (CertGetCertificateContextProperty(
          cert_ctx, CERT_DISALLOWED_FILETIME_PROP_ID, nullptr,
          &disallowed_cb)) {
    return false;
  }
  if (GetLastError() != CRYPT_E_NOT_FOUND) {
    return false;
  }

  // Decode EKU-scoped disallowance (prop 122, ASN.1 DER X509_ENHANCED_KEY_USAGE).
  // Active TLS roots (e.g. GlobalSign Root CA - R6) may disallow only non-TLS
  // EKUs like OCSP Signing; reject if decode fails, EKU list is empty, or it
  // targets Server Authentication / Any EKU.
  DWORD dis_eku_cb = 0;
  if (CertGetCertificateContextProperty(
          cert_ctx, CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID, nullptr,
          &dis_eku_cb)) {
    if (dis_eku_cb == 0) {
      return false;
    }
    std::vector<uint8_t> raw(dis_eku_cb);
    if (!CertGetCertificateContextProperty(
            cert_ctx, CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID, raw.data(),
            &dis_eku_cb)) {
      return false;
    }
    PCERT_ENHKEY_USAGE dis_usage = nullptr;
    DWORD decoded_cb = 0;
    if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE,
                             raw.data(), dis_eku_cb, CRYPT_DECODE_ALLOC_FLAG,
                             nullptr, &dis_usage, &decoded_cb) ||
        !dis_usage) {
      return false;
    }
    bool blocks_server_auth = (dis_usage->cUsageIdentifier == 0 ||
                               dis_usage->rgpszUsageIdentifier == nullptr);
    for (DWORD i = 0;
         !blocks_server_auth && i < dis_usage->cUsageIdentifier; ++i) {
      const LPSTR oid = dis_usage->rgpszUsageIdentifier[i];
      if (!oid) continue;
      if (std::strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) == 0 ||
          std::strcmp(oid, szOID_ANY_ENHANCED_KEY_USAGE) == 0) {
        blocks_server_auth = true;
      }
    }
    LocalFree(dis_usage);
    if (blocks_server_auth) {
      return false;
    }
  } else if (GetLastError() != CRYPT_E_NOT_FOUND) {
    return false;
  }

  if (!cert_ctx->pCertInfo ||
      CertVerifyTimeValidity(nullptr, cert_ctx->pCertInfo) != 0) {
    return false;
  }

  // If no out-of-band CERT_ENHKEY_USAGE_PROP_ID property is attached to the
  // store context, Windows imposes no store-level EKU restriction on the root.
  DWORD prop_cb = 0;
  if (!CertGetCertificateContextProperty(cert_ctx, CERT_ENHKEY_USAGE_PROP_ID,
                                         nullptr, &prop_cb)) {
    return GetLastError() == CRYPT_E_NOT_FOUND;
  }

  DWORD eku_cb = 0;
  if (!CertGetEnhancedKeyUsage(cert_ctx, CERT_FIND_PROP_ONLY_ENHKEY_USAGE_FLAG,
                               nullptr, &eku_cb) ||
      eku_cb == 0) {
    return false;
  }

  std::vector<uint8_t> eku_buf(eku_cb);
  auto* usage = reinterpret_cast<PCERT_ENHKEY_USAGE>(eku_buf.data());
  if (!CertGetEnhancedKeyUsage(cert_ctx, CERT_FIND_PROP_ONLY_ENHKEY_USAGE_FLAG,
                               usage, &eku_cb)) {
    return false;
  }

  // An explicit empty EKU property marks an explicitly disabled/distrusted CA.
  if (usage->cUsageIdentifier == 0 || usage->rgpszUsageIdentifier == nullptr) {
    return false;
  }

  for (DWORD i = 0; i < usage->cUsageIdentifier; ++i) {
    const LPSTR oid = usage->rgpszUsageIdentifier[i];
    if (!oid) continue;
    if (std::strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) == 0 ||
        std::strcmp(oid, szOID_ANY_ENHANCED_KEY_USAGE) == 0) {
      return true;
    }
  }
  return false;
}

bool EncodeX509ToDer(X509* cert, std::vector<uint8_t>* out_der) {
  if (!cert || !out_der) return false;
  const int len = i2d_X509(cert, nullptr);
  if (len <= 0) return false;
  out_der->resize(static_cast<size_t>(len));
  unsigned char* p = out_der->data();
  return i2d_X509(cert, &p) == len;
}

// Runs OpenSSL's strict X509_verify_cert (enforcing RFC 9525 SAN/IP checks)
// AND validates the peer certificate chain against Windows CryptoAPI with
// zero blocking network I/O, enforcing NotBefore EKU cutoffs (props 126/127)
// and "Disallowed" intermediate/root certificates.
int VerifyPeerCertWithWindowsChain(X509_STORE_CTX* store_ctx, void* /*arg*/) {
  const int ossl_ok = X509_verify_cert(store_ctx);
  if (ossl_ok != 1) {
    return ossl_ok;
  }

  X509* leaf = X509_STORE_CTX_get0_cert(store_ctx);
  std::vector<uint8_t> leaf_der;
  if (!EncodeX509ToDer(leaf, &leaf_der)) {
    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
    return 0;
  }

  PCCERT_CONTEXT leaf_ctx = CertCreateCertificateContext(
      X509_ASN_ENCODING, leaf_der.data(), static_cast<DWORD>(leaf_der.size()));
  if (!leaf_ctx) {
    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
    return 0;
  }

  HCERTSTORE additional_store = CertOpenStore(
      CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
  if (!additional_store) {
    CertFreeCertificateContext(leaf_ctx);
    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_UNSPECIFIED);
    return 0;
  }

  STACK_OF(X509)* untrusted = X509_STORE_CTX_get0_untrusted(store_ctx);
  if (untrusted) {
    const int n = sk_X509_num(untrusted);
    std::vector<uint8_t> inter_der;
    for (int i = 0; i < n; ++i) {
      X509* inter = sk_X509_value(untrusted, i);
      if (EncodeX509ToDer(inter, &inter_der)) {
        (void)CertAddEncodedCertificateToStore(
            additional_store, X509_ASN_ENCODING, inter_der.data(),
            static_cast<DWORD>(inter_der.size()), CERT_STORE_ADD_USE_EXISTING,
            nullptr);
      }
    }
  }

  CERT_CHAIN_PARA chain_para{};
  chain_para.cbSize = sizeof(chain_para);
  static char kServerAuthOid[] = szOID_PKIX_KP_SERVER_AUTH;
  LPSTR usage_oids[] = {kServerAuthOid};
  chain_para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
  chain_para.RequestedUsage.Usage.cUsageIdentifier = 1;
  chain_para.RequestedUsage.Usage.rgpszUsageIdentifier = usage_oids;

  PCCERT_CHAIN_CONTEXT chain_ctx = nullptr;
  const DWORD chain_flags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL |
                            CERT_CHAIN_DISABLE_AIA |
                            CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE;
  if (!CertGetCertificateChain(nullptr, leaf_ctx, nullptr, additional_store,
                               &chain_para, chain_flags, nullptr, &chain_ctx) ||
      !chain_ctx) {
    CertCloseStore(additional_store, 0);
    CertFreeCertificateContext(leaf_ctx);
    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_CERT_UNTRUSTED);
    return 0;
  }

  SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_policy{};
  ssl_policy.cbSize = sizeof(ssl_policy);
  ssl_policy.dwAuthType = AUTHTYPE_SERVER;
  // Windows CERT_CHAIN_POLICY_SSL fails with CERT_E_CN_NO_MATCH when
  // pwszServerName is nullptr unless SECURITY_FLAG_IGNORE_CERT_CN_INVALID is
  // set; hostname/IP SAN matching is already strictly enforced per RFC 9525 by
  // OpenSSL X509_verify_cert() above.
  ssl_policy.fdwChecks = SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
  ssl_policy.pwszServerName = nullptr;

  CERT_CHAIN_POLICY_PARA policy_para{};
  policy_para.cbSize = sizeof(policy_para);
  policy_para.dwFlags = 0;
  policy_para.pvExtraPolicyPara = &ssl_policy;

  CERT_CHAIN_POLICY_STATUS policy_status{};
  policy_status.cbSize = sizeof(policy_status);

  const BOOL policy_ok = CertVerifyCertificateChainPolicy(
      CERT_CHAIN_POLICY_SSL, chain_ctx, &policy_para, &policy_status);
  const DWORD trust_err = chain_ctx->TrustStatus.dwErrorStatus;
  const DWORD policy_err = policy_status.dwError;

  CertFreeCertificateChain(chain_ctx);
  CertCloseStore(additional_store, 0);
  CertFreeCertificateContext(leaf_ctx);

  if (!policy_ok || policy_err != 0) {
    const int x509_err =
        ((trust_err & (CERT_TRUST_IS_REVOKED |
                       CERT_TRUST_IS_EXPLICIT_DISTRUST)) != 0 ||
         policy_err == CERT_E_REVOKED ||
         policy_err == TRUST_E_EXPLICIT_DISTRUST)
            ? X509_V_ERR_CERT_REVOKED
            : X509_V_ERR_CERT_UNTRUSTED;
    X509_STORE_CTX_set_error(store_ctx, x509_err);
    return 0;
  }

  return 1;
}

}  // namespace
#endif

std::string LastOpenSslErrorString() {
  std::ostringstream oss;
  unsigned long code = 0;
  bool first = true;
  while ((code = ERR_get_error()) != 0) {
    if (!first) oss << "; ";
    first = false;
    char buf[256];
    ERR_error_string_n(code, buf, sizeof(buf));
    oss << buf;
  }
  return oss.str().empty() ? "unknown OpenSSL error" : oss.str();
}

UniqueSslCtx CreateNativeTlsClientContext(bool insecure_skip_verify,
                                          std::string* err) {
  UniqueSslCtx ctx(SSL_CTX_new(TLS_client_method()));
  if (!ctx) {
    if (err) *err = "SSL_CTX_new failed: " + LastOpenSslErrorString();
    return nullptr;
  }

  if (SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1) {
    if (err) {
      *err = "SSL_CTX_set_min_proto_version failed: " + LastOpenSslErrorString();
    }
    return nullptr;
  }

  // Defense-in-depth (D1): disable TLS 1.2 renegotiation.
  SSL_CTX_set_options(ctx.get(), SSL_OP_NO_RENEGOTIATION);

  if (insecure_skip_verify) {
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
    return ctx;
  }

  SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);

#ifdef _WIN32
  X509_STORE* x509_store = SSL_CTX_get_cert_store(ctx.get());
  if (!x509_store) {
    if (err) *err = "SSL_CTX_get_cert_store returned null";
    return nullptr;
  }

  // Build exclusion set from Windows "Disallowed" certificate store.
  std::unordered_set<std::string> disallowed_der;
  HCERTSTORE disallowed_store = CertOpenSystemStoreA(0, "Disallowed");
  if (!disallowed_store) {
    if (err) *err = "CertOpenSystemStoreA(Disallowed) failed";
    return nullptr;
  }
  PCCERT_CONTEXT dis_ctx = nullptr;
  while ((dis_ctx = CertEnumCertificatesInStore(disallowed_store, dis_ctx)) !=
         nullptr) {
    if (dis_ctx->pbCertEncoded && dis_ctx->cbCertEncoded > 0) {
      disallowed_der.emplace(
          reinterpret_cast<const char*>(dis_ctx->pbCertEncoded),
          dis_ctx->cbCertEncoded);
    }
  }
  CertCloseStore(disallowed_store, 0);

  HCERTSTORE win_store = CertOpenSystemStoreA(0, "ROOT");
  if (!win_store) {
    if (err) *err = "CertOpenSystemStoreA(ROOT) failed";
    return nullptr;
  }

  size_t loaded_count = 0;
  PCCERT_CONTEXT cert_ctx = nullptr;
  while ((cert_ctx = CertEnumCertificatesInStore(win_store, cert_ctx)) !=
         nullptr) {
    if (!IsWindowsRootCertTrustedForServerAuth(cert_ctx, disallowed_der)) {
      continue;
    }
    const unsigned char* der = cert_ctx->pbCertEncoded;
    X509* x509 =
        d2i_X509(nullptr, &der, static_cast<long>(cert_ctx->cbCertEncoded));
    if (x509 != nullptr) {
      if (X509_STORE_add_cert(x509_store, x509) == 1) {
        ++loaded_count;
      } else {
        const unsigned long ossl_err = ERR_peek_last_error();
        if (ERR_GET_LIB(ossl_err) == ERR_LIB_X509 &&
            ERR_GET_REASON(ossl_err) == X509_R_CERT_ALREADY_IN_HASH_TABLE) {
          ERR_clear_error();
        } else {
          const std::string detail = LastOpenSslErrorString();
          X509_free(x509);
          CertFreeCertificateContext(cert_ctx);
          CertCloseStore(win_store, 0);
          if (err) *err = "X509_STORE_add_cert failed: " + detail;
          return nullptr;
        }
      }
      X509_free(x509);
    } else {
      ERR_clear_error();
    }
  }
  CertCloseStore(win_store, 0);

  if (loaded_count == 0) {
    if (err) *err = "No root CA certificates loaded from Windows ROOT store";
    return nullptr;
  }

  SSL_CTX_set_cert_verify_callback(ctx.get(), &VerifyPeerCertWithWindowsChain,
                                   nullptr);
#else
  if (SSL_CTX_set_default_verify_paths(ctx.get()) != 1) {
    if (err) {
      *err = "SSL_CTX_set_default_verify_paths failed: " +
             LastOpenSslErrorString();
    }
    return nullptr;
  }
#endif

  return ctx;
}

}  // namespace iroh::io::native_detail

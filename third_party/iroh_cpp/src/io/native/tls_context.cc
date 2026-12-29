#include "src/io/native/tls_context.hpp"

#include <sstream>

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

namespace iroh::io::native_detail {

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

  HCERTSTORE win_store = CertOpenSystemStoreA(0, "ROOT");
  if (!win_store) {
    if (err) *err = "CertOpenSystemStoreA(ROOT) failed";
    return nullptr;
  }

  size_t loaded_count = 0;
  PCCERT_CONTEXT cert_ctx = nullptr;
  while ((cert_ctx = CertEnumCertificatesInStore(win_store, cert_ctx)) !=
         nullptr) {
    if ((cert_ctx->dwCertEncodingType & X509_ASN_ENCODING) == 0) continue;
    const unsigned char* der = cert_ctx->pbCertEncoded;
    X509* x509 =
        d2i_X509(nullptr, &der, static_cast<long>(cert_ctx->cbCertEncoded));
    if (x509 != nullptr) {
      if (X509_STORE_add_cert(x509_store, x509) == 1) {
        ++loaded_count;
      } else {
        // Ignore duplicate certificates already in the store.
        ERR_clear_error();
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

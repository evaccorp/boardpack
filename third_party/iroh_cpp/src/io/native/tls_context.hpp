#ifndef IROH_IO_NATIVE_TLS_CONTEXT_HPP
#define IROH_IO_NATIVE_TLS_CONTEXT_HPP

#include <memory>
#include <string>

#include <openssl/ssl.h>

namespace iroh::io::native_detail {

struct SslCtxDeleter {
  void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
};
using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;

// Creates a TLS client SSL_CTX configured with system root CAs:
//   - Windows (_WIN32): loads certificates from the Windows "ROOT" store via wincrypt.
//   - POSIX: loads OpenSSL default verify paths.
// Verification is ALWAYS enabled unless `insecure_skip_verify` is true (test-only).
UniqueSslCtx CreateNativeTlsClientContext(bool insecure_skip_verify,
                                          std::string* err);

std::string LastOpenSslErrorString();

}  // namespace iroh::io::native_detail

#endif  // IROH_IO_NATIVE_TLS_CONTEXT_HPP

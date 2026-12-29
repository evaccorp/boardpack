#ifndef IROH_IO_ERROR_HPP
#define IROH_IO_ERROR_HPP

#include <string>
#include <utility>

namespace iroh::io {

enum class IoErrorCode {
  kOk = 0,
  kInvalidUrl,
  kDnsFailed,
  kConnectFailed,
  kTlsHandshakeFailed,
  kTlsVerifyFailed,
  kTimeout,
  kCancelled,
  kClosed,
  kProtocolError,
  kFrameTooLarge,
  kIoFailure,
  kNotSupported,
};

struct IoError {
  IoErrorCode code = IoErrorCode::kOk;
  std::string message;

  static IoError Ok() { return {}; }
  static IoError Make(IoErrorCode c, std::string msg) {
    return IoError{c, std::move(msg)};
  }

  bool ok() const { return code == IoErrorCode::kOk; }
  explicit operator bool() const { return !ok(); }
};

}  // namespace iroh::io

#endif  // IROH_IO_ERROR_HPP

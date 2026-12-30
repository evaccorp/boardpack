#ifndef IROH_IO_NATIVE_NON_BLOCKING_STREAM_HPP
#define IROH_IO_NATIVE_NON_BLOCKING_STREAM_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <openssl/ssl.h>

#include "iroh/io/codec.hpp"
#include "iroh/io/error.hpp"
#include "iroh/io/native.hpp"
#include "src/io/native/loop_control.hpp"
#include "src/io/native/tls_context.hpp"

namespace iroh::io::native_detail {

// Non-blocking TCP (+ optional OpenSSL TLS) stream driven by NativeEventLoop.
// Supports CRT-teardown-safe async DNS, SSRF IP filtering, dual-stack address
// fallback on connect failure, and clean shutdown.
class NonBlockingStream
    : public std::enable_shared_from_this<NonBlockingStream> {
 public:
  struct Callbacks {
    std::function<void()> on_connected;
    std::function<void(std::span<const uint8_t>)> on_data;
    std::function<void()> on_eof;
    std::function<void(IoError)> on_error;
    std::function<void()> on_write_drained;
  };

  NonBlockingStream(NativeEventLoop* loop, Callbacks callbacks);
  ~NonBlockingStream();

  void connect(const ParsedUrl& url, int64_t timeout_ms,
               bool insecure_skip_verify, bool block_private_ips = false);
  bool write(std::span<const uint8_t> data);
  void close();

  bool is_open() const { return state_ == State::kOpen; }
  bool has_pending_writes() const { return write_offset_ < write_buf_.size(); }

 private:
  enum class State {
    kIdle,
    kResolvingDns,
    kConnecting,
    kTlsHandshake,
    kOpen,
    kClosed,
  };

  NativeEventLoop* live_loop() const {
    return loop_control_ ? loop_control_->live_loop() : nullptr;
  }

  void on_dns_complete(DnsCompletion comp);
  bool try_next_address();
  void start_tls_handshake();
  void on_socket_event(uint32_t revents);
  void handle_connect_event(uint32_t revents);
  void handle_tls_handshake();
  void handle_io(uint32_t revents);
  void flush_writes();
  void drain_reads();
  void update_io_watch_events();
  void update_watch_events(uint32_t events);
  void fail(IoError err);
  void cleanup_socket();

  std::shared_ptr<LoopControl> loop_control_;
  Callbacks callbacks_;

  State state_ = State::kIdle;
  bool use_tls_ = false;
  bool insecure_skip_verify_ = false;
  bool block_private_ips_ = false;
  std::string sni_host_;
  bool is_ip_literal_ = false;

  uint64_t dns_job_id_ = 0;
  std::vector<DnsResolvedAddr> addrs_;
  size_t next_addr_index_ = 0;

  SocketFd fd_ = kInvalidSocketFd;
  uint32_t watched_events_ = 0;
  TimerId timeout_timer_ = kInvalidTimerId;

  UniqueSslCtx ssl_ctx_;
  SSL* ssl_ = nullptr;
  bool tls_handshake_done_ = false;
  bool tls_fatal_error_ = false;

  std::vector<uint8_t> write_buf_;
  size_t write_offset_ = 0;
  size_t pending_tls_write_len_ = 0;
  bool want_write_for_read_ = false;
  bool want_read_for_write_ = false;
  bool read_continue_posted_ = false;
};

}  // namespace iroh::io::native_detail

#endif  // IROH_IO_NATIVE_NON_BLOCKING_STREAM_HPP

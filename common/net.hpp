#pragma once

#include "iodirect/protocol.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace iodirect {

// Length-framed request/response over a connected SOCK_STREAM socket.
class Conn {
 public:
  explicit Conn(int fd = -1);
  Conn(const Conn&) = delete;
  Conn& operator=(const Conn&) = delete;
  Conn(Conn&& other) noexcept;
  Conn& operator=(Conn&& other) noexcept;
  ~Conn();

  int fd() const { return fd_; }
  bool valid() const { return fd_ >= 0; }
  void close();

  void send_all(const void* data, size_t n);
  void recv_all(void* data, size_t n);

  void send_header(const MessageHeader& h);
  MessageHeader recv_header();

  void send_msg(Op op, Status status, uint64_t request_id,
                const void* payload, size_t payload_len);
  // Receives header + payload into out_payload (resized).
  MessageHeader recv_msg(std::vector<uint8_t>& out_payload);

 private:
  int fd_;
};

Conn connect_unix(const std::string& path);
Conn connect_tcp(const std::string& host, uint16_t port);

int listen_unix(const std::string& path, int backlog = 16);
int listen_tcp(uint16_t port, int backlog = 16);
Conn accept_conn(int listen_fd);

// Best-effort TCP_NODELAY; no-op / ignored errors on non-TCP fds.
void set_tcp_nodelay(int fd);

}  // namespace iodirect

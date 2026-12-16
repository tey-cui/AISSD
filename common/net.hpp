#pragma once

#include "iodirect/protocol.hpp"
#include "os_socket.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace iodirect {

// Length-framed request/response over a connected SOCK_STREAM socket.
class Conn {
 public:
  explicit Conn(socket_t fd = kInvalidSocket);
  Conn(const Conn&) = delete;
  Conn& operator=(const Conn&) = delete;
  Conn(Conn&& other) noexcept;
  Conn& operator=(Conn&& other) noexcept;
  ~Conn();

  socket_t fd() const { return fd_; }
  bool valid() const { return fd_ != kInvalidSocket; }
  void close();

  void send_all(const void* data, size_t n);
  void recv_all(void* data, size_t n);

  void send_header(const MessageHeader& h);
  MessageHeader recv_header();

  void send_msg(Op op, Status status, uint64_t request_id,
                const void* payload, size_t payload_len);
  MessageHeader recv_msg(std::vector<uint8_t>& out_payload);

 private:
  socket_t fd_;
};

// Unix domain sockets: POSIX only. On Windows these throw Status::InvalidArg.
Conn connect_unix(const std::string& path);
socket_t listen_unix(const std::string& path, int backlog = 16);

Conn connect_tcp(const std::string& host, uint16_t port);
socket_t listen_tcp(uint16_t port, int backlog = 16);
Conn accept_conn(socket_t listen_fd);

void set_tcp_nodelay(socket_t fd);

// Portable accept wait with timeout. Returns true if a connection is pending.
bool wait_readable(socket_t fd, int timeout_ms);

}  // namespace iodirect

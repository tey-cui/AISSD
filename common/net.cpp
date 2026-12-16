#include "net.hpp"

#include "iodirect/error.hpp"

#include <cstring>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

namespace iodirect {
namespace {

[[noreturn]] void throw_sys(const char* ctx) {
  const int e = last_socket_errno();
  throw Error(Status::IoError, std::string(ctx) + ": " + socket_error_string(e));
}

}  // namespace

Conn::Conn(socket_t fd) : fd_(fd) { net_global_init(); }

Conn::Conn(Conn&& other) noexcept : fd_(other.fd_) {
  other.fd_ = kInvalidSocket;
}

Conn& Conn::operator=(Conn&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = other.fd_;
    other.fd_ = kInvalidSocket;
  }
  return *this;
}

Conn::~Conn() { close(); }

void Conn::close() {
  if (fd_ != kInvalidSocket) {
    close_socket(fd_);
    fd_ = kInvalidSocket;
  }
}

void Conn::send_all(const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  size_t sent = 0;
  while (sent < n) {
#if defined(_WIN32)
    const int r = ::send(fd_, reinterpret_cast<const char*>(p + sent),
                         static_cast<int>(n - sent), 0);
#else
    const ssize_t r = ::send(fd_, p + sent, n - sent, MSG_NOSIGNAL);
#endif
    if (r < 0) {
#if !defined(_WIN32)
      if (errno == EINTR) continue;
#endif
      throw_sys("send");
    }
    if (r == 0) throw Error(Status::IoError, "send: peer closed");
    sent += static_cast<size_t>(r);
  }
}

void Conn::recv_all(void* data, size_t n) {
  auto* p = static_cast<uint8_t*>(data);
  size_t got = 0;
  while (got < n) {
#if defined(_WIN32)
    const int r =
        ::recv(fd_, reinterpret_cast<char*>(p + got), static_cast<int>(n - got), 0);
#else
    const ssize_t r = ::recv(fd_, p + got, n - got, 0);
#endif
    if (r < 0) {
#if !defined(_WIN32)
      if (errno == EINTR) continue;
#endif
      throw_sys("recv");
    }
    if (r == 0) throw Error(Status::IoError, "recv: peer closed");
    got += static_cast<size_t>(r);
  }
}

void Conn::send_header(const MessageHeader& h) { send_all(&h, sizeof(h)); }

MessageHeader Conn::recv_header() {
  MessageHeader h{};
  recv_all(&h, sizeof(h));
  if (h.magic != kMagic) {
    throw Error(Status::ProtocolError, "bad magic");
  }
  if (h.version != kProtocolVersion) {
    throw Error(Status::ProtocolError, "unsupported protocol version");
  }
  return h;
}

void Conn::send_msg(Op op, Status status, uint64_t request_id,
                    const void* payload, size_t payload_len) {
  MessageHeader h{};
  h.op = static_cast<uint32_t>(op);
  h.status = static_cast<uint32_t>(status);
  h.request_id = request_id;
  h.payload_len = payload_len;
  send_header(h);
  if (payload_len > 0) {
    send_all(payload, payload_len);
  }
}

MessageHeader Conn::recv_msg(std::vector<uint8_t>& out_payload) {
  MessageHeader h = recv_header();
  out_payload.resize(static_cast<size_t>(h.payload_len));
  if (h.payload_len > 0) {
    recv_all(out_payload.data(), out_payload.size());
  }
  return h;
}

Conn connect_unix(const std::string& path) {
#if defined(_WIN32)
  (void)path;
  throw Error(Status::InvalidArg,
              "unix sockets not available on Windows; use TCP or --local");
#else
  net_global_init();
  socket_t fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_UNIX)");

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    close_socket(fd);
    throw Error(Status::InvalidArg, "unix path too long");
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    const int e = errno;
    close_socket(fd);
    throw Error(Status::IoError,
                std::string("connect(") + path + "): " + std::strerror(e));
  }
  return Conn(fd);
#endif
}

Conn connect_tcp(const std::string& host, uint16_t port) {
  net_global_init();
  socket_t fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd == kInvalidSocket) throw_sys("socket(AF_INET)");

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
    close_socket(fd);
    throw Error(Status::InvalidArg, "bad host address: " + host);
  }

  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    const int e = last_socket_errno();
    close_socket(fd);
    throw Error(Status::IoError,
                std::string("connect_tcp: ") + socket_error_string(e));
  }
  set_tcp_nodelay(fd);
  return Conn(fd);
}

socket_t listen_unix(const std::string& path, int backlog) {
#if defined(_WIN32)
  (void)path;
  (void)backlog;
  throw Error(Status::InvalidArg,
              "unix sockets not available on Windows; use --tcp");
#else
  net_global_init();
  ::unlink(path.c_str());
  socket_t fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_UNIX)");

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    close_socket(fd);
    throw Error(Status::InvalidArg, "unix path too long");
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    const int e = errno;
    close_socket(fd);
    throw Error(Status::IoError,
                std::string("bind(") + path + "): " + std::strerror(e));
  }
  if (::listen(fd, backlog) < 0) {
    const int e = errno;
    close_socket(fd);
    ::unlink(path.c_str());
    throw Error(Status::IoError, std::string("listen: ") + std::strerror(e));
  }
  return fd;
#endif
}

socket_t listen_tcp(uint16_t port, int backlog) {
  net_global_init();
  socket_t fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd == kInvalidSocket) throw_sys("socket(AF_INET)");

  int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes),
               sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    const int e = last_socket_errno();
    close_socket(fd);
    throw Error(Status::IoError,
                std::string("bind_tcp: ") + socket_error_string(e));
  }
  if (::listen(fd, backlog) != 0) {
    const int e = last_socket_errno();
    close_socket(fd);
    throw Error(Status::IoError,
                std::string("listen: ") + socket_error_string(e));
  }
  return fd;
}

Conn accept_conn(socket_t listen_fd) {
  socket_t fd = ::accept(listen_fd, nullptr, nullptr);
  if (fd == kInvalidSocket) throw_sys("accept");
  set_tcp_nodelay(fd);
  return Conn(fd);
}

void set_tcp_nodelay(socket_t fd) {
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
               sizeof(one));
}

bool wait_readable(socket_t fd, int timeout_ms) {
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(fd, &rfds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
#if defined(_WIN32)
  const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
  const int ready = ::select(static_cast<int>(fd) + 1, &rfds, nullptr, nullptr, &tv);
#endif
  return ready > 0;
}

}  // namespace iodirect

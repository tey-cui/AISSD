#include "net.hpp"

#include "iodirect/error.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace iodirect {
namespace {

[[noreturn]] void throw_sys(const char* ctx) {
  throw Error(Status::IoError, std::string(ctx) + ": " + std::strerror(errno));
}

}  // namespace

Conn::Conn(int fd) : fd_(fd) {}

Conn::Conn(Conn&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }

Conn& Conn::operator=(Conn&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = other.fd_;
    other.fd_ = -1;
  }
  return *this;
}

Conn::~Conn() { close(); }

void Conn::close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

void Conn::send_all(const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  size_t sent = 0;
  while (sent < n) {
    ssize_t r = ::send(fd_, p + sent, n - sent, MSG_NOSIGNAL);
    if (r < 0) {
      if (errno == EINTR) continue;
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
    ssize_t r = ::recv(fd_, p + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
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
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_UNIX)");

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    ::close(fd);
    throw Error(Status::InvalidArg, "unix path too long");
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    int e = errno;
    ::close(fd);
    throw Error(Status::IoError,
                std::string("connect(") + path + "): " + std::strerror(e));
  }
  return Conn(fd);
}

Conn connect_tcp(const std::string& host, uint16_t port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_INET)");

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
    ::close(fd);
    throw Error(Status::InvalidArg, "bad host address: " + host);
  }

  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    int e = errno;
    ::close(fd);
    throw Error(Status::IoError,
                std::string("connect_tcp: ") + std::strerror(e));
  }
  set_tcp_nodelay(fd);
  return Conn(fd);
}

int listen_unix(const std::string& path, int backlog) {
  ::unlink(path.c_str());
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_UNIX)");

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    ::close(fd);
    throw Error(Status::InvalidArg, "unix path too long");
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    int e = errno;
    ::close(fd);
    throw Error(Status::IoError,
                std::string("bind(") + path + "): " + std::strerror(e));
  }
  if (::listen(fd, backlog) < 0) {
    int e = errno;
    ::close(fd);
    ::unlink(path.c_str());
    throw Error(Status::IoError, std::string("listen: ") + std::strerror(e));
  }
  return fd;
}

int listen_tcp(uint16_t port, int backlog) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) throw_sys("socket(AF_INET)");

  int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    int e = errno;
    ::close(fd);
    throw Error(Status::IoError, std::string("bind_tcp: ") + std::strerror(e));
  }
  if (::listen(fd, backlog) < 0) {
    int e = errno;
    ::close(fd);
    throw Error(Status::IoError, std::string("listen: ") + std::strerror(e));
  }
  return fd;
}

Conn accept_conn(int listen_fd) {
  int fd = ::accept(listen_fd, nullptr, nullptr);
  if (fd < 0) throw_sys("accept");
  set_tcp_nodelay(fd);
  return Conn(fd);
}

void set_tcp_nodelay(int fd) {
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

}  // namespace iodirect

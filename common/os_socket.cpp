#include "os_socket.hpp"

#include <mutex>
#include <string>

#if !defined(_WIN32)
#include <cerrno>
#include <cstring>
#include <unistd.h>
#endif

namespace iodirect {
namespace {

#if defined(_WIN32)
std::once_flag g_wsa_once;
bool g_wsa_ok = false;
#endif

}  // namespace

void net_global_init() {
#if defined(_WIN32)
  std::call_once(g_wsa_once, [] {
    WSADATA wsa{};
    g_wsa_ok = (::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
  });
#endif
}

void net_global_shutdown() {
#if defined(_WIN32)
  if (g_wsa_ok) {
    ::WSACleanup();
    g_wsa_ok = false;
  }
#endif
}

bool has_unix_sockets() {
#if defined(_WIN32)
  return false;
#else
  return true;
#endif
}

void close_socket(socket_t fd) {
  if (fd == kInvalidSocket) return;
#if defined(_WIN32)
  ::closesocket(fd);
#else
  ::close(fd);
#endif
}

int last_socket_errno() {
#if defined(_WIN32)
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

std::string socket_error_string(int err) {
#if defined(_WIN32)
  return "WSA error " + std::to_string(err);
#else
  return std::strerror(err);
#endif
}

}  // namespace iodirect

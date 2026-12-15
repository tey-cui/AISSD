#pragma once

// Thin OS socket typedefs for portable TCP (and Unix sockets on POSIX).

#include <cstdint>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#endif

namespace iodirect {

#if defined(_WIN32)
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
#endif

// Call once before any socket API (no-op on POSIX).
void net_global_init();
void net_global_shutdown();

bool has_unix_sockets();
void close_socket(socket_t fd);
int last_socket_errno();
std::string socket_error_string(int err);

}  // namespace iodirect

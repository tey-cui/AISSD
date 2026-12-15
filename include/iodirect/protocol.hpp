#pragma once

// Shared WQE-like wire protocol for IO Direct (client ↔ server).
// Inspired by NVIDIA scada-client swap contract (Apache-2.0) and Tutti's
// batched submit shape — original framing and types for this prototype.

#include <cstdint>
#include <cstring>
#include <string>

namespace iodirect {

inline constexpr char kProtocolId[] = "iodirect-swap:v0";
inline constexpr uint32_t kProtocolVersion = 1;
inline constexpr uint32_t kMagic = 0x52444f49u; // 'IODR' little-endian

enum class Op : uint32_t {
  Handshake = 0,
  Alloc = 1,
  Free = 2,
  Get = 3,
  Put = 4,
  Ping = 5,
  // v1: Tutti-like batched host hand-off (multiple transfers, one RPC)
  GetBatch = 6,
  PutBatch = 7,
};

enum class Status : uint32_t {
  Pending = 0,
  Ok = 1,
  OutOfSpace = 2,
  InvalidArg = 3,
  NotFound = 4,
  IoError = 5,
  ProtocolError = 6,
};

#pragma pack(push, 1)
struct MessageHeader {
  uint32_t magic = kMagic;
  uint32_t version = kProtocolVersion;
  uint32_t op = 0;
  uint32_t status = static_cast<uint32_t>(Status::Pending);
  uint64_t request_id = 0;
  uint64_t payload_len = 0;
};

struct HandshakePayload {
  char protocol_id[32]{};
  uint32_t client_version = kProtocolVersion;
  uint32_t reserved = 0;
};

struct AllocRequest {
  uint64_t n_elems = 0;
  uint32_t elem_size = 0;
  uint32_t reserved = 0;
};

struct AllocResponse {
  uint64_t slab_id = 0;
  uint64_t capacity_bytes = 0;
};

struct FreeRequest {
  uint64_t slab_id = 0;
};

struct TransferRequest {
  uint64_t slab_id = 0;
  uint64_t offset_elems = 0;
  uint64_t n_elems = 0;
  uint32_t elem_size = 0;
  uint32_t reserved = 0;
};

struct PingPayload {
  uint64_t client_ns = 0;
  uint64_t server_ns = 0;
};

struct BatchHeader {
  uint32_t count = 0;
  uint32_t reserved = 0;
};
#pragma pack(pop)

inline constexpr uint32_t kMaxBatchOps = 64;

static_assert(sizeof(MessageHeader) == 32, "MessageHeader size");
static_assert(sizeof(HandshakePayload) == 40, "HandshakePayload size");
static_assert(sizeof(AllocRequest) == 16, "AllocRequest size");
static_assert(sizeof(AllocResponse) == 16, "AllocResponse size");
static_assert(sizeof(TransferRequest) == 32, "TransferRequest size");

inline const char* op_name(Op op) {
  switch (op) {
    case Op::Handshake:
      return "handshake";
    case Op::Alloc:
      return "alloc";
    case Op::Free:
      return "free";
    case Op::Get:
      return "get";
    case Op::Put:
      return "put";
    case Op::Ping:
      return "ping";
    case Op::GetBatch:
      return "get_batch";
    case Op::PutBatch:
      return "put_batch";
    default:
      return "unknown";
  }
}

inline const char* status_name(Status s) {
  switch (s) {
    case Status::Pending:
      return "pending";
    case Status::Ok:
      return "ok";
    case Status::OutOfSpace:
      return "out_of_space";
    case Status::InvalidArg:
      return "invalid_arg";
    case Status::NotFound:
      return "not_found";
    case Status::IoError:
      return "io_error";
    case Status::ProtocolError:
      return "protocol_error";
    default:
      return "unknown";
  }
}

inline HandshakePayload make_handshake() {
  HandshakePayload p{};
  std::strncpy(p.protocol_id, kProtocolId, sizeof(p.protocol_id) - 1);
  p.client_version = kProtocolVersion;
  return p;
}

inline bool handshake_ok(const HandshakePayload& p) {
  return std::strncmp(p.protocol_id, kProtocolId, sizeof(p.protocol_id)) == 0 &&
         p.client_version == kProtocolVersion;
}

}  // namespace iodirect

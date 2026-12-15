#include "session.hpp"

#include "iodirect/error.hpp"
#include "time.hpp"

#include <cstring>
#include <iostream>
#include <vector>

namespace iodirect {
namespace {

Status handle_handshake(const std::vector<uint8_t>& payload,
                        HandshakePayload& reply) {
  if (payload.size() < sizeof(HandshakePayload)) return Status::InvalidArg;
  HandshakePayload req{};
  std::memcpy(&req, payload.data(), sizeof(req));
  if (!handshake_ok(req)) return Status::ProtocolError;
  reply = make_handshake();
  return Status::Ok;
}

}  // namespace

void serve_session(Conn conn, SlabStore& store) {
  std::vector<uint8_t> payload;
  std::vector<uint8_t> reply_buf;

  while (true) {
    MessageHeader req;
    try {
      req = conn.recv_msg(payload);
    } catch (const Error&) {
      break;
    }

    const Op op = static_cast<Op>(req.op);
    Status st = Status::Ok;
    reply_buf.clear();

    switch (op) {
      case Op::Handshake: {
        HandshakePayload hs{};
        st = handle_handshake(payload, hs);
        if (st == Status::Ok) {
          reply_buf.resize(sizeof(hs));
          std::memcpy(reply_buf.data(), &hs, sizeof(hs));
        }
        break;
      }
      case Op::Alloc: {
        if (payload.size() < sizeof(AllocRequest)) {
          st = Status::InvalidArg;
          break;
        }
        AllocRequest ar{};
        std::memcpy(&ar, payload.data(), sizeof(ar));
        const uint64_t id = store.alloc(ar.n_elems, ar.elem_size);
        if (id == 0) {
          st = Status::OutOfSpace;
          break;
        }
        AllocResponse resp{};
        resp.slab_id = id;
        resp.capacity_bytes =
            ar.n_elems * static_cast<uint64_t>(ar.elem_size);
        reply_buf.resize(sizeof(resp));
        std::memcpy(reply_buf.data(), &resp, sizeof(resp));
        break;
      }
      case Op::Free: {
        if (payload.size() < sizeof(FreeRequest)) {
          st = Status::InvalidArg;
          break;
        }
        FreeRequest fr{};
        std::memcpy(&fr, payload.data(), sizeof(fr));
        st = store.free(fr.slab_id) ? Status::Ok : Status::NotFound;
        break;
      }
      case Op::Get: {
        if (payload.size() < sizeof(TransferRequest)) {
          st = Status::InvalidArg;
          break;
        }
        TransferRequest tr{};
        std::memcpy(&tr, payload.data(), sizeof(tr));
        const uint64_t nbytes =
            tr.n_elems * static_cast<uint64_t>(tr.elem_size);
        reply_buf.resize(static_cast<size_t>(nbytes));
        if (!store.read(tr.slab_id, tr.offset_elems, tr.n_elems, tr.elem_size,
                        reply_buf.data())) {
          reply_buf.clear();
          st = Status::NotFound;
        }
        break;
      }
      case Op::Put: {
        if (payload.size() < sizeof(TransferRequest)) {
          st = Status::InvalidArg;
          break;
        }
        TransferRequest tr{};
        std::memcpy(&tr, payload.data(), sizeof(tr));
        const size_t meta = sizeof(TransferRequest);
        const uint64_t nbytes =
            tr.n_elems * static_cast<uint64_t>(tr.elem_size);
        if (payload.size() < meta + nbytes) {
          st = Status::InvalidArg;
          break;
        }
        if (!store.write(tr.slab_id, tr.offset_elems, tr.n_elems, tr.elem_size,
                         payload.data() + meta)) {
          st = Status::NotFound;
        }
        break;
      }
      case Op::Ping: {
        PingPayload ping{};
        if (payload.size() >= sizeof(PingPayload)) {
          std::memcpy(&ping, payload.data(), sizeof(ping));
        }
        ping.server_ns = mono_ns();
        reply_buf.resize(sizeof(ping));
        std::memcpy(reply_buf.data(), &ping, sizeof(ping));
        break;
      }
      default:
        st = Status::InvalidArg;
        break;
    }

    try {
      conn.send_msg(op, st, req.request_id, reply_buf.data(), reply_buf.size());
    } catch (const Error&) {
      break;
    }
  }
}

}  // namespace iodirect

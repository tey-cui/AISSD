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
      case Op::GetBatch: {
        if (payload.size() < sizeof(BatchHeader)) {
          st = Status::InvalidArg;
          break;
        }
        BatchHeader bh{};
        std::memcpy(&bh, payload.data(), sizeof(bh));
        if (bh.count == 0 || bh.count > kMaxBatchOps) {
          st = Status::InvalidArg;
          break;
        }
        const size_t meta_bytes =
            sizeof(BatchHeader) + bh.count * sizeof(TransferRequest);
        if (payload.size() < meta_bytes) {
          st = Status::InvalidArg;
          break;
        }
        size_t total = 0;
        std::vector<TransferRequest> reqs(bh.count);
        for (uint32_t i = 0; i < bh.count; ++i) {
          std::memcpy(&reqs[i],
                      payload.data() + sizeof(BatchHeader) +
                          i * sizeof(TransferRequest),
                      sizeof(TransferRequest));
          total += static_cast<size_t>(reqs[i].n_elems *
                                       static_cast<uint64_t>(reqs[i].elem_size));
        }
        reply_buf.resize(total);
        size_t off = 0;
        for (uint32_t i = 0; i < bh.count; ++i) {
          const auto& tr = reqs[i];
          const size_t nbytes = static_cast<size_t>(
              tr.n_elems * static_cast<uint64_t>(tr.elem_size));
          if (!store.read(tr.slab_id, tr.offset_elems, tr.n_elems, tr.elem_size,
                          reply_buf.data() + off)) {
            reply_buf.clear();
            st = Status::NotFound;
            break;
          }
          off += nbytes;
        }
        break;
      }
      case Op::PutBatch: {
        if (payload.size() < sizeof(BatchHeader)) {
          st = Status::InvalidArg;
          break;
        }
        BatchHeader bh{};
        std::memcpy(&bh, payload.data(), sizeof(bh));
        if (bh.count == 0 || bh.count > kMaxBatchOps) {
          st = Status::InvalidArg;
          break;
        }
        size_t cursor =
            sizeof(BatchHeader) + bh.count * sizeof(TransferRequest);
        if (payload.size() < cursor) {
          st = Status::InvalidArg;
          break;
        }
        for (uint32_t i = 0; i < bh.count; ++i) {
          TransferRequest tr{};
          std::memcpy(&tr,
                      payload.data() + sizeof(BatchHeader) +
                          i * sizeof(TransferRequest),
                      sizeof(tr));
          const size_t nbytes = static_cast<size_t>(
              tr.n_elems * static_cast<uint64_t>(tr.elem_size));
          if (payload.size() < cursor + nbytes) {
            st = Status::InvalidArg;
            break;
          }
          if (!store.write(tr.slab_id, tr.offset_elems, tr.n_elems, tr.elem_size,
                           payload.data() + cursor)) {
            st = Status::NotFound;
            break;
          }
          cursor += nbytes;
        }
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

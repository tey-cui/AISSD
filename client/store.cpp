#include "iodirect/store.hpp"

#include "iodirect/error.hpp"
#include "net.hpp"
#include "time.hpp"

#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace iodirect {

struct Store::Impl {
  Conn conn;
  uint64_t next_req = 1;
  std::mutex mu;

  MessageHeader rpc(Op op, const void* req_payload, size_t req_len,
                    std::vector<uint8_t>& resp_payload) {
    std::lock_guard<std::mutex> lock(mu);
    const uint64_t rid = next_req++;
    conn.send_msg(op, Status::Pending, rid, req_payload, req_len);
    MessageHeader h = conn.recv_msg(resp_payload);
    if (h.request_id != rid) {
      throw Error(Status::ProtocolError, "request_id mismatch");
    }
    if (static_cast<Op>(h.op) != op) {
      throw Error(Status::ProtocolError, "op mismatch in response");
    }
    return h;
  }
};

Store::Store(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Store::~Store() = default;

Store::Store(Store&&) noexcept = default;
Store& Store::operator=(Store&&) noexcept = default;

Store Store::connect_unix(const std::string& path) {
  auto impl = std::make_unique<Impl>();
  impl->conn = iodirect::connect_unix(path);

  HandshakePayload hs = make_handshake();
  std::vector<uint8_t> resp;
  MessageHeader h =
      impl->rpc(Op::Handshake, &hs, sizeof(hs), resp);
  throw_if_bad(static_cast<Status>(h.status), "handshake");
  if (resp.size() < sizeof(HandshakePayload)) {
    throw Error(Status::ProtocolError, "handshake reply truncated");
  }
  HandshakePayload reply{};
  std::memcpy(&reply, resp.data(), sizeof(reply));
  if (!handshake_ok(reply)) {
    throw Error(Status::ProtocolError, "server protocol id mismatch");
  }
  return Store(std::move(impl));
}

Store Store::connect_tcp(const std::string& host, uint16_t port) {
  auto impl = std::make_unique<Impl>();
  impl->conn = iodirect::connect_tcp(host, port);

  HandshakePayload hs = make_handshake();
  std::vector<uint8_t> resp;
  MessageHeader h =
      impl->rpc(Op::Handshake, &hs, sizeof(hs), resp);
  throw_if_bad(static_cast<Status>(h.status), "handshake");
  if (resp.size() < sizeof(HandshakePayload)) {
    throw Error(Status::ProtocolError, "handshake reply truncated");
  }
  HandshakePayload reply{};
  std::memcpy(&reply, resp.data(), sizeof(reply));
  if (!handshake_ok(reply)) {
    throw Error(Status::ProtocolError, "server protocol id mismatch");
  }
  return Store(std::move(impl));
}

bool Store::connected() const { return impl_ && impl_->conn.valid(); }

SlabHandle Store::alloc(uint64_t n_elems, uint32_t elem_size) {
  AllocRequest ar{};
  ar.n_elems = n_elems;
  ar.elem_size = elem_size;
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::Alloc, &ar, sizeof(ar), resp);
  throw_if_bad(static_cast<Status>(h.status), "alloc");
  if (resp.size() < sizeof(AllocResponse)) {
    throw Error(Status::ProtocolError, "alloc reply truncated");
  }
  AllocResponse ars{};
  std::memcpy(&ars, resp.data(), sizeof(ars));
  SlabHandle slab;
  slab.slab_id = ars.slab_id;
  slab.n_elems = n_elems;
  slab.elem_size = elem_size;
  return slab;
}

void Store::free(const SlabHandle& slab) {
  FreeRequest fr{};
  fr.slab_id = slab.slab_id;
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::Free, &fr, sizeof(fr), resp);
  throw_if_bad(static_cast<Status>(h.status), "free");
}

void Store::get(const SlabHandle& slab, uint64_t offset_elems, uint64_t n_elems,
                void* out) {
  TransferRequest tr{};
  tr.slab_id = slab.slab_id;
  tr.offset_elems = offset_elems;
  tr.n_elems = n_elems;
  tr.elem_size = slab.elem_size;
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::Get, &tr, sizeof(tr), resp);
  throw_if_bad(static_cast<Status>(h.status), "get");
  const size_t expect =
      static_cast<size_t>(n_elems * static_cast<uint64_t>(slab.elem_size));
  if (resp.size() != expect) {
    throw Error(Status::ProtocolError, "get payload size mismatch");
  }
  std::memcpy(out, resp.data(), expect);
}

void Store::put(const SlabHandle& slab, uint64_t offset_elems, uint64_t n_elems,
                const void* in) {
  TransferRequest tr{};
  tr.slab_id = slab.slab_id;
  tr.offset_elems = offset_elems;
  tr.n_elems = n_elems;
  tr.elem_size = slab.elem_size;
  const size_t data_bytes =
      static_cast<size_t>(n_elems * static_cast<uint64_t>(slab.elem_size));
  std::vector<uint8_t> req(sizeof(tr) + data_bytes);
  std::memcpy(req.data(), &tr, sizeof(tr));
  std::memcpy(req.data() + sizeof(tr), in, data_bytes);
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::Put, req.data(), req.size(), resp);
  throw_if_bad(static_cast<Status>(h.status), "put");
}

void Store::get_batch(const Transfer* transfers, size_t count,
                      void* out_concat) {
  if (count == 0 || count > kMaxBatchOps) {
    throw Error(Status::InvalidArg, "get_batch count");
  }
  std::vector<uint8_t> req(sizeof(BatchHeader) + count * sizeof(TransferRequest));
  BatchHeader bh{};
  bh.count = static_cast<uint32_t>(count);
  std::memcpy(req.data(), &bh, sizeof(bh));
  size_t expect = 0;
  for (size_t i = 0; i < count; ++i) {
    TransferRequest tr{};
    tr.slab_id = transfers[i].slab.slab_id;
    tr.offset_elems = transfers[i].offset_elems;
    tr.n_elems = transfers[i].n_elems;
    tr.elem_size = transfers[i].slab.elem_size;
    std::memcpy(req.data() + sizeof(BatchHeader) + i * sizeof(TransferRequest),
                &tr, sizeof(tr));
    expect += static_cast<size_t>(tr.n_elems * static_cast<uint64_t>(tr.elem_size));
  }
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::GetBatch, req.data(), req.size(), resp);
  throw_if_bad(static_cast<Status>(h.status), "get_batch");
  if (resp.size() != expect) {
    throw Error(Status::ProtocolError, "get_batch payload size mismatch");
  }
  std::memcpy(out_concat, resp.data(), expect);
}

void Store::put_batch(const Transfer* transfers, size_t count,
                      const void* in_concat) {
  if (count == 0 || count > kMaxBatchOps) {
    throw Error(Status::InvalidArg, "put_batch count");
  }
  size_t data_bytes = 0;
  for (size_t i = 0; i < count; ++i) {
    data_bytes += static_cast<size_t>(
        transfers[i].n_elems *
        static_cast<uint64_t>(transfers[i].slab.elem_size));
  }
  std::vector<uint8_t> req(sizeof(BatchHeader) +
                           count * sizeof(TransferRequest) + data_bytes);
  BatchHeader bh{};
  bh.count = static_cast<uint32_t>(count);
  std::memcpy(req.data(), &bh, sizeof(bh));
  const auto* src = static_cast<const uint8_t*>(in_concat);
  size_t cursor = sizeof(BatchHeader) + count * sizeof(TransferRequest);
  for (size_t i = 0; i < count; ++i) {
    TransferRequest tr{};
    tr.slab_id = transfers[i].slab.slab_id;
    tr.offset_elems = transfers[i].offset_elems;
    tr.n_elems = transfers[i].n_elems;
    tr.elem_size = transfers[i].slab.elem_size;
    std::memcpy(req.data() + sizeof(BatchHeader) + i * sizeof(TransferRequest),
                &tr, sizeof(tr));
    const size_t nbytes = static_cast<size_t>(
        tr.n_elems * static_cast<uint64_t>(tr.elem_size));
    std::memcpy(req.data() + cursor, src, nbytes);
    src += nbytes;
    cursor += nbytes;
  }
  std::vector<uint8_t> resp;
  MessageHeader h = impl_->rpc(Op::PutBatch, req.data(), req.size(), resp);
  throw_if_bad(static_cast<Status>(h.status), "put_batch");
}

std::pair<uint64_t, uint64_t> Store::ping() {
  PingPayload ping{};
  ping.client_ns = mono_ns();
  std::vector<uint8_t> resp;
  const uint64_t t0 = mono_ns();
  MessageHeader h = impl_->rpc(Op::Ping, &ping, sizeof(ping), resp);
  const uint64_t t1 = mono_ns();
  throw_if_bad(static_cast<Status>(h.status), "ping");
  uint64_t server_hint = 0;
  if (resp.size() >= sizeof(PingPayload)) {
    PingPayload reply{};
    std::memcpy(&reply, resp.data(), sizeof(reply));
    if (reply.server_ns >= reply.client_ns) {
      server_hint = reply.server_ns - reply.client_ns;
    }
  }
  return {t1 - t0, server_hint};
}

}  // namespace iodirect

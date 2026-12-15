#include "iodirect/engine/kv_connector.hpp"

#include "iodirect/protocol.hpp"
#include "time.hpp"

#include <algorithm>
#include <sstream>

namespace iodirect {
namespace engine {

KvIoConnector::KvIoConnector(const ModelConfig& cfg) : cfg_(cfg) {
  block_bytes_ = block_bytes(cfg_);
  rt_ = iodirect::gpu_sim::GpuIoRuntime::create_local(
      /*max_bytes=*/static_cast<uint64_t>(cfg_.max_blocks) * block_bytes_ +
          (16ull << 20),
      /*queue_depth=*/256);
  // One slab element = one KV page/block; physical block id == slab index.
  slab_ = rt_->local_backend()->alloc(cfg_.max_blocks, block_bytes_);
  rt_->start();  // no-op under LocalSlab inline_drain
}

void KvIoConnector::store_kv_blocks(BlockPool& pool,
                                    const std::vector<uint32_t>& block_ids,
                                    std::vector<TimelineEvent>* timeline) {
  if (block_ids.empty()) return;
  const uint64_t t0 = mono_ns();

  std::vector<iodirect::gpu_sim::Sqe> batch;
  batch.reserve(block_ids.size());
  for (uint32_t bid : block_ids) {
    iodirect::gpu_sim::Sqe sqe{};
    sqe.opcode = static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Put);
    sqe.slab_id = slab_.slab_id;
    sqe.offset_elems = bid;
    sqe.n_elems = 1;
    sqe.elem_size = block_bytes_;
    sqe.buf_iova = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(pool.data(bid)));
    batch.push_back(sqe);
  }

  size_t off = 0;
  while (off < batch.size()) {
    const size_t n =
        std::min(batch.size() - off, static_cast<size_t>(kMaxBatchOps));
    rt_->device_submit(batch.data() + off, n);
    rt_->wait_cq(static_cast<uint32_t>(n));
    off += n;
  }

  const uint64_t bytes =
      static_cast<uint64_t>(block_ids.size()) * block_bytes_;
  bytes_stored_ += bytes;
  io_ops_ += 1;
  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::IoStore;
    ev.t_ns = mono_ns() - t0;
    std::ostringstream oss;
    oss << "store " << block_ids.size() << " blocks (" << bytes
        << " B) via gpu_sim LocalSlab sq_submit/wait_cq";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
}

void KvIoConnector::load_kv_blocks(BlockPool& pool,
                                   const std::vector<uint32_t>& block_ids,
                                   std::vector<TimelineEvent>* timeline) {
  if (block_ids.empty()) return;
  const uint64_t t0 = mono_ns();

  std::vector<iodirect::gpu_sim::Sqe> batch;
  batch.reserve(block_ids.size());
  for (uint32_t bid : block_ids) {
    iodirect::gpu_sim::Sqe sqe{};
    sqe.opcode = static_cast<uint32_t>(iodirect::gpu_sim::SqOpcode::Get);
    sqe.slab_id = slab_.slab_id;
    sqe.offset_elems = bid;
    sqe.n_elems = 1;
    sqe.elem_size = block_bytes_;
    sqe.buf_iova = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(pool.data(bid)));
    batch.push_back(sqe);
  }

  size_t off = 0;
  while (off < batch.size()) {
    const size_t n =
        std::min(batch.size() - off, static_cast<size_t>(kMaxBatchOps));
    rt_->device_submit(batch.data() + off, n);
    rt_->wait_cq(static_cast<uint32_t>(n));
    off += n;
  }

  const uint64_t bytes =
      static_cast<uint64_t>(block_ids.size()) * block_bytes_;
  bytes_loaded_ += bytes;
  io_ops_ += 1;
  if (timeline) {
    TimelineEvent ev;
    ev.phase = Phase::IoLoad;
    ev.t_ns = mono_ns() - t0;
    std::ostringstream oss;
    oss << "load " << block_ids.size() << " blocks (" << bytes
        << " B) via gpu_sim LocalSlab sq_submit/wait_cq";
    ev.detail = oss.str();
    timeline->push_back(std::move(ev));
  }
}

}  // namespace engine
}  // namespace iodirect

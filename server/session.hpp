#pragma once

#include "net.hpp"
#include "slab_store.hpp"

namespace iodirect {

// Handles one connected client until disconnect or fatal protocol error.
void serve_session(Conn conn, SlabStore& store);

}  // namespace iodirect

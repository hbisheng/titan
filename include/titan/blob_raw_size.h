#pragma once

#include <cstdint>
#include <limits>

namespace rocksdb {
namespace titandb {

// In-memory hint for a missing raw length, including failed auxiliary reads.
// Zero is a known empty value. Unknown lengths are omitted from the SST
// meta block so a later rewrite can retry them.
constexpr uint64_t kUnknownBlobRawSize = std::numeric_limits<uint64_t>::max();

}  // namespace titandb
}  // namespace rocksdb

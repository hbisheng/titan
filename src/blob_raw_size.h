#pragma once

#include "rocksdb/cache.h"
#include "rocksdb/slice.h"
#include "titan/blob_raw_size.h"

namespace rocksdb {
namespace titandb {

// Block header: one format version byte followed by one compression byte.
// V1 stores plain entries or a single Zstd frame. Each entry contains a
// fixed64 file number, fixed64 offset, and fixed32 raw value length.
constexpr size_t kRawSizeEntryBytes = 2 * sizeof(uint64_t) + sizeof(uint32_t);
std::string EncodeBlobRawSizeBlock(std::string entries);
// An empty result leaves the sizes unknown for backfill.
std::string DecodeBlobRawSizeBlock(Slice block, uint64_t num_entries);

// GC has the original value but writes only a BlobIndex to the
// WAL/memtable. Pass its length to flush through this bounded per-CF cache.
// Keys are encoded BlobIndices with immutable physical addresses, so entries
// need no memtable/snapshot lifetime tracking. Cache misses are backfilled
// during normal flush or compaction; early recovery flush leaves them unknown.
class BlobRawSizeCache {
 public:
  BlobRawSizeCache() : cache(NewLRUCache(8 << 20)) {}
  void Put(const Slice& index, uint64_t size);
  bool Get(const Slice& index, uint64_t* size);
  // Bounded GC-to-flush cache. Eviction only causes a blob read.
  const std::shared_ptr<Cache> cache;
};

}  // namespace titandb
}  // namespace rocksdb

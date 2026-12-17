#pragma once

#include "rocksdb/cache.h"
#include "rocksdb/table_properties.h"
#include "titan/blob_raw_size.h"

namespace rocksdb {
namespace titandb {

// Each entry contains a fixed64 file number, fixed64 offset, and fixed32
// raw value length. The block starts with one byte (kNoCompression or kZSTD)
// followed by the plain entries or a single Zstd frame.
constexpr size_t kRawSizeEntryBytes = 2 * sizeof(uint64_t) + sizeof(uint32_t);
extern const char kBlobRawSizesProperty[];
extern const char kZstdBlobRawSizesProperty[];
std::string EncodeBlobRawSizeBlock(std::string entries);
struct BlobRawSizeEntries {
  std::shared_ptr<const std::string> bytes;
  size_t entry_bytes = 0;

  uint64_t RawSizeAt(size_t index) const;
};
BlobRawSizeEntries DecodeBlobRawSizeBlock(Slice block, uint64_t num_entries);
// Read SSTs written by the property-based implementation.
BlobRawSizeEntries ReadBlobRawSizeEntries(
    const std::shared_ptr<const TableProperties>& table);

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

#pragma once

#include <optional>

#include "blob_format.h"
#include "rocksdb/advanced_cache.h"
#include "titan/options.h"

namespace rocksdb {
namespace titandb {

inline std::optional<uint32_t> ToBlobRawSize(uint64_t size) {
  if (size > UINT32_MAX) return std::nullopt;
  return static_cast<uint32_t>(size);
}

// Stored inline in the blob meta index. The file number is implicit.
// V1: version, fixed32 page count, then (first offset, page position)
// pairs and independently compressed pages of (fixed64 offset, fixed32 size).
constexpr char kRawSizeKey[] = "TitanDB.blob_raw_sizes";
constexpr size_t kRawSizeEntryBytes = 12;
constexpr size_t kMaxRawSizeBytes = 16 << 20;
constexpr size_t kRawSizePageBytes = 1024 * kRawSizeEntryBytes;
std::string EncodeBlobRawSizeBlock(std::string entries);
std::string DecodeBlobRawSizePage(Slice block, uint64_t offset);

// One lookup object per output SST. File numbers are unique within a Titan
// DB. The shared LRU owns encoded strings, never open files. The private
// LRU holds decoded entries and pins only the most recently used file.
class BlobRawSizeLookup {
 public:
  explicit BlobRawSizeLookup(std::shared_ptr<Cache> shared)
      : shared_(std::move(shared)) {}
  ~BlobRawSizeLookup();
  BlobRawSizeLookup(const BlobRawSizeLookup&) = delete;
  BlobRawSizeLookup& operator=(const BlobRawSizeLookup&) = delete;

  std::optional<uint32_t> Get(const TitanDBOptions& options,
                              const BlobIndex& index, Env::IOPriority priority);

 private:
  void Load(const TitanDBOptions& options, const BlobIndex& index,
            Env::IOPriority priority);
  std::shared_ptr<Cache> shared_;
  std::shared_ptr<Cache> local_;
  Cache::Handle* current_ = nullptr;
  uint64_t number_ = 0;
  bool logged_ = false;
};

}  // namespace titandb
}  // namespace rocksdb

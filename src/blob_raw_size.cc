#include "blob_raw_size.h"

#ifdef ZSTD
#include <zstd.h>
#endif

#include "rocksdb/advanced_cache.h"
#include "util.h"
#include "util/coding.h"

namespace rocksdb {
namespace titandb {

const char kBlobRawSizesProperty[] = "TitanDB.blob_raw_sizes";
const char kZstdBlobRawSizesProperty[] = "TitanDB.blob_raw_sizes.zstd";

std::string EncodeBlobRawSizeBlock(std::string entries) {
#if ZSTD_VERSION_NUMBER >= 10300
  std::string compressed(entries.size() + 1, '\0');
  size_t n = ZSTD_compress(compressed.data() + 1, entries.size(),
                           entries.data(), entries.size(), 3);
  if (!ZSTD_isError(n) && n < entries.size()) {
    compressed[0] = kZSTD;
    compressed.resize(n + 1);
    return compressed;
  }
#endif
  entries.insert(entries.begin(), kNoCompression);
  return entries;
}

namespace {
BlobRawSizeEntries DecompressEntries(const Slice& frame, uint64_t num_entries,
                                     size_t stride) {
#if ZSTD_VERSION_NUMBER >= 10300
  auto size = ZSTD_getFrameContentSize(frame.data(), frame.size());
  // Each distinct address comes from at least one SST entry.
  if (size == 0 || size > std::string().max_size() || size % stride != 0 ||
      size / stride > num_entries) {
    return {};
  }
  auto entries = std::make_shared<std::string>(size, '\0');
  size_t n = ZSTD_decompress(entries->data(), entries->size(), frame.data(),
                             frame.size());
  if (n == size) return {std::move(entries), stride};
#endif
  return {};
}
}  // namespace

BlobRawSizeEntries DecodeBlobRawSizeBlock(Slice block, uint64_t num_entries) {
  if (block.empty()) return {};
  const char encoding = block[0];
  block.remove_prefix(1);
  if (encoding == kZSTD) {
    return DecompressEntries(block, num_entries, kRawSizeEntryBytes);
  }
  if (encoding != kNoCompression || block.empty() ||
      block.size() % kRawSizeEntryBytes != 0 ||
      block.size() / kRawSizeEntryBytes > num_entries) {
    return {};
  }
  return {std::make_shared<std::string>(block.data(), block.size()),
          kRawSizeEntryBytes};
}

uint64_t BlobRawSizeEntries::RawSizeAt(size_t index) const {
  const char* size = bytes->data() + index * entry_bytes + 2 * sizeof(uint64_t);
  return entry_bytes == kRawSizeEntryBytes ? DecodeFixed32(size)
                                           : DecodeFixed64(size);
}

BlobRawSizeEntries ReadBlobRawSizeEntries(
    const std::shared_ptr<const TableProperties>& table) {
  struct Format {
    const char* plain;
    const char* zstd;
    size_t entry_bytes;
  };
  static constexpr Format formats[] = {
      {kBlobRawSizesProperty, kZstdBlobRawSizesProperty, kRawSizeEntryBytes},
      // Earlier draft builds used these names for compact and wide entries.
      {"TitanDB.blob_raw_size_map.v3", "TitanDB.blob_raw_size_map.v3.zstd",
       kRawSizeEntryBytes},
      {"TitanDB.blob_raw_size_map.v1", "TitanDB.blob_raw_size_map.v2",
       3 * sizeof(uint64_t)},
  };

  const auto& props = table->user_collected_properties;
  for (const auto& format : formats) {
    auto plain = props.find(format.plain);
    if (plain != props.end()) {
      return {std::shared_ptr<const std::string>(table, &plain->second),
              format.entry_bytes};
    }
    auto it = props.find(format.zstd);
    if (it != props.end()) {
      return DecompressEntries(it->second, table->num_entries,
                               format.entry_bytes);
    }
  }
  return {};
}

void BlobRawSizeCache::Put(const Slice& index, uint64_t size) {
  static const Cache::CacheItemHelper helper(CacheEntryRole::kMisc,
                                             &DeleteCacheValue<uint64_t>);
  cache->Insert(index, new uint64_t(size), &helper, sizeof(uint64_t));
}
bool BlobRawSizeCache::Get(const Slice& index, uint64_t* size) {
  auto* handle = cache->Lookup(index);
  if (!handle) return false;
  *size = *static_cast<uint64_t*>(cache->Value(handle));
  cache->Release(handle);
  return true;
}

}  // namespace titandb
}  // namespace rocksdb

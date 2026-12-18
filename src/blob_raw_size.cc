#include "blob_raw_size.h"

#ifdef ZSTD
#include <zstd.h>
#endif

#include "rocksdb/advanced_cache.h"
#include "util.h"

namespace rocksdb {
namespace titandb {

constexpr char kRawSizeBlockVersion = 1;
constexpr size_t kRawSizeHeaderBytes = 2;

std::string EncodeBlobRawSizeBlock(std::string entries) {
#if ZSTD_VERSION_NUMBER >= 10300
  std::string compressed(entries.size() + kRawSizeHeaderBytes, '\0');
  size_t n = ZSTD_compress(compressed.data() + kRawSizeHeaderBytes,
                           entries.size(), entries.data(), entries.size(), 3);
  if (!ZSTD_isError(n) && n < entries.size()) {
    compressed[0] = kRawSizeBlockVersion;
    compressed[1] = kZSTD;
    compressed.resize(n + kRawSizeHeaderBytes);
    return compressed;
  }
#endif
  entries.insert(entries.begin(), {kRawSizeBlockVersion, kNoCompression});
  return entries;
}

std::string DecodeBlobRawSizeBlock(Slice block, uint64_t num_entries) {
  // A newer entry layout can be skipped and backfilled from the blobs.
  if (block.size() < kRawSizeHeaderBytes || block[0] != kRawSizeBlockVersion)
    return {};
  const char encoding = block[1];
  block.remove_prefix(kRawSizeHeaderBytes);
  // Each address comes from at least one SST entry. Bound the decoded
  // length before allocating memory based on a Zstd frame header.
  auto valid_size = [num_entries](uint64_t size) {
    return size > 0 && size <= std::string().max_size() &&
           size % kRawSizeEntryBytes == 0 &&
           size / kRawSizeEntryBytes <= num_entries;
  };
  if (encoding == kNoCompression && valid_size(block.size()))
    return block.ToString();
#if ZSTD_VERSION_NUMBER >= 10300
  if (encoding == kZSTD) {
    auto size = ZSTD_getFrameContentSize(block.data(), block.size());
    if (!valid_size(size)) return {};
    std::string entries(size, '\0');
    if (ZSTD_decompress(entries.data(), size, block.data(), block.size()) ==
        size)
      return entries;
  }
#endif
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

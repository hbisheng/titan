#include "blob_raw_size.h"

#ifdef ZSTD
#include <zstd.h>
#endif

#include "rocksdb/advanced_cache.h"
#include "util.h"

namespace rocksdb {
namespace titandb {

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

std::string DecodeBlobRawSizeBlock(Slice block, uint64_t num_entries) {
  if (block.empty()) return {};
  const char encoding = block[0];
  block.remove_prefix(1);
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

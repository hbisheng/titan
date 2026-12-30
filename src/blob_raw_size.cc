#include "blob_raw_size.h"

#include <algorithm>

#ifdef ZSTD
#include <zstd.h>
#endif

#include "blob_file_reader.h"
#include "file/filename.h"
#include "table/block_based/block.h"
#include "test_util/sync_point.h"
#include "titan_logging.h"
#include "util.h"
#include "util/crc32c.h"

namespace rocksdb {
namespace titandb {

constexpr char kRawSizeBlockVersion = 1;
constexpr size_t kHeader = 1 + sizeof(uint32_t);
constexpr size_t kDirectoryEntry = sizeof(uint64_t) + sizeof(uint32_t);
constexpr size_t kMaxPages =
    (kMaxRawSizeBytes + kRawSizePageBytes - 1) / kRawSizePageBytes;
constexpr size_t kMaxIndex =
    kHeader + kMaxPages * (kDirectoryEntry + 1) + kMaxRawSizeBytes;

// Interleaved inputs can exceed the decoded cache. Bound the work of a
// miss to one page, even when the whole file has millions of records.
std::string EncodeBlobRawSizeBlock(std::string entries) {
  const uint32_t count =
      (entries.size() + kRawSizePageBytes - 1) / kRawSizePageBytes;
  std::string encoded(kHeader + count * kDirectoryEntry, 0);
  encoded[0] = kRawSizeBlockVersion;
  EncodeFixed32(encoded.data() + 1, count);
  Slice input(entries);
  for (uint32_t i = 0; i < count; ++i) {
    Slice page(input.data(), std::min(input.size(), kRawSizePageBytes));
    input.remove_prefix(page.size());
    char* dir = encoded.data() + kHeader + i * kDirectoryEntry;
    EncodeFixed64(dir, DecodeFixed64(page.data()));
    EncodeFixed32(dir + 8, encoded.size());
#if ZSTD_VERSION_NUMBER >= 10300
    char compressed[kRawSizePageBytes];
    auto n =
        ZSTD_compress(compressed, page.size(), page.data(), page.size(), 3);
    if (!ZSTD_isError(n) && n < page.size()) {
      encoded.push_back(kZSTD);
      encoded.append(compressed, n);
      continue;
    }
#endif
    encoded.push_back(kNoCompression);
    encoded.append(page.data(), page.size());
  }
  return encoded;
}

std::string DecodeBlobRawSizePage(Slice block, uint64_t offset) {
  if (block.size() < kHeader || block.size() > kMaxIndex ||
      block[0] != kRawSizeBlockVersion)
    return {};
  const auto count = DecodeFixed32(block.data() + 1);
  if (!count || count > kMaxPages ||
      kHeader + count * kDirectoryEntry >= block.size())
    return {};
  const char* dir = block.data() + kHeader;
  uint32_t lo = 0, hi = count;
  while (lo + 1 < hi) {
    auto mid = lo + (hi - lo) / 2;
    if (DecodeFixed64(dir + mid * kDirectoryEntry) <= offset)
      lo = mid;
    else
      hi = mid;
  }
  const auto* entry = dir + lo * kDirectoryEntry;
  const size_t pos = DecodeFixed32(entry + 8);
  const size_t end =
      hi < count ? DecodeFixed32(entry + kDirectoryEntry + 8) : block.size();
  if (pos < kHeader + count * kDirectoryEntry || end > block.size() ||
      end <= pos + 1 || end - pos - 1 > kRawSizePageBytes)
    return {};
  Slice payload(block.data() + pos + 1, end - pos - 1);
  std::string page;
  if (block[pos] == kNoCompression) page = payload.ToString();
#if ZSTD_VERSION_NUMBER >= 10300
  if (block[pos] == kZSTD) {
    auto size = ZSTD_getFrameContentSize(payload.data(), payload.size());
    if (!size || size > kRawSizePageBytes) return {};
    page.resize(size);
    if (ZSTD_decompress(page.data(), size, payload.data(), payload.size()) !=
        size)
      return {};
  }
#endif
  if (page.empty() || page.size() % kRawSizeEntryBytes ||
      (hi < count && page.size() != kRawSizePageBytes) ||
      DecodeFixed64(page.data()) != DecodeFixed64(entry))
    return {};
  uint64_t prev = 0;
  for (size_t i = 0; i < page.size(); i += kRawSizeEntryBytes) {
    const auto cur = DecodeFixed64(page.data() + i);
    if (cur <= prev) return {};
    prev = cur;
  }
  if (hi < count && prev >= DecodeFixed64(entry + kDirectoryEntry)) return {};
  return page;
}

namespace {
bool Covers(Slice entries, uint64_t offset) {
  // Empty entries cache misses for legacy files.
  return entries.empty() ||
         (offset >= DecodeFixed64(entries.data()) &&
          offset <= DecodeFixed64(entries.data() + entries.size() -
                                  kRawSizeEntryBytes));
}

constexpr size_t kTrailer = 5;
const Cache::CacheItemHelper kIndexHelper(CacheEntryRole::kMisc,
                                          &DeleteCacheValue<std::string>);

// Avoid opening a blob reader here. In particular, looking up sizes must
// never fetch or initialize a compression dictionary.
Status ReadIndex(const TitanDBOptions& options, uint64_t number,
                 Env::IOPriority priority, std::string* encoded) {
  TEST_SYNC_POINT("BlobRawSizeLookup::ReadIndex");
  IOOptions io;
  io.rate_limiter_priority = priority;
  uint64_t size;
  auto s = options.env->GetFileSystem()->GetFileSize(
      BlobFileName(options.dirname, number), io, &size, nullptr);
  if (!s.ok()) return s;
  if (size < kBlobFooterSize) return Status::Corruption("short blob file");

  std::unique_ptr<RandomAccessFileReader> file;
  Status status = NewBlobFileReader(number, 0, options, EnvOptions(options),
                                    options.env, &file);
  if (!status.ok()) return status;
  FixedSlice<kBlobFooterSize> scratch;
  Slice data;
  status = file->Read(io, size - kBlobFooterSize, kBlobFooterSize, &data,
                      scratch.get(), nullptr);
  if (!status.ok()) return status;
  if (data.size() != kBlobFooterSize)
    return Status::Corruption("short blob footer");
  BlobFileFooter footer;
  status = footer.DecodeFrom(&data);
  if (!status.ok()) return status;
  const auto& handle = footer.meta_index_handle;
  if (handle.IsNull()) return Status::OK();  // Legacy, no dictionary.
  const uint64_t end = size - kBlobFooterSize;
  if (handle.offset() < BlobFileHeader::kV1EncodedLength ||
      handle.offset() > end || end - handle.offset() < kTrailer ||
      handle.size() != end - handle.offset() - kTrailer ||
      handle.size() > kMaxIndex + 4096)
    return Status::Corruption("invalid blob meta index bounds");

  const size_t bytes = handle.size() + kTrailer;
  auto buf = AllocateBlock(bytes, nullptr);
  status = file->Read(io, handle.offset(), bytes, &data, buf.get(), nullptr);
  if (!status.ok()) return status;
  TEST_SYNC_POINT_CALLBACK("BlobRawSizeLookup::ReadMeta", &data);
  if (data.size() != bytes || data[handle.size()] != kNoCompression ||
      DecodeFixed32(data.data() + bytes - 4) !=
          crc32c::Mask(crc32c::Value(data.data(), bytes - 4)))
    return Status::Corruption("invalid blob meta index");
  Block meta(BlockContents(Slice(data.data(), handle.size())),
             kDisableGlobalSequenceNumber);
  std::unique_ptr<InternalIterator> it(meta.NewMetaIterator());
  it->Seek(kRawSizeKey);
  if (it->Valid() && it->key() == kRawSizeKey)
    *encoded = it->value().ToString();
  return it->status();
}

void CacheIndex(Cache* cache, Slice key, std::string value,
                Cache::Handle** handle) {
  auto owned = std::make_unique<std::string>(std::move(value));
  auto s = cache->Insert(key, owned.get(), &kIndexHelper,
                         sizeof(std::string) + owned->capacity(), handle);
  if (s.ok()) owned.release();
}
}  // namespace

BlobRawSizeLookup::~BlobRawSizeLookup() {
  if (current_) local_->Release(current_);
}

void BlobRawSizeLookup::Load(const TitanDBOptions& options,
                             const BlobIndex& index, Env::IOPriority priority) {
  // Keep at most one page per file. Blob offsets in one input file usually
  // advance in key order, even when the merge alternates between files.
  if (!local_) local_ = NewLRUCache(32 << 20, 0);
  if (current_) local_->Release(current_);
  number_ = index.file_number;
  const auto offset = index.blob_handle.offset;
  Slice key(reinterpret_cast<const char*>(&number_), sizeof(number_));
  current_ = local_->Lookup(key);
  if (current_) {
    if (Covers(*static_cast<std::string*>(local_->Value(current_)), offset))
      return;
    local_->Release(current_, true);
    current_ = nullptr;
  }

  std::string decoded;
  auto handle = shared_ ? shared_->Lookup(key) : nullptr;
  if (handle) {
    const auto& encoded = *static_cast<std::string*>(shared_->Value(handle));
    if (!encoded.empty()) decoded = DecodeBlobRawSizePage(encoded, offset);
    shared_->Release(handle);
  } else {
    std::string encoded;
    auto s = ReadIndex(options, number_, priority, &encoded);
    if (s.ok() && !encoded.empty()) {
      decoded = DecodeBlobRawSizePage(encoded, offset);
      if (decoded.empty()) s = Status::Corruption("invalid raw size encoding");
    }
    // A missing index on an immutable legacy file is a stable result.
    // Keep errors local so a later compaction retries the metadata read.
    if (s.ok() && shared_)
      CacheIndex(shared_.get(), key, std::move(encoded), nullptr);
    if (!s.ok() && !s.IsNotFound() && !s.IsPathNotFound() && !logged_) {
      logged_ = true;
      TITAN_LOG_WARN(options.info_log, "Cannot load raw size index: %s",
                     s.ToString().c_str());
    }
  }
  CacheIndex(local_.get(), key, std::move(decoded), &current_);
}

std::optional<uint32_t> BlobRawSizeLookup::Get(const TitanDBOptions& options,
                                               const BlobIndex& index,
                                               Env::IOPriority priority) {
  if (!current_ || number_ != index.file_number ||
      !Covers(*static_cast<std::string*>(local_->Value(current_)),
              index.blob_handle.offset))
    Load(options, index, priority);
  if (!current_) return std::nullopt;
  const auto& entries = *static_cast<std::string*>(local_->Value(current_));
  const auto offset = index.blob_handle.offset;
  size_t lo = 0, hi = entries.size() / kRawSizeEntryBytes;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (DecodeFixed64(entries.data() + mid * kRawSizeEntryBytes) < offset)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo == entries.size() / kRawSizeEntryBytes) return std::nullopt;
  const char* entry = entries.data() + lo * kRawSizeEntryBytes;
  if (DecodeFixed64(entry) != offset) return std::nullopt;
  return DecodeFixed32(entry + sizeof(uint64_t));
}
}  // namespace titandb
}  // namespace rocksdb

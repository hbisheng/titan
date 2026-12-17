#include "raw_size_iterator.h"

#include "blob_format.h"
#include "blob_raw_size.h"
#include "table/format.h"
#include "test_util/sync_point.h"
#include "util/coding.h"

namespace rocksdb {
namespace titandb {
namespace {
using BlobAddress = std::pair<uint64_t, uint64_t>;
BlobAddress Address(const char* entry) {
  return {DecodeFixed64(entry), DecodeFixed64(entry + sizeof(uint64_t))};
}

bool ValidEntries(const BlobRawSizeEntries& entries) {
  if (!entries.bytes) return false;
  const auto& bytes = *entries.bytes;
  const size_t stride = entries.entry_bytes;
  if (bytes.empty() || bytes.size() % stride != 0) return false;
  for (size_t i = stride; i < bytes.size(); i += stride) {
    if (Address(bytes.data() + i) <= Address(bytes.data() + i - stride))
      return false;
  }
  return true;
}

// Look up the current BlobIndex by address. The lookup remains valid across
// subcompaction seeks, filter skips and multiple versions of one key.
class RawSizeIterator final : public InternalIterator {
 public:
  RawSizeIterator(InternalIterator* input, BlobRawSizeEntries entries,
                  const TableReader* reader, Env::IOPriority priority)
      : input_(input),
        raw_size_entries_(std::move(entries)),
        pending_reader_(reader),
        priority_(priority) {}
  bool Valid() const override { return input_->Valid(); }
  Slice key() const override { return input_->key(); }
  Slice value() const override { return input_->value(); }
  Status status() const override { return input_->status(); }
  bool PrepareValue() override { return input_->PrepareValue(); }
  void SetPinnedItersMgr(PinnedIteratorsManager* manager) override {
    input_->SetPinnedItersMgr(manager);
  }
  bool IsKeyPinned() const override { return input_->IsKeyPinned(); }
  bool IsValuePinned() const override { return input_->IsValuePinned(); }
  void SeekToFirst() override { input_->SeekToFirst(); }
  void Seek(const Slice& key) override { input_->Seek(key); }
  void SeekForPrev(const Slice& key) override { input_->SeekForPrev(key); }
  void SeekToLast() override { input_->SeekToLast(); }
  void Prev() override { input_->Prev(); }
  void Next() override { input_->Next(); }
  uint64_t GetTitanBlobRawSize() const override {
    if (!Valid() || key().size() < 8 ||
        ExtractValueType(key()) != kTypeTitanBlobIndex)
      return kUnknownBlobRawSize;
    BlobIndex index;
    // Decode this iterator's current value so the hint always belongs to the
    // exact BlobIndex being forwarded to CompactionIterator.
    Slice value = input_->value();
    if (!index.DecodeFrom(&value).ok()) return kUnknownBlobRawSize;
    if (pending_reader_) LoadBlock();
    if (!raw_size_entries_.bytes) return kUnknownBlobRawSize;
    BlobAddress address{index.file_number, index.blob_handle.offset};
    const auto& entries = *raw_size_entries_.bytes;
    const size_t stride = raw_size_entries_.entry_bytes;
    size_t lo = 0, hi = entries.size() / stride;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (Address(entries.data() + mid * stride) < address)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo == entries.size() / stride ||
        Address(entries.data() + lo * stride) != address)
      return kUnknownBlobRawSize;
    return raw_size_entries_.RawSizeAt(lo);
  }

 private:
  // A compaction may discard every blob in this input. Read the block only
  // on the first retained BlobIndex, and try at most once even on I/O error.
  void LoadBlock() const {
    const auto* reader = pending_reader_;
    pending_reader_ = nullptr;
    ReadOptions ro(Env::IOActivity::kCompaction);
    ro.rate_limiter_priority = priority_;
    ro.fill_cache = false;
    ro.verify_checksums = true;
    BlockContents block;
    if (!reader->ReadTitanBlobRawSizes(ro, &block).ok()) return;
    auto entries = DecodeBlobRawSizeBlock(
        block.data, reader->GetTableProperties()->num_entries);
    if (ValidEntries(entries)) raw_size_entries_ = std::move(entries);
  }

  std::unique_ptr<InternalIterator> input_;
  mutable BlobRawSizeEntries raw_size_entries_;
  mutable const TableReader* pending_reader_;
  Env::IOPriority priority_;
};
}  // namespace

InternalIterator* NewRawSizeIterator(
    InternalIterator* input, std::shared_ptr<const TableProperties> properties,
    const TableReader* reader, Env::IOPriority priority) {
  if (!properties) return input;
  BlobRawSizeEntries entries;
  if (!reader || !reader->HasTitanBlobRawSizes()) {
    reader = nullptr;
    entries = ReadBlobRawSizeEntries(properties);
    if (!ValidEntries(entries)) return input;
  }
  TEST_SYNC_POINT("RawSizeIterator::Created");
  return new RawSizeIterator(input, std::move(entries), reader, priority);
}
}  // namespace titandb
}  // namespace rocksdb

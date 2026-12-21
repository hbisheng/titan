#pragma once

#include <tuple>
#include <vector>

#include "blob_file_set.h"
#include "blob_raw_size.h"
#include "db_impl.h"
#include "rocksdb/listener.h"
#include "rocksdb/table_properties.h"
#include "util/coding.h"

namespace rocksdb {
namespace titandb {

class BlobFileSizeCollectorFactory final
    : public TablePropertiesCollectorFactory {
 public:
  explicit BlobFileSizeCollectorFactory(bool raw_sizes = false)
      : raw_sizes_(raw_sizes) {}
  TablePropertiesCollector* CreateTablePropertiesCollector(
      TablePropertiesCollectorFactory::Context context) override;

  const char* Name() const override { return "BlobFileSizeCollector"; }

 private:
  bool raw_sizes_;
};

class BlobFileSizeCollector final : public TablePropertiesCollector {
 public:
  explicit BlobFileSizeCollector(bool raw_sizes = false)
      : collect_raw_sizes_(raw_sizes) {}
  const static std::string kPropertiesName;

  static bool Encode(const std::map<uint64_t, uint64_t>& blob_files_size,
                     std::string* result);
  static bool Decode(Slice* slice,
                     std::map<uint64_t, uint64_t>* blob_files_size);

  Status AddUserKey(const Slice&, const Slice& value, EntryType type,
                    SequenceNumber, uint64_t) override {
    return AddEntry(value, type, std::nullopt);
  }
  Status AddUserKeyWithTitanBlobRawSize(const Slice&, const Slice& value,
                                        EntryType type, SequenceNumber,
                                        uint64_t, uint64_t raw_size) override {
    return AddEntry(value, type, ToBlobRawSize(raw_size));
  }
  std::string FinishTitanBlobRawSizes() override;
  Status Finish(UserCollectedProperties* properties) override;
  UserCollectedProperties GetReadableProperties() const override {
    return UserCollectedProperties();
  }
  const char* Name() const override { return "BlobFileSizeCollector"; }

 private:
  Status AddEntry(const Slice& value, EntryType type,
                  std::optional<uint32_t> raw_size);

  bool collect_raw_sizes_;
  // Sorted by (file number, offset, raw size).
  std::vector<std::tuple<uint64_t, uint64_t, uint32_t>> raw_sizes_;
  std::map<uint64_t, uint64_t> blob_files_size_;
};

}  // namespace titandb
}  // namespace rocksdb

#include "blob_file_size_collector.h"

#ifdef ZSTD
#include <zstd.h>
#endif

#include "raw_size_iterator.h"
#include "test_util/testharness.h"
#include "util/vector_iterator.h"

namespace rocksdb {
namespace titandb {

class BlobFileSizeCollectorTest : public testing::Test {
 public:
  Env* env_{Env::Default()};
  EnvOptions env_options_;
  TitanDBOptions db_options_;
  TitanCFOptions cf_options_;
  // Derived options.
  ImmutableDBOptions db_ioptions_;
  MutableCFOptions cf_moptions_;
  ImmutableCFOptions cf_ioptions_;
  ImmutableOptions ioptions_;
  std::shared_ptr<const SliceTransform> prefix_extractor_ = nullptr;

  std::unique_ptr<TableFactory> table_factory_;
  std::vector<std::unique_ptr<IntTblPropCollectorFactory>> collectors_;

  std::string tmpdir_;
  std::string file_name_;

  BlobFileSizeCollectorTest()
      : table_factory_(NewBlockBasedTableFactory()),
        tmpdir_(test::TmpDir(env_)),
        file_name_(tmpdir_ + "/TEST") {
    db_options_.dirname = tmpdir_;
    auto blob_file_size_collector_factory =
        std::make_shared<BlobFileSizeCollectorFactory>(true);
    collectors_.emplace_back(new UserKeyTablePropertiesCollectorFactory(
        blob_file_size_collector_factory));
    // Refresh options.
    db_ioptions_ = ImmutableDBOptions(db_options_);
    cf_moptions_ = MutableCFOptions(cf_options_);
    cf_ioptions_ = ImmutableCFOptions(cf_options_);
    ioptions_ = ImmutableOptions(db_ioptions_, cf_ioptions_);
  }

  ~BlobFileSizeCollectorTest() {
    env_->DeleteFile(file_name_);
    env_->DeleteDir(tmpdir_);
  }

  void NewFileWriter(std::unique_ptr<WritableFileWriter>* result) {
    std::unique_ptr<FSWritableFile> writable_file;
    ASSERT_OK(env_->GetFileSystem()->NewWritableFile(
        file_name_, FileOptions(env_options_), &writable_file,
        nullptr /*dbg*/));
    result->reset(new WritableFileWriter(std::move(writable_file), file_name_,
                                         FileOptions(env_options_)));
    ASSERT_TRUE(*result);
  }

  void NewTableBuilder(WritableFileWriter* file,
                       std::unique_ptr<TableBuilder>* result) {
    CompressionOptions compression_opts;
    TableBuilderOptions options(
        ioptions_, cf_moptions_, cf_ioptions_.internal_comparator, &collectors_,
        kNoCompression, compression_opts, 0 /*column_family_id*/,
        kDefaultColumnFamilyName, 0 /*level*/);
    result->reset(table_factory_->NewTableBuilder(options, file));
    ASSERT_TRUE(*result);
  }

  void NewFileReader(std::unique_ptr<RandomAccessFileReader>* result) {
    std::unique_ptr<FSRandomAccessFile> file;
    ASSERT_OK(env_->GetFileSystem()->NewRandomAccessFile(
        file_name_, FileOptions(env_options_), &file, nullptr /*dbg*/));
    result->reset(new RandomAccessFileReader(std::move(file), file_name_,
                                             env_->GetSystemClock().get()));
    ASSERT_TRUE(*result);
  }

  void NewTableReader(std::unique_ptr<RandomAccessFileReader>&& file,
                      std::unique_ptr<TableReader>* result) {
    TableReaderOptions options(ioptions_, prefix_extractor_, env_options_,
                               cf_ioptions_.internal_comparator, 0);
    uint64_t file_size = 0;
    ASSERT_OK(env_->GetFileSize(file->file_name(), &file_size));
    ASSERT_TRUE(file_size > 0);
    ASSERT_OK(table_factory_->NewTableReader(options, std::move(file),
                                             file_size, result));
    ASSERT_TRUE(*result);
  }
};

TEST_F(BlobFileSizeCollectorTest, Basic) {
  std::unique_ptr<WritableFileWriter> wfile;
  NewFileWriter(&wfile);
  std::unique_ptr<TableBuilder> table_builder;
  NewTableBuilder(wfile.get(), &table_builder);

  constexpr uint64_t kFirstFileNumber = 1ULL;
  constexpr uint64_t kSecondFileNumber = 2ULL;
  const int kNumEntries = 100;
  char buf[16];
  for (int i = 0; i < kNumEntries; i++) {
    ParsedInternalKey ikey;
    snprintf(buf, sizeof(buf), "%15d", i);
    ikey.user_key = buf;
    ikey.type = kTypeTitanBlobIndex;
    std::string key;
    AppendInternalKey(&key, ikey);

    BlobIndex index;
    if (i % 2 == 0) {
      index.file_number = kFirstFileNumber;
    } else {
      index.file_number = kSecondFileNumber;
    }
    index.blob_handle.size = 10;
    std::string value;
    index.EncodeTo(&value);

    table_builder->Add(key, value);
  }
  ASSERT_OK(table_builder->status());
  ASSERT_EQ(kNumEntries, table_builder->NumEntries());
  ASSERT_OK(table_builder->Finish());
  ASSERT_OK(wfile->Flush());
  ASSERT_OK(wfile->Sync(true));

  std::unique_ptr<RandomAccessFileReader> rfile;
  NewFileReader(&rfile);
  std::unique_ptr<TableReader> table_reader;
  NewTableReader(std::move(rfile), &table_reader);

  ASSERT_FALSE(table_reader->HasTitanBlobRawSizes());
  auto table_properties = table_reader->GetTableProperties();
  ASSERT_TRUE(table_properties);
  auto iter = table_properties->user_collected_properties.find(
      BlobFileSizeCollector::kPropertiesName);
  ASSERT_TRUE(iter != table_properties->user_collected_properties.end());

  Slice raw_blob_file_size_prop(iter->second);
  std::map<uint64_t, uint64_t> result;
  BlobFileSizeCollector::Decode(&raw_blob_file_size_prop, &result);

  ASSERT_EQ(2, result.size());

  ASSERT_EQ(kNumEntries / 2 * 10, result[kFirstFileNumber]);
  ASSERT_EQ(kNumEntries / 2 * 10, result[kSecondFileNumber]);
}

TEST_F(BlobFileSizeCollectorTest, UnknownSizesDoNotAffectFileAccounting) {
  for (bool all_unknown : {false, true}) {
    BlobFileSizeCollector collector(true);
    const uint64_t lengths[] = {0, kUnknownBlobRawSize, UINT32_MAX,
                                uint64_t{UINT32_MAX} + 1};
    for (uint64_t i = 0; i < 4; ++i) {
      BlobIndex index;
      index.file_number = 1;
      index.blob_handle.offset = i * 10;
      index.blob_handle.size = 10;
      std::string value;
      index.EncodeTo(&value);
      ASSERT_OK(collector.AddUserKeyWithTitanBlobRawSize(
          "key", value, kEntryBlobIndex, 0, 0,
          all_unknown ? kUnknownBlobRawSize : lengths[i]));
    }
    UserCollectedProperties properties;
    auto block = collector.FinishTitanBlobRawSizes();
    ASSERT_OK(collector.Finish(&properties));
    ASSERT_EQ(1, properties.size());
    Slice encoded(properties.at(BlobFileSizeCollector::kPropertiesName));
    std::map<uint64_t, uint64_t> file_sizes;
    ASSERT_TRUE(BlobFileSizeCollector::Decode(&encoded, &file_sizes));
    ASSERT_EQ(40, file_sizes.at(1));
    auto entries = DecodeBlobRawSizeBlock(block, 4);
    if (all_unknown) {
      ASSERT_TRUE(entries.empty());
    } else {
      ASSERT_EQ(40, entries.size());
      ASSERT_EQ(0, DecodeFixed32(entries.data() + 16));
      ASSERT_EQ(20, DecodeFixed64(entries.data() + 28));
      ASSERT_EQ(UINT32_MAX, DecodeFixed32(entries.data() + 36));
    }
  }
}

TEST_F(BlobFileSizeCollectorTest, RawSizeBlock) {
  constexpr uint64_t kNumEntries = 256;
  std::string entries;
  for (uint64_t i = 0; i < kNumEntries; ++i) {
    PutFixed64(&entries, 7);
    PutFixed64(&entries, i * 100);
    PutFixed32(&entries, 4096);
  }
  auto block = EncodeBlobRawSizeBlock(entries);
  ASSERT_EQ(entries, DecodeBlobRawSizeBlock(block, kNumEntries));
  ASSERT_TRUE(DecodeBlobRawSizeBlock(block, kNumEntries - 1).empty());
  ASSERT_EQ(1, block[0]);
#if ZSTD_VERSION_NUMBER >= 10300
  ASSERT_EQ(kZSTD, block[1]);
  ASSERT_LT(block.size(), entries.size());
#else
  ASSERT_EQ(kNoCompression, block[1]);
#endif
  block.pop_back();
  ASSERT_TRUE(DecodeBlobRawSizeBlock(block, kNumEntries).empty());
  const std::string single = "abcdefghijklmnopqrst";
  block = EncodeBlobRawSizeBlock(single);
  ASSERT_EQ(1, block[0]);
  ASSERT_EQ(kNoCompression, block[1]);
  ASSERT_EQ(single, block.substr(2));
  ASSERT_EQ(single, DecodeBlobRawSizeBlock(block, 1));
  ASSERT_TRUE(DecodeBlobRawSizeBlock(block.substr(0, 1), 1).empty());
  block[0] = 2;
  ASSERT_TRUE(DecodeBlobRawSizeBlock(block, 1).empty());
  block[0] = 1;
  block[1] = 42;
  ASSERT_TRUE(DecodeBlobRawSizeBlock(block, 1).empty());
}

TEST_F(BlobFileSizeCollectorTest, AddressMapSeek) {
  InternalKeyComparator comparator(BytewiseComparator());
  std::vector<std::string> keys, values;
  std::vector<uint64_t> expected;
  std::unique_ptr<WritableFileWriter> file;
  NewFileWriter(&file);
  std::unique_ptr<TableBuilder> builder;
  NewTableBuilder(file.get(), &builder);
  for (int i = 0; i < 3000; ++i) {
    bool blob = i % 3 == 0 && (i < 700 || i > 2100);
    for (int seq : {2, 1}) {
      InternalKey key(std::to_string(10000 + i), seq,
                      blob ? kTypeTitanBlobIndex : kTypeValue);
      uint64_t raw_size =
          blob && i % 11 != 0 ? i * 10 + seq : kUnknownBlobRawSize;
      std::string value = "inline";
      if (blob) {
        BlobIndex index;
        index.file_number = 1 + i % 5;
        index.blob_handle.offset = (i / 5) * 100 + seq;
        index.blob_handle.size = 30;
        value.clear();
        index.EncodeTo(&value);
      }
      keys.push_back(key.Encode().ToString());
      values.push_back(value);
      expected.push_back(raw_size);
      builder->AddWithTitanBlobRawSize(key.Encode(), value, raw_size);
    }
  }
  // A duplicate address with an unknown size must preserve the known value.
  InternalKey duplicate("20000", 1, kTypeTitanBlobIndex);
  builder->AddWithTitanBlobRawSize(duplicate.Encode(), values[6],
                                   kUnknownBlobRawSize);
  ASSERT_OK(builder->Finish());
  ASSERT_OK(file->Close());

  std::unique_ptr<RandomAccessFileReader> rfile;
  NewFileReader(&rfile);
  std::unique_ptr<TableReader> reader;
  NewTableReader(std::move(rfile), &reader);
  ASSERT_TRUE(reader->HasTitanBlobRawSizes());
  unsigned destroyed = 0;
  class CountingIterator : public VectorIterator {
   public:
    using VectorIterator::VectorIterator;
    void Next() override {
      ++steps;
      VectorIterator::Next();
    }
    unsigned steps = 0;
  };
  auto* input = new CountingIterator(keys, values, &comparator);
  input->RegisterCleanup(
      [](void* count, void*) { ++*static_cast<unsigned*>(count); }, &destroyed,
      nullptr);
  std::unique_ptr<InternalIterator> iter(
      NewRawSizeIterator(input, *reader, Env::IO_LOW));
  for (size_t i : {0u, 59u, 799u, 2400u, 4223u, 5998u}) {
    input->steps = 0;
    iter->Seek(keys[i]);
    ASSERT_TRUE(iter->Valid());
    ASSERT_EQ(keys[i], iter->key());
    ASSERT_EQ(expected[i], iter->GetTitanBlobRawSize());
    for (size_t j = i + 1; j < std::min(i + 5, keys.size()); ++j) {
      iter->Next();
      ASSERT_EQ(keys[j], iter->key());
      ASSERT_EQ(expected[j], iter->GetTitanBlobRawSize());
    }
    ASSERT_EQ(std::min(size_t(4), keys.size() - i - 1), input->steps);
  }
  input->steps = 0;
  iter->SeekToFirst();
  for (size_t i = 0; i < keys.size(); ++i, iter->Next()) {
    ASSERT_EQ(keys[i], iter->key());
    ASSERT_EQ(expected[i], iter->GetTitanBlobRawSize());
  }
  ASSERT_FALSE(iter->Valid());
  ASSERT_EQ(keys.size(), input->steps);  // No extra walks for map lookup.
  iter.reset();
  ASSERT_EQ(1, destroyed);
}

}  // namespace titandb
}  // namespace rocksdb

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

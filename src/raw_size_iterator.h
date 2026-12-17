#pragma once

#include "rocksdb/table_properties.h"
#include "table/internal_iterator.h"
#include "table/table_reader.h"

namespace rocksdb {
namespace titandb {

// TableCache keeps the reader alive until it releases the returned iterator.
InternalIterator* NewRawSizeIterator(
    InternalIterator* input, std::shared_ptr<const TableProperties> properties,
    const TableReader* reader = nullptr,
    Env::IOPriority priority = Env::IO_TOTAL);

}  // namespace titandb
}  // namespace rocksdb

// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef STORAGE_LEVELDB_TABLE_SEGMENT_FOOTER_H_
#define STORAGE_LEVELDB_TABLE_SEGMENT_FOOTER_H_

#include <string>
#include "leveldb/slice.h"
#include "leveldb/status.h"
#include "table/format.h"

namespace leveldb {

// SegmentFooter encapsulates the fixed information stored at the end
// of every segment in a table file.
class SegmentFooter {
 public:
  SegmentFooter() {}

  // The block handle for the filter block of the segment
  const BlockHandle& filter_handle() const { return filter_handle_; }
  void set_filter_handle(const BlockHandle& h) { filter_handle_ = h; }

  // The block handle for the index block of the segment
  const BlockHandle& index_handle() const { return index_handle_; }
  void set_index_handle(const BlockHandle& h) { index_handle_ = h; }

  // Encode the segment footer into dst.
  void EncodeTo(std::string* dst) const;

  // Decode the segment footer from input.
  Status DecodeFrom(Slice* input);

  // Encoded length of a SegmentFooter. Note that the serialization of a
  // SegmentFooter will always occupy exactly this many bytes. It consists
  // of two block handles and 4 bytes of padding.
  enum {
    kEncodedLength = 2*BlockHandle::kMaxEncodedLength + 4
  };

 private:
  BlockHandle filter_handle_;
  BlockHandle index_handle_;
};

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_TABLE_SEGMENT_FOOTER_H_
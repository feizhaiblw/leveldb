// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "table/segment_footer.h"
#include "util/testharness.h"

namespace leveldb {

class SegmentFooterTest { };

TEST(SegmentFooterTest, EncodeDecode) {
  SegmentFooter footer;

  // Set test values
  BlockHandle filter_handle;
  filter_handle.set_offset(1000);
  filter_handle.set_size(2000);

  BlockHandle index_handle;
  index_handle.set_offset(5000);
  index_handle.set_size(3000);

  footer.set_filter_handle(filter_handle);
  footer.set_index_handle(index_handle);

  // Encode
  std::string encoded;
  footer.EncodeTo(&encoded);

  // Verify encoded size
  ASSERT_EQ(encoded.size(), SegmentFooter::kEncodedLength);

  // Decode
  Slice input(encoded);
  SegmentFooter decoded_footer;
  Status s = decoded_footer.DecodeFrom(&input);
  ASSERT_TRUE(s.ok()) << s.ToString();

  // Verify decoded values
  ASSERT_EQ(decoded_footer.filter_handle().offset(), 1000);
  ASSERT_EQ(decoded_footer.filter_handle().size(), 2000);
  ASSERT_EQ(decoded_footer.index_handle().offset(), 5000);
  ASSERT_EQ(decoded_footer.index_handle().size(), 3000);
}

TEST(SegmentFooterTest, EmptyHandles) {
  SegmentFooter footer;

  // Set valid values (even zero-sized handles are valid)
  BlockHandle filter_handle;
  filter_handle.set_offset(0);
  filter_handle.set_size(0);

  BlockHandle index_handle;
  index_handle.set_offset(0);
  index_handle.set_size(0);

  footer.set_filter_handle(filter_handle);
  footer.set_index_handle(index_handle);

  // Footer should encode/decode correctly
  std::string encoded;
  footer.EncodeTo(&encoded);

  ASSERT_EQ(encoded.size(), SegmentFooter::kEncodedLength);

  Slice input(encoded);
  SegmentFooter decoded_footer;
  Status s = decoded_footer.DecodeFrom(&input);
  ASSERT_TRUE(s.ok()) << s.ToString();
}

}  // namespace leveldb

int main(int argc, char** argv) {
  return leveldb::test::RunAllTests();
}
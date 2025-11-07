// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "table/segment_index.h"
#include "leveldb/comparator.h"
#include "util/testharness.h"

namespace leveldb {

class SegmentIndexTest { };

TEST(SegmentIndexTest, EncodeDecode) {
  SegmentIndex index;

  // 创建测试段条目
  SegmentIndexEntry entry1;
  entry1.segment_id = 0;
  entry1.segment_handle.set_offset(1000);
  entry1.segment_handle.set_size(2000);
  entry1.smallest.DecodeFrom("a001");
  entry1.largest.DecodeFrom("a100");
  entry1.num_entries = 100;

  SegmentIndexEntry entry2;
  entry2.segment_id = 1;
  entry2.segment_handle.set_offset(3000);
  entry2.segment_handle.set_size(1500);
  entry2.smallest.DecodeFrom("b001");
  entry2.largest.DecodeFrom("b050");
  entry2.num_entries = 50;

  index.AddSegment(entry1);
  index.AddSegment(entry2);

  // 编码
  std::string encoded;
  index.EncodeTo(&encoded);

  // 解码
  SegmentIndex decoded_index;
  Status s = decoded_index.DecodeFrom(encoded);
  ASSERT_TRUE(s.ok()) << s.ToString();

  // 验证段数量
  ASSERT_EQ(decoded_index.GetSegmentCount(), 2);

  // 验证第一个段
  const SegmentIndexEntry* decoded_entry1 = &decoded_index.GetAllSegments()[0];
  ASSERT_EQ(decoded_entry1->segment_id, 0);
  ASSERT_EQ(decoded_entry1->segment_handle.offset(), 1000);
  ASSERT_EQ(decoded_entry1->segment_handle.size(), 2000);
  ASSERT_EQ(decoded_entry1->num_entries, 100);

  // 验证第二个段
  const SegmentIndexEntry* decoded_entry2 = &decoded_index.GetAllSegments()[1];
  ASSERT_EQ(decoded_entry2->segment_id, 1);
  ASSERT_EQ(decoded_entry2->segment_handle.offset(), 3000);
  ASSERT_EQ(decoded_entry2->segment_handle.size(), 1500);
  ASSERT_EQ(decoded_entry2->num_entries, 50);
}

TEST(SegmentIndexTest, FindSegment) {
  SegmentIndex index;
  const Comparator* cmp = BytewiseComparator();

  // 创建测试段（按键排序）
  SegmentIndexEntry entry1;
  entry1.segment_id = 0;
  entry1.segment_handle.set_offset(1000);
  entry1.segment_handle.set_size(2000);
  entry1.smallest.DecodeFrom("a001");
  entry1.largest.DecodeFrom("a100");
  entry1.num_entries = 100;

  SegmentIndexEntry entry2;
  entry2.segment_id = 1;
  entry2.segment_handle.set_offset(3000);
  entry2.segment_handle.set_size(1500);
  entry2.smallest.DecodeFrom("b001");
  entry2.largest.DecodeFrom("b050");
  entry2.num_entries = 50;

  SegmentIndexEntry entry3;
  entry3.segment_id = 2;
  entry3.segment_handle.set_offset(4500);
  entry3.segment_handle.set_size(1800);
  entry3.smallest.DecodeFrom("c001");
  entry3.largest.DecodeFrom("c080");
  entry3.num_entries = 80;

  index.AddSegment(entry1);
  index.AddSegment(entry2);
  index.AddSegment(entry3);

  // 测试查找
  const SegmentIndexEntry* found;

  // 在第一个段中的key
  found = index.FindSegment("a050", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 0);

  // 在第二个段中的key
  found = index.FindSegment("b025", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 1);

  // 在第三个段中的key
  found = index.FindSegment("c040", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 2);

  // 段边界key
  found = index.FindSegment("a100", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 0);

  found = index.FindSegment("b001", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 1);

  // 不存在的key
  found = index.FindSegment("a000", cmp);
  ASSERT_TRUE(found == nullptr);

  found = index.FindSegment("c100", cmp);
  ASSERT_TRUE(found == nullptr);

  found = index.FindSegment("d001", cmp);
  ASSERT_TRUE(found == nullptr);
}

TEST(SegmentIndexTest, EmptyIndex) {
  SegmentIndex index;
  const Comparator* cmp = BytewiseComparator();

  // 空索引应该能正常编码解码
  std::string encoded;
  index.EncodeTo(&encoded);

  SegmentIndex decoded_index;
  Status s = decoded_index.DecodeFrom(encoded);
  ASSERT_TRUE(s.ok()) << s.ToString();

  // 查找应该返回nullptr
  const SegmentIndexEntry* found = decoded_index.FindSegment("key", cmp);
  ASSERT_TRUE(found == nullptr);

  ASSERT_EQ(decoded_index.GetSegmentCount(), 0);
}

TEST(SegmentIndexTest, SingleSegment) {
  SegmentIndex index;
  const Comparator* cmp = BytewiseComparator();

  SegmentIndexEntry entry;
  entry.segment_id = 0;
  entry.segment_handle.set_offset(1000);
  entry.segment_handle.set_size(2000);
  entry.smallest.DecodeFrom("a001");
  entry.largest.DecodeFrom("a100");
  entry.num_entries = 100;

  index.AddSegment(entry);

  // 测试查找
  const SegmentIndexEntry* found;

  // 段内的key
  found = index.FindSegment("a050", cmp);
  ASSERT_TRUE(found != nullptr);
  ASSERT_EQ(found->segment_id, 0);

  // 段外的key
  found = index.FindSegment("b001", cmp);
  ASSERT_TRUE(found == nullptr);
}

}  // namespace leveldb

int main(int argc, char** argv) {
  return leveldb::test::RunAllTests();
}
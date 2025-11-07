// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef STORAGE_LEVELDB_TABLE_SEGMENT_INDEX_H_
#define STORAGE_LEVELDB_TABLE_SEGMENT_INDEX_H_

#include <vector>
#include <string>
#include "leveldb/slice.h"
#include "leveldb/status.h"
#include "leveldb/comparator.h"
#include "db/dbformat.h"
#include "table/format.h"

namespace leveldb {

// SegmentIndexEntry represents a single segment in the segment index.
struct SegmentIndexEntry {
  uint32_t segment_id;
  BlockHandle segment_handle;    // 段的起始位置和大小
  InternalKey smallest;         // 段内最小键
  InternalKey largest;          // 段内最大键
  uint64_t num_entries;         // 段内键值对数量

  SegmentIndexEntry() : segment_id(0), num_entries(0) {}

  // 编码和解码
  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(Slice* input);
};

// SegmentIndex manages the index of all segments in a table.
class SegmentIndex {
 public:
  SegmentIndex() {}

  // 查找包含key的段
  // 返回指向段条目的指针，如果找不到则返回nullptr
  const SegmentIndexEntry* FindSegment(const Slice& key,
                                     const Comparator* cmp) const;

  // 添加段
  void AddSegment(const SegmentIndexEntry& entry);

  // 获取所有段
  const std::vector<SegmentIndexEntry>& GetAllSegments() const {
    return segments_;
  }

  // 获取段数量
  size_t GetSegmentCount() const { return segments_.size(); }

  // 编码整个segment index到dst
  void EncodeTo(std::string* dst) const;

  // 从src解码segment index
  Status DecodeFrom(const Slice& src);

  // 调试输出
  std::string DebugString() const;

 private:
  std::vector<SegmentIndexEntry> segments_;
};

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_TABLE_SEGMENT_INDEX_H_
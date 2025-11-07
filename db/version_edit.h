// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef STORAGE_LEVELDB_DB_VERSION_EDIT_H_
#define STORAGE_LEVELDB_DB_VERSION_EDIT_H_

#include <set>
#include <utility>
#include <vector>
#include "db/dbformat.h"

namespace leveldb {

class VersionSet;

// SegmentMetaData represents metadata for a single segment within a file
struct SegmentMetaData {
  uint32_t segment_id;
  uint64_t offset;           // 段在文件中的偏移
  uint64_t size;             // 段的大小（字节）
  InternalKey smallest;      // 段内最小键
  InternalKey largest;       // 段内最大键
  uint64_t num_entries;      // 段内键值对数量

  // Heat statistics for the segment
  uint32_t heat_level;       // Heat level: 0=Cold, 1=Warm, 2=Hot
  uint64_t heat_score;       // Heat score (0-1000)
  uint64_t last_access_time; // Last access timestamp

  // Segment validity for incremental compaction
  bool valid;                // false if segment has been marked invalid (obsolete)

  SegmentMetaData() : segment_id(0), offset(0), size(0), num_entries(0),
                     heat_level(0), heat_score(0), last_access_time(0),
                     valid(true) {}
};

struct FileMetaData {
  int refs;
  int allowed_seeks;          // Seeks allowed until compaction
  uint64_t number;
  uint64_t file_size;         // File size in bytes
  InternalKey smallest;       // Smallest internal key served by table
  InternalKey largest;        // Largest internal key served by table

  // 段信息（所有文件都使用分段格式）
  std::vector<SegmentMetaData> segments;

  FileMetaData() : refs(0), allowed_seeks(1 << 30), file_size(0) { }

  // 计算有效数据比例（用于判断是否需要全量 GC）
  double GetValidDataRatio() const {
    if (segments.empty()) return 1.0;

    uint64_t total_size = 0;
    uint64_t valid_size = 0;
    for (const auto& seg : segments) {
      total_size += seg.size;
      if (seg.valid) {
        valid_size += seg.size;
      }
    }

    return total_size > 0 ? static_cast<double>(valid_size) / total_size : 1.0;
  }

  // 获取有效段数量
  size_t GetValidSegmentCount() const {
    size_t count = 0;
    for (const auto& seg : segments) {
      if (seg.valid) count++;
    }
    return count;
  }
};

class VersionEdit {
 public:
  VersionEdit() { Clear(); }
  ~VersionEdit() { }

  void Clear();

  void SetComparatorName(const Slice& name) {
    has_comparator_ = true;
    comparator_ = name.ToString();
  }
  void SetLogNumber(uint64_t num) {
    has_log_number_ = true;
    log_number_ = num;
  }
  void SetPrevLogNumber(uint64_t num) {
    has_prev_log_number_ = true;
    prev_log_number_ = num;
  }
  void SetNextFile(uint64_t num) {
    has_next_file_number_ = true;
    next_file_number_ = num;
  }
  void SetLastSequence(SequenceNumber seq) {
    has_last_sequence_ = true;
    last_sequence_ = seq;
  }
  void SetCompactPointer(int level, const InternalKey& key) {
    compact_pointers_.push_back(std::make_pair(level, key));
  }

  // Add the specified file at the specified number.
  // REQUIRES: This version has not been saved (see VersionSet::SaveTo)
  // REQUIRES: "smallest" and "largest" are smallest and largest keys in file
  void AddFile(int level, uint64_t file,
               uint64_t file_size,
               const InternalKey& smallest,
               const InternalKey& largest) {
    FileMetaData f;
    f.number = file;
    f.file_size = file_size;
    f.smallest = smallest;
    f.largest = largest;
    new_files_.push_back(std::make_pair(level, f));
  }

  // Add the specified segmented file with segment metadata
  // REQUIRES: This version has not been saved (see VersionSet::SaveTo)
  // REQUIRES: "smallest" and "largest" are smallest and largest keys in file
  void AddFile(int level, uint64_t file,
               uint64_t file_size,
               const InternalKey& smallest,
               const InternalKey& largest,
               const std::vector<SegmentMetaData>& segments) {
    FileMetaData f;
    f.number = file;
    f.file_size = file_size;
    f.smallest = smallest;
    f.largest = largest;
    f.segments = segments;
    new_files_.push_back(std::make_pair(level, f));
  }

  // Delete the specified "file" from the specified "level".
  void DeleteFile(int level, uint64_t file) {
    deleted_files_.insert(std::make_pair(level, file));
  }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(const Slice& src);

  std::string DebugString() const;

 private:
  friend class VersionSet;

  typedef std::set< std::pair<int, uint64_t> > DeletedFileSet;

  std::string comparator_;
  uint64_t log_number_;
  uint64_t prev_log_number_;
  uint64_t next_file_number_;
  SequenceNumber last_sequence_;
  bool has_comparator_;
  bool has_log_number_;
  bool has_prev_log_number_;
  bool has_next_file_number_;
  bool has_last_sequence_;

  std::vector< std::pair<int, InternalKey> > compact_pointers_;
  DeletedFileSet deleted_files_;
  std::vector< std::pair<int, FileMetaData> > new_files_;
};

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_DB_VERSION_EDIT_H_

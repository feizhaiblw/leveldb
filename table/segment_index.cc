// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "table/segment_index.h"

#include <stdio.h>
#include "db/dbformat.h"
#include "util/coding.h"

namespace leveldb {

void SegmentIndexEntry::EncodeTo(std::string* dst) const {
  PutVarint32(dst, segment_id);
  segment_handle.EncodeTo(dst);
  PutLengthPrefixedSlice(dst, smallest.Encode());
  PutLengthPrefixedSlice(dst, largest.Encode());
  PutVarint64(dst, num_entries);
}

Status SegmentIndexEntry::DecodeFrom(Slice* input) {
  uint32_t tmp_segment_id;
  if (!GetVarint32(input, &tmp_segment_id)) {
    return Status::Corruption("bad segment_id");
  }
  segment_id = tmp_segment_id;

  Status s = segment_handle.DecodeFrom(input);
  if (!s.ok()) return s;

  // 解码smallest
  Slice smallest_slice;
  if (!GetLengthPrefixedSlice(input, &smallest_slice)) {
    return Status::Corruption("bad smallest key");
  }
  if (smallest_slice.size() < 8) {
    char buf[100];
    snprintf(buf, sizeof(buf), "smallest key too short: size=%zu (internal key must be >= 8 bytes)", smallest_slice.size());
    return Status::Corruption(buf);
  }
  smallest.DecodeFrom(smallest_slice);

  // 解码largest
  Slice largest_slice;
  if (!GetLengthPrefixedSlice(input, &largest_slice)) {
    return Status::Corruption("bad largest key");
  }
  if (largest_slice.size() < 8) {
    char buf[100];
    snprintf(buf, sizeof(buf), "largest key too short: size=%zu (internal key must be >= 8 bytes)", largest_slice.size());
    return Status::Corruption(buf);
  }
  largest.DecodeFrom(largest_slice);

  uint64_t tmp_num_entries;
  if (!GetVarint64(input, &tmp_num_entries)) {
    return Status::Corruption("bad num_entries");
  }
  num_entries = tmp_num_entries;

  return Status::OK();
}

const SegmentIndexEntry* SegmentIndex::FindSegment(
    const Slice& key, const Comparator* cmp) const {
  if (segments_.empty()) {
    return nullptr;
  }

  // Binary search through segments
  // We need to extract user keys for comparison, since InternalKeyComparator
  // also compares sequence numbers which we don't want for segment lookup
  Slice user_key = ExtractUserKey(key);
  const Comparator* user_cmp = nullptr;

  // Get user comparator from InternalKeyComparator
  if (cmp->Name() == std::string("leveldb.InternalKeyComparator")) {
    // cmp is InternalKeyComparator, need to get the user comparator
    // We'll use BytewiseComparator as that's the default
    user_cmp = BytewiseComparator();
  } else {
    user_cmp = cmp;
  }

  int left = 0;
  int right = static_cast<int>(segments_.size()) - 1;

  while (left <= right) {
    int mid = left + (right - left) / 2;
    const SegmentIndexEntry& entry = segments_[mid];

    // Extract user keys from segment bounds
    Slice entry_smallest_user = entry.smallest.user_key();
    Slice entry_largest_user = entry.largest.user_key();

    // Compare user keys only
    int cmp_smallest = user_cmp->Compare(user_key, entry_smallest_user);
    int cmp_largest = user_cmp->Compare(user_key, entry_largest_user);

    if (cmp_smallest < 0) {
      // key < smallest
      right = mid - 1;
    } else if (cmp_largest > 0) {
      // key > largest
      left = mid + 1;
    } else {
      // smallest <= key <= largest
      return &entry;
    }
  }

  return nullptr;
}

void SegmentIndex::AddSegment(const SegmentIndexEntry& entry) {
  // 保持segments按键排序
  if (segments_.empty()) {
    segments_.push_back(entry);
    return;
  }

  // 假设段是按键顺序添加的（在TableBuilder中应该保证这一点）
  // 这里我们只是验证一下
  if (!segments_.empty()) {
    const SegmentIndexEntry& last = segments_.back();
    // Use InternalKeyComparator for proper user key comparison
    const InternalKeyComparator icmp(BytewiseComparator());
    assert(icmp.Compare(last.largest.Encode(), entry.smallest.Encode()) < 0);
  }

  segments_.push_back(entry);
}

void SegmentIndex::EncodeTo(std::string* dst) const {
  PutVarint64(dst, segments_.size());
  for (const auto& entry : segments_) {
    entry.EncodeTo(dst);
  }
}

Status SegmentIndex::DecodeFrom(const Slice& src) {
  segments_.clear();

  Slice input(src);
  uint64_t num_segments;
  if (!GetVarint64(&input, &num_segments)) {
    return Status::Corruption("bad segment index: invalid segment count");
  }

  segments_.reserve(num_segments);
  for (uint64_t i = 0; i < num_segments; ++i) {
    SegmentIndexEntry entry;
    Status s = entry.DecodeFrom(&input);
    if (!s.ok()) {
      return Status::Corruption("bad segment index: invalid segment entry");
    }
    segments_.push_back(entry);
  }

  return Status::OK();
}

std::string SegmentIndex::DebugString() const {
  std::string result;
  result.append("SegmentIndex {\n");
  for (size_t i = 0; i < segments_.size(); ++i) {
    const SegmentIndexEntry& entry = segments_[i];
    result.append("  Segment[");
    result.append(std::to_string(entry.segment_id));
    result.append("]: ");
    result.append("offset=");
    result.append(std::to_string(entry.segment_handle.offset()));
    result.append(", size=");
    result.append(std::to_string(entry.segment_handle.size()));
    result.append(", entries=");
    result.append(std::to_string(entry.num_entries));
    result.append("\n");
  }
  result.append("}");
  return result;
}

}  // namespace leveldb
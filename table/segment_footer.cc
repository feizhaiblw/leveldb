// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "table/segment_footer.h"

#include "util/coding.h"

namespace leveldb {

void SegmentFooter::EncodeTo(std::string* dst) const {
  const size_t original_size = dst->size();
  filter_handle_.EncodeTo(dst);
  index_handle_.EncodeTo(dst);
  dst->resize(original_size + kEncodedLength);  // Padding to fixed size
}

Status SegmentFooter::DecodeFrom(Slice* input) {
  Status result = filter_handle_.DecodeFrom(input);
  if (result.ok()) {
    result = index_handle_.DecodeFrom(input);
  }
  if (result.ok()) {
    // Skip over any leftover data (just padding for now) in "input"
    const char* end = input->data() + kEncodedLength -
                     (2 * BlockHandle::kMaxEncodedLength);
    *input = Slice(end, input->data() + input->size() - end);
  }
  return result;
}

}  // namespace leveldb
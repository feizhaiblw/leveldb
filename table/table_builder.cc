// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "leveldb/table_builder.h"

#include <assert.h>
#include "leveldb/comparator.h"
#include "leveldb/env.h"
#include "leveldb/filter_policy.h"
#include "leveldb/options.h"
#include "table/block_builder.h"
#include "table/filter_block.h"
#include "table/format.h"
#include "table/segment_footer.h"
#include "table/segment_index.h"
#include "util/coding.h"
#include "util/crc32c.h"

namespace leveldb {

struct TableBuilder::Rep {
  Options options;
  Options index_block_options;
  WritableFile* file;
  uint64_t offset;
  Status status;
  BlockBuilder data_block;
  BlockBuilder index_block;  // Current segment's index block
  std::string last_key;
  int64_t num_entries;
  bool closed;          // Either Finish() or Abandon() has been called.
  FilterBlockBuilder* filter_block;  // Current segment's filter block

  // We do not emit the index entry for a block until we have seen the
  // first key for the next data block.  This allows us to use shorter
  // keys in the index block.  For example, consider a block boundary
  // between the keys "the quick brown fox" and "the who".  We can use
  // "the r" as the key for the index block entry since it is >= all
  // entries in the first block and < all entries in subsequent
  // blocks.
  //
  // Invariant: r->pending_index_entry is true only if data_block is empty.
  bool pending_index_entry;
  BlockHandle pending_handle;  // Handle to add to index block

  std::string compressed_output;

  // Segment-related fields
  uint64_t target_segment_size_;       // Target size for each segment (default 4MB)
  uint32_t current_segment_id_;        // ID of the current segment
  uint64_t current_segment_start_offset_;  // Starting offset of current segment
  uint64_t current_segment_size_;      // Current size of the segment being built
  InternalKey current_segment_smallest_;   // Smallest key in current segment
  InternalKey current_segment_largest_;    // Largest key in current segment (updated continuously)
  uint64_t current_segment_entries_;   // Number of entries in current segment
  SegmentIndex segment_index_;         // Index of all segments

  Rep(const Options& opt, WritableFile* f)
      : options(opt),
        index_block_options(opt),
        file(f),
        offset(0),
        data_block(&options),
        index_block(&index_block_options),
        num_entries(0),
        closed(false),
        filter_block(opt.filter_policy == nullptr ? nullptr
                     : new FilterBlockBuilder(opt.filter_policy)),
        pending_index_entry(false),
        target_segment_size_(options.segment_size),  // Use configured segment size
        current_segment_id_(0),
        current_segment_start_offset_(0),
        current_segment_size_(0),
        current_segment_entries_(0) {
    index_block_options.block_restart_interval = 1;
  }
};

TableBuilder::TableBuilder(const Options& options, WritableFile* file)
    : rep_(new Rep(options, file)) {
  if (rep_->filter_block != nullptr) {
    rep_->filter_block->StartBlock(0);
  }
}

TableBuilder::~TableBuilder() {
  assert(rep_->closed);  // Catch errors where caller forgot to call Finish()
  delete rep_->filter_block;
  delete rep_;
}

Status TableBuilder::ChangeOptions(const Options& options) {
  // Note: if more fields are added to Options, update
  // this function to catch changes that should not be allowed to
  // change in the middle of building a Table.
  if (options.comparator != rep_->options.comparator) {
    return Status::InvalidArgument("changing comparator while building table");
  }

  // Allow segment_size to be changed dynamically
  rep_->target_segment_size_ = options.segment_size;

  // Note that any live BlockBuilders point to rep_->options and therefore
  // will automatically pick up the updated options.
  rep_->options = options;
  rep_->index_block_options = options;
  rep_->index_block_options.block_restart_interval = 1;
  return Status::OK();
}

void TableBuilder::Add(const Slice& key, const Slice& value) {
  Rep* r = rep_;
  assert(!r->closed);
  if (!ok()) return;
  if (r->num_entries > 0) {
    assert(r->options.comparator->Compare(key, Slice(r->last_key)) > 0);
  }

  // Check if we need to finish the current segment and start a new one
  // Only check after we have some entries (not the very first entry)
  if (r->current_segment_entries_ > 0 &&
      r->current_segment_size_ >= r->target_segment_size_) {
    FinishCurrentSegment();
    StartNewSegment();
  }

  // Record the first key in the segment
  if (r->current_segment_entries_ == 0) {
    r->current_segment_smallest_.DecodeFrom(key);
  }

  if (r->pending_index_entry) {
    assert(r->data_block.empty());
    r->options.comparator->FindShortestSeparator(&r->last_key, key);
    std::string handle_encoding;
    r->pending_handle.EncodeTo(&handle_encoding);
    r->index_block.Add(r->last_key, Slice(handle_encoding));
    r->pending_index_entry = false;
  }

  if (r->filter_block != nullptr) {
    r->filter_block->AddKey(key);
  }

  r->last_key.assign(key.data(), key.size());
  r->num_entries++;
  r->current_segment_entries_++;
  // Update segment's largest key
  r->current_segment_largest_.DecodeFrom(key);

  r->data_block.Add(key, value);

  const size_t estimated_block_size = r->data_block.CurrentSizeEstimate();
  if (estimated_block_size >= r->options.block_size) {
    Flush();
  }
}

void TableBuilder::Flush() {
  Rep* r = rep_;
  assert(!r->closed);
  if (!ok()) return;
  if (r->data_block.empty()) return;
  assert(!r->pending_index_entry);

  uint64_t block_start_offset = r->offset;
  WriteBlock(&r->data_block, &r->pending_handle);
  uint64_t block_size = r->offset - block_start_offset;

  // Update current segment size
  r->current_segment_size_ += block_size;

  if (ok()) {
    r->pending_index_entry = true;
    r->status = r->file->Flush();
  }
  if (r->filter_block != nullptr) {
    r->filter_block->StartBlock(r->offset);
  }
}

void TableBuilder::WriteBlock(BlockBuilder* block, BlockHandle* handle) {
  // File format contains a sequence of blocks where each block has:
  //    block_data: uint8[n]
  //    type: uint8
  //    crc: uint32
  assert(ok());
  Rep* r = rep_;
  Slice raw = block->Finish();

  Slice block_contents;
  CompressionType type = r->options.compression;
  // TODO(postrelease): Support more compression options: zlib?
  switch (type) {
    case kNoCompression:
      block_contents = raw;
      break;

    case kSnappyCompression: {
      std::string* compressed = &r->compressed_output;
      if (port::Snappy_Compress(raw.data(), raw.size(), compressed) &&
          compressed->size() < raw.size() - (raw.size() / 8u)) {
        block_contents = *compressed;
      } else {
        // Snappy not supported, or compressed less than 12.5%, so just
        // store uncompressed form
        block_contents = raw;
        type = kNoCompression;
      }
      break;
    }
  }
  WriteRawBlock(block_contents, type, handle);
  r->compressed_output.clear();
  block->Reset();
}

void TableBuilder::WriteRawBlock(const Slice& block_contents,
                                 CompressionType type,
                                 BlockHandle* handle) {
  Rep* r = rep_;
  handle->set_offset(r->offset);
  handle->set_size(block_contents.size());
  r->status = r->file->Append(block_contents);
  if (r->status.ok()) {
    char trailer[kBlockTrailerSize];
    trailer[0] = type;
    uint32_t crc = crc32c::Value(block_contents.data(), block_contents.size());
    crc = crc32c::Extend(crc, trailer, 1);  // Extend crc to cover block type
    EncodeFixed32(trailer+1, crc32c::Mask(crc));
    r->status = r->file->Append(Slice(trailer, kBlockTrailerSize));
    if (r->status.ok()) {
      r->offset += block_contents.size() + kBlockTrailerSize;
    }
  }
}

Status TableBuilder::status() const {
  return rep_->status;
}

Status TableBuilder::Finish() {
  Rep* r = rep_;
  assert(!r->closed);

  // Finish the current segment
  FinishCurrentSegment();

  r->closed = true;

  BlockHandle metaindex_block_handle, segment_index_block_handle;

  // Write metaindex block (empty for now, but kept for future extensions)
  if (ok()) {
    BlockBuilder meta_index_block(&r->options);
    // TODO(postrelease): Add stats and other meta blocks
    WriteBlock(&meta_index_block, &metaindex_block_handle);
  }

  // Write segment index block
  if (ok()) {
    std::string segment_index_encoding;
    r->segment_index_.EncodeTo(&segment_index_encoding);
    WriteRawBlock(Slice(segment_index_encoding), kNoCompression,
                  &segment_index_block_handle);
  }

  // Write footer with segment index handle
  if (ok()) {
    Footer footer;
    footer.set_metaindex_handle(metaindex_block_handle);
    footer.set_segment_index_handle(segment_index_block_handle);
    std::string footer_encoding;
    footer.EncodeTo(&footer_encoding);
    r->status = r->file->Append(footer_encoding);
    if (r->status.ok()) {
      r->offset += footer_encoding.size();
    }
  }
  return r->status;
}

void TableBuilder::Abandon() {
  Rep* r = rep_;
  assert(!r->closed);
  r->closed = true;
}

uint64_t TableBuilder::NumEntries() const {
  return rep_->num_entries;
}

uint64_t TableBuilder::FileSize() const {
  return rep_->offset;
}

void TableBuilder::FinishCurrentSegment() {
  Rep* r = rep_;
  if (r->current_segment_entries_ == 0) {
    return;  // No entries in this segment
  }

  // Flush any pending data block
  Flush();

  BlockHandle filter_block_handle, index_block_handle;
  // Initialize block handles to 0,0 (empty/invalid)
  filter_block_handle.set_offset(0);
  filter_block_handle.set_size(0);
  index_block_handle.set_offset(0);
  index_block_handle.set_size(0);

  // Write filter block for this segment
  if (ok() && r->filter_block != nullptr) {
    WriteRawBlock(r->filter_block->Finish(), kNoCompression,
                  &filter_block_handle);
    // Update segment size
    r->current_segment_size_ += filter_block_handle.size() + kBlockTrailerSize;
  }

  // Write index block for this segment
  if (ok()) {
    if (r->pending_index_entry) {
      r->options.comparator->FindShortSuccessor(&r->last_key);
      std::string handle_encoding;
      r->pending_handle.EncodeTo(&handle_encoding);
      r->index_block.Add(r->last_key, Slice(handle_encoding));
      r->pending_index_entry = false;
    }
    WriteBlock(&r->index_block, &index_block_handle);
    // Update segment size
    r->current_segment_size_ += index_block_handle.size() + kBlockTrailerSize;
  }

  // Write segment footer
  if (ok()) {
    SegmentFooter seg_footer;
    // Convert absolute offsets to segment-relative offsets
    BlockHandle relative_filter_handle;
    relative_filter_handle.set_offset(filter_block_handle.offset() - r->current_segment_start_offset_);
    relative_filter_handle.set_size(filter_block_handle.size());

    BlockHandle relative_index_handle;
    relative_index_handle.set_offset(index_block_handle.offset() - r->current_segment_start_offset_);
    relative_index_handle.set_size(index_block_handle.size());

    seg_footer.set_filter_handle(relative_filter_handle);
    seg_footer.set_index_handle(relative_index_handle);
    std::string footer_encoding;
    seg_footer.EncodeTo(&footer_encoding);
    r->status = r->file->Append(footer_encoding);
    if (r->status.ok()) {
      r->offset += footer_encoding.size();
      r->current_segment_size_ += footer_encoding.size();
    }
  }

  // Add segment to segment index
  if (ok()) {
    SegmentIndexEntry entry;
    entry.segment_id = r->current_segment_id_;
    entry.segment_handle.set_offset(r->current_segment_start_offset_);
    entry.segment_handle.set_size(r->current_segment_size_);
    entry.smallest = r->current_segment_smallest_;
    entry.largest = r->current_segment_largest_;
    entry.num_entries = r->current_segment_entries_;
    r->segment_index_.AddSegment(entry);
  }
}

void TableBuilder::StartNewSegment() {
  Rep* r = rep_;

  // Increment segment ID
  r->current_segment_id_++;

  // Reset segment state
  r->current_segment_start_offset_ = r->offset;
  r->current_segment_size_ = 0;
  r->current_segment_entries_ = 0;

  // Reset filter block for new segment
  if (r->filter_block != nullptr) {
    delete r->filter_block;
    r->filter_block = (r->options.filter_policy == nullptr
                       ? nullptr
                       : new FilterBlockBuilder(r->options.filter_policy));
    if (r->filter_block != nullptr) {
      r->filter_block->StartBlock(r->offset);
    }
  }

  // Reset index block for new segment
  r->index_block.Reset();
}

}  // namespace leveldb

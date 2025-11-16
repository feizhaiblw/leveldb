// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "leveldb/table.h"

#include <map>
#include "db/dbformat.h"
#include "leveldb/cache.h"
#include "leveldb/comparator.h"
#include "leveldb/env.h"
#include "leveldb/filter_policy.h"
#include "leveldb/options.h"
#include "table/block.h"
#include "table/filter_block.h"
#include "table/format.h"
#include "table/heat_statistics.h"
#include "table/segment_footer.h"
#include "table/segment_index.h"
#include "table/two_level_iterator.h"
#include "util/coding.h"

namespace leveldb {

// Cached segment metadata
struct SegmentCache {
  uint32_t segment_id;
  Block* index_block;
  FilterBlockReader* filter;
  const char* filter_data;

  SegmentCache() : segment_id(0), index_block(nullptr), filter(nullptr), filter_data(nullptr) {}

  ~SegmentCache() {
    delete filter;
    delete [] filter_data;
    delete index_block;
  }
};

struct Table::Rep {
  ~Rep() {
    delete segment_index;
    delete heat_stats_manager;
    for (auto& entry : segment_cache) {
      delete entry.second;
    }
  }

  Options options;
  Status status;
  RandomAccessFile* file;
  uint64_t cache_id;
  uint64_t file_number;        // File number for heat tracking

  BlockHandle metaindex_handle;  // Handle to metaindex_block: saved from footer
  SegmentIndex* segment_index;   // Segment index for the file
  HeatStatisticsManager* heat_stats_manager;  // Heat statistics manager
  std::map<uint32_t, SegmentCache*> segment_cache;  // Cache of segment metadata
};

Status Table::Open(const Options& options,
                   RandomAccessFile* file,
                   uint64_t size,
                   uint64_t file_number,
                   Table** table) {
  *table = nullptr;
  if (size < Footer::kEncodedLength) {
    return Status::Corruption("file is too short to be an sstable");
  }

  char footer_space[Footer::kEncodedLength];
  Slice footer_input;
  Status s = file->Read(size - Footer::kEncodedLength, Footer::kEncodedLength,
                        &footer_input, footer_space);
  if (!s.ok()) return s;

  Footer footer;
  s = footer.DecodeFrom(&footer_input);
  if (!s.ok()) return s;

  // Read the segment index block
  BlockContents segment_index_contents;
  if (s.ok()) {
    ReadOptions opt;
    if (options.paranoid_checks) {
      opt.verify_checksums = true;
    }
    s = ReadBlock(file, opt, footer.segment_index_handle(), &segment_index_contents);
  }

  if (s.ok()) {
    // Decode segment index
    SegmentIndex* segment_index = new SegmentIndex();
    s = segment_index->DecodeFrom(segment_index_contents.data);
    if (s.ok()) {
      // We've successfully read the footer and segment index: we're ready to serve requests.
      Rep* rep = new Table::Rep;
      rep->options = options;
      rep->file = file;
      rep->metaindex_handle = footer.metaindex_handle();
      rep->segment_index = segment_index;
      rep->file_number = file_number;
      rep->cache_id = (options.block_cache ? options.block_cache->NewId() : 0);
      rep->heat_stats_manager = new HeatStatisticsManager();

      // Initialize heat statistics for all segments
      if (options.enable_heat_statistics) {
        const auto& segments = segment_index->GetAllSegments();
        for (const auto& segment : segments) {
          rep->heat_stats_manager->RecordSegmentCreation(segment.segment_id);
        }
      }

      *table = new Table(rep);
    } else {
      delete segment_index;
    }

    // Clean up segment index contents if heap allocated
    if (segment_index_contents.heap_allocated) {
      delete[] segment_index_contents.data.data();
    }
  }

  return s;
}

// Load segment metadata (footer, index, filter) on demand
SegmentCache* Table::GetSegmentCache(const SegmentIndexEntry* segment_entry) {
  // Check if already cached
  auto it = rep_->segment_cache.find(segment_entry->segment_id);
  if (it != rep_->segment_cache.end()) {
    return it->second;
  }

  // Read segment footer
  uint64_t segment_start = segment_entry->segment_handle.offset();
  uint64_t segment_size = segment_entry->segment_handle.size();
  uint64_t footer_offset = segment_start + segment_size - SegmentFooter::kEncodedLength;

  char footer_space[SegmentFooter::kEncodedLength];
  Slice footer_input;
  Status s = rep_->file->Read(footer_offset, SegmentFooter::kEncodedLength,
                              &footer_input, footer_space);
  if (!s.ok()) {
    return nullptr;
  }

  SegmentFooter seg_footer;
  s = seg_footer.DecodeFrom(&footer_input);
  if (!s.ok()) {
    return nullptr;
  }

  // Create segment cache entry
  SegmentCache* cache = new SegmentCache();
  cache->segment_id = segment_entry->segment_id;

  // Read segment index block
  ReadOptions opt;
  if (rep_->options.paranoid_checks) {
    opt.verify_checksums = true;
  }

  BlockHandle absolute_index_handle;
  absolute_index_handle.set_offset(segment_start + seg_footer.index_handle().offset());
  absolute_index_handle.set_size(seg_footer.index_handle().size());

  BlockContents index_contents;
  s = ReadBlock(rep_->file, opt, absolute_index_handle, &index_contents);
  if (s.ok()) {
    cache->index_block = new Block(index_contents);
  }

  // Read segment filter block if present
  if (rep_->options.filter_policy != nullptr && s.ok()) {
    BlockHandle absolute_filter_handle;
    absolute_filter_handle.set_offset(segment_start + seg_footer.filter_handle().offset());
    absolute_filter_handle.set_size(seg_footer.filter_handle().size());

    BlockContents filter_contents;
    s = ReadBlock(rep_->file, opt, absolute_filter_handle, &filter_contents);
    if (s.ok()) {
      if (filter_contents.heap_allocated) {
        cache->filter_data = filter_contents.data.data();
      }
      cache->filter = new FilterBlockReader(rep_->options.filter_policy, filter_contents.data);
    }
  }

  // Cache it
  rep_->segment_cache[segment_entry->segment_id] = cache;
  return cache;
}

Table::~Table() {
  delete rep_;
}

static void DeleteBlock(void* arg, void* ignored) {
  delete reinterpret_cast<Block*>(arg);
}

static void DeleteCachedBlock(const Slice& key, void* value) {
  Block* block = reinterpret_cast<Block*>(value);
  delete block;
}

static void ReleaseBlock(void* arg, void* h) {
  Cache* cache = reinterpret_cast<Cache*>(arg);
  Cache::Handle* handle = reinterpret_cast<Cache::Handle*>(h);
  cache->Release(handle);
}

// Convert an index iterator value (i.e., an encoded BlockHandle)
// into an iterator over the contents of the corresponding block.
Iterator* Table::BlockReader(void* arg,
                             const ReadOptions& options,
                             const Slice& index_value) {
  Table* table = reinterpret_cast<Table*>(arg);
  Cache* block_cache = table->rep_->options.block_cache;
  Block* block = nullptr;
  Cache::Handle* cache_handle = nullptr;

  BlockHandle handle;
  Slice input = index_value;
  Status s = handle.DecodeFrom(&input);
  // We intentionally allow extra stuff in index_value so that we
  // can add more features in the future.

  if (s.ok()) {
    BlockContents contents;
    if (block_cache != nullptr) {
      char cache_key_buffer[16];
      EncodeFixed64(cache_key_buffer, table->rep_->cache_id);
      EncodeFixed64(cache_key_buffer+8, handle.offset());
      Slice key(cache_key_buffer, sizeof(cache_key_buffer));
      cache_handle = block_cache->Lookup(key);
      if (cache_handle != nullptr) {
        block = reinterpret_cast<Block*>(block_cache->Value(cache_handle));
      } else {
        s = ReadBlock(table->rep_->file, options, handle, &contents);
        if (s.ok()) {
          block = new Block(contents);
          if (contents.cachable && options.fill_cache) {
            cache_handle = block_cache->Insert(
                key, block, block->size(), &DeleteCachedBlock);
          }
        }
      }
    } else {
      s = ReadBlock(table->rep_->file, options, handle, &contents);
      if (s.ok()) {
        block = new Block(contents);
      }
    }
  }

  Iterator* iter;
  if (block != nullptr) {
    iter = block->NewIterator(table->rep_->options.comparator);
    if (cache_handle == nullptr) {
      iter->RegisterCleanup(&DeleteBlock, block, nullptr);
    } else {
      iter->RegisterCleanup(&ReleaseBlock, block_cache, cache_handle);
    }
  } else {
    iter = NewErrorIterator(s);
  }
  return iter;
}

// Iterator that goes through all segments
class SegmentIterator : public Iterator {
 public:
  SegmentIterator(Table* table, const ReadOptions& options)
      : table_(table), options_(options), current_segment_index_(0), current_iter_(nullptr) {
    segments_ = &table_->rep_->segment_index->GetAllSegments();
  }

  ~SegmentIterator() override {
    delete current_iter_;
  }

  bool Valid() const override {
    return current_iter_ != nullptr && current_iter_->Valid();
  }

  void SeekToFirst() override {
    current_segment_index_ = 0;
    LoadSegment();
    if (current_iter_ != nullptr) {
      current_iter_->SeekToFirst();
      SkipEmptySegments();
    }
  }

  void SeekToLast() override {
    if (segments_->empty()) {
      delete current_iter_;
      current_iter_ = nullptr;
      return;
    }
    current_segment_index_ = segments_->size() - 1;
    LoadSegment();
    if (current_iter_ != nullptr) {
      current_iter_->SeekToLast();
    }
  }

  void Seek(const Slice& target) override {
    // Find the segment that may contain the target
    const SegmentIndexEntry* entry =
        table_->rep_->segment_index->FindSegment(target, table_->rep_->options.comparator);

    if (entry == nullptr) {
      // Target not in any segment, position at first key >= target
      // Try segments in order
      const Comparator* cmp = table_->rep_->options.comparator;

      for (size_t i = 0; i < segments_->size(); ++i) {
        // Compare using InternalKeyComparator (compares by user key)
        if (cmp->Compare(target, (*segments_)[i].largest.Encode()) <= 0) {
          current_segment_index_ = i;
          LoadSegment();
          if (current_iter_ != nullptr) {
            current_iter_->Seek(target);
            if (!current_iter_->Valid()) {
              Next();  // Move to next segment if needed
            }
          }
          return;
        }
      }
      // Target is beyond all segments
      current_segment_index_ = segments_->size();
      delete current_iter_;
      current_iter_ = nullptr;
      return;
    }

    // Found the segment, find its index in the vector
    for (size_t i = 0; i < segments_->size(); ++i) {
      if ((*segments_)[i].segment_id == entry->segment_id) {
        current_segment_index_ = i;
        LoadSegment();
        if (current_iter_ != nullptr) {
          current_iter_->Seek(target);
          if (!current_iter_->Valid()) {
            Next();  // Move to next segment if needed
          }
        }
        return;
      }
    }

    // Segment not found in vector (shouldn't happen)
    current_segment_index_ = segments_->size();
    delete current_iter_;
    current_iter_ = nullptr;
  }

  void Next() override {
    assert(Valid());
    current_iter_->Next();
    if (!current_iter_->Valid()) {
      // Move to next segment
      current_segment_index_++;
      LoadSegment();
      if (current_iter_ != nullptr) {
        current_iter_->SeekToFirst();
        SkipEmptySegments();
      }
    }
  }

  void Prev() override {
    assert(Valid());
    current_iter_->Prev();
    if (!current_iter_->Valid()) {
      // Move to previous segment
      if (current_segment_index_ > 0) {
        current_segment_index_--;
        LoadSegment();
        if (current_iter_ != nullptr) {
          current_iter_->SeekToLast();
        }
      }
    }
  }

  Slice key() const override {
    assert(Valid());
    return current_iter_->key();
  }

  Slice value() const override {
    assert(Valid());
    return current_iter_->value();
  }

  Status status() const override {
    if (current_iter_ != nullptr && !current_iter_->status().ok()) {
      return current_iter_->status();
    }
    return status_;
  }

 private:
  void LoadSegment() {
    delete current_iter_;
    current_iter_ = nullptr;

    if (current_segment_index_ >= segments_->size()) {
      return;
    }

    const SegmentIndexEntry* entry = &(*segments_)[current_segment_index_];
    SegmentCache* cache = table_->GetSegmentCache(entry);
    if (cache == nullptr || cache->index_block == nullptr) {
      status_ = Status::Corruption("Failed to load segment");
      return;
    }

    // Create two-level iterator for this segment
    current_iter_ = NewTwoLevelIterator(
        cache->index_block->NewIterator(table_->rep_->options.comparator),
        &Table::BlockReader, table_, options_);
  }

  void SkipEmptySegments() {
    while (current_iter_ != nullptr && !current_iter_->Valid() &&
           current_segment_index_ + 1 < segments_->size()) {
      current_segment_index_++;
      LoadSegment();
      if (current_iter_ != nullptr) {
        current_iter_->SeekToFirst();
      }
    }
  }

  Table* table_;
  ReadOptions options_;
  const std::vector<SegmentIndexEntry>* segments_;
  size_t current_segment_index_;
  Iterator* current_iter_;
  Status status_;
};

Iterator* Table::NewIterator(const ReadOptions& options) const {
  return new SegmentIterator(const_cast<Table*>(this), options);
}

Status Table::InternalGet(const ReadOptions& options, const Slice& k,
                          void* arg,
                          void (*saver)(void*, const Slice&, const Slice&)) {
  Status s;

  // Find the segment that may contain the key
  const SegmentIndexEntry* segment_entry =
      rep_->segment_index->FindSegment(k, rep_->options.comparator);

  if (segment_entry == nullptr) {
    // Key not in any segment
    return s;
  }

  // Load segment metadata
  SegmentCache* seg_cache = GetSegmentCache(segment_entry);
  if (seg_cache == nullptr || seg_cache->index_block == nullptr) {
    return Status::Corruption("Failed to load segment metadata");
  }

  // Search within the segment's index
  Iterator* iiter = seg_cache->index_block->NewIterator(rep_->options.comparator);
  iiter->Seek(k);
  if (iiter->Valid()) {
    Slice handle_value = iiter->value();
    FilterBlockReader* filter = seg_cache->filter;
    BlockHandle handle;
    if (filter != nullptr &&
        handle.DecodeFrom(&handle_value).ok() &&
        !filter->KeyMayMatch(handle.offset(), k)) {
      // Not found
    } else {
      // Record heat statistics for this segment access
      if (rep_->options.enable_heat_statistics) {
        bool sequential = false; // TODO: Detect sequential access pattern
        rep_->heat_stats_manager->RecordSegmentAccess(
            segment_entry->segment_id, k.size(), sequential);
      }

      // Note: The handles in segment index are already absolute offsets
      Iterator* block_iter = BlockReader(this, options, iiter->value());
      block_iter->Seek(k);
      if (block_iter->Valid()) {
        (*saver)(arg, block_iter->key(), block_iter->value());
      }
      s = block_iter->status();
      delete block_iter;
    }
  }
  if (s.ok()) {
    s = iiter->status();
  }
  delete iiter;
  return s;
}


uint64_t Table::ApproximateOffsetOf(const Slice& key) const {
  // Find the segment that may contain the key
  const SegmentIndexEntry* segment_entry =
      rep_->segment_index->FindSegment(key, rep_->options.comparator);

  if (segment_entry == nullptr) {
    // Key not in any segment - check if it's before all segments or after
    const auto& segments = rep_->segment_index->GetAllSegments();
    if (segments.empty()) {
      return 0;
    }

    // Use InternalKeyComparator for comparison
    if (rep_->options.comparator->Compare(key, segments[0].smallest.Encode()) < 0) {
      return 0;  // Before first segment
    } else {
      return rep_->metaindex_handle.offset();  // After last segment
    }
  }

  // Load segment metadata
  SegmentCache* seg_cache = const_cast<Table*>(this)->GetSegmentCache(segment_entry);
  if (seg_cache == nullptr || seg_cache->index_block == nullptr) {
    // Fallback: return segment start offset
    return segment_entry->segment_handle.offset();
  }

  // Search within the segment's index
  Iterator* index_iter = seg_cache->index_block->NewIterator(rep_->options.comparator);
  index_iter->Seek(key);
  uint64_t result;
  if (index_iter->Valid()) {
    BlockHandle handle;
    Slice input = index_iter->value();
    Status s = handle.DecodeFrom(&input);
    if (s.ok()) {
      // Convert relative offset to absolute
      result = segment_entry->segment_handle.offset() + handle.offset();
    } else {
      result = segment_entry->segment_handle.offset();
    }
  } else {
    // Key is past the last key in the segment
    uint64_t segment_end = segment_entry->segment_handle.offset() +
                           segment_entry->segment_handle.size();
    result = segment_end;
  }
  delete index_iter;
  return result;
}

Status Table::BatchReadSegments(const std::vector<uint32_t>& segment_ids) {
  if (segment_ids.empty()) {
    return Status::OK();
  }

  // This is a placeholder implementation that will be enhanced
  // when async I/O is fully integrated. For now, it just ensures
  // segments are loaded in the cache.

  // In a full implementation, this would:
  // 1. Identify which segments need to be read
  // 2. Use AIOContext to batch read all segments
  // 3. Cache the results

  // For now, we just return OK as segments are read on-demand
  return Status::OK();
}

}  // namespace leveldb

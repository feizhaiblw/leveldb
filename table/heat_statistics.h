// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef STORAGE_LEVELDB_TABLE_HEAT_STATISTICS_H_
#define STORAGE_LEVELDB_TABLE_HEAT_STATISTICS_H_

#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "leveldb/status.h"
#include "util/coding.h"

namespace leveldb {

// Heat statistics for a segment, tracking access patterns
struct HeatStatistics {
  uint64_t read_count_;        // Total read operations
  uint64_t write_count_;       // Total write operations (compactions)
  uint64_t bytes_read_;        // Total bytes read
  uint64_t last_access_time_;  // Timestamp of last access (Unix time)
  uint64_t creation_time_;     // When this segment was created
  uint32_t hot_reads_;         // Recent reads (within time window)
  uint32_t cold_accesses_;     // Cold access patterns (sequential scans)

  // Heat score calculation parameters
  static const uint32_t kHotReadThreshold = 100;      // Hot if >100 reads
  static const uint32_t kColdAccessThreshold = 50;    // Cold if >50 sequential accesses
  static const uint64_t kHeatWindowSeconds = 3600;    // 1 hour window for heat calculation

  HeatStatistics()
    : read_count_(0),
      write_count_(0),
      bytes_read_(0),
      last_access_time_(0),
      creation_time_(0),
      hot_reads_(0),
      cold_accesses_(0) {}

  // Update statistics for a read access
  void RecordRead(uint64_t bytes_read, bool sequential = false) {
    read_count_++;
    bytes_read_ += bytes_read;
    last_access_time_ = CurrentTime();

    if (sequential) {
      cold_accesses_++;
    } else {
      hot_reads_++;
    }
  }

  // Update statistics for a write access (compaction)
  void RecordWrite() {
    write_count_++;
    last_access_time_ = CurrentTime();
  }

  // Calculate heat score (0-1000, higher = hotter)
  uint32_t CalculateHeatScore() const {
    uint64_t age_seconds = (last_access_time_ > 0) ?
                          (CurrentTime() - last_access_time_) : 0;

    // Base score from read frequency
    uint32_t read_score = static_cast<uint32_t>(
        std::min(read_count_ / 10, static_cast<uint64_t>(100)));

    // Bonus for hot reads (random access)
    uint32_t hot_score = std::min(hot_reads_, static_cast<uint32_t>(100));

    // Penalty for cold accesses (sequential)
    uint32_t cold_penalty = std::min(cold_accesses_, static_cast<uint32_t>(50));

    // Age decay (older accesses weigh less)
    uint32_t age_multiplier = (age_seconds < kHeatWindowSeconds) ?
                             static_cast<uint32_t>(100 - age_seconds * 100 / kHeatWindowSeconds) : 0;

    uint32_t heat_score = (read_score + hot_score - cold_penalty) * age_multiplier / 100;
    return std::min(std::max(heat_score, static_cast<uint32_t>(0)), static_cast<uint32_t>(1000));
  }

  // Determine if segment is hot (high heat score)
  bool IsHot() const {
    return CalculateHeatScore() >= 700;  // Hot if score >= 700/1000
  }

  // Determine if segment is cold (low heat score, sequential access)
  bool IsCold() const {
    return (cold_accesses_ > kColdAccessThreshold) ||
           (CalculateHeatScore() < 200);  // Cold if score < 200/1000
  }

  // Get heat level (0=Cold, 1=Warm, 2=Hot)
  uint32_t GetHeatLevel() const {
    uint32_t score = CalculateHeatScore();
    if (score >= 700) return 2;      // Hot
    if (score >= 300) return 1;      // Warm
    return 0;                        // Cold
  }

  // Reset statistics (for periodic cleanup)
  void Reset() {
    hot_reads_ = 0;
    cold_accesses_ = 0;
  }

  // Serialize for persistence
  void EncodeTo(std::string* dst) const {
    PutVarint64(dst, read_count_);
    PutVarint64(dst, write_count_);
    PutVarint64(dst, bytes_read_);
    PutVarint64(dst, last_access_time_);
    PutVarint64(dst, creation_time_);
    PutVarint32(dst, hot_reads_);
    PutVarint32(dst, cold_accesses_);
  }

  // Deserialize from persistence
  Status DecodeFrom(Slice* input) {
    if (!GetVarint64(input, &read_count_) ||
        !GetVarint64(input, &write_count_) ||
        !GetVarint64(input, &bytes_read_) ||
        !GetVarint64(input, &last_access_time_) ||
        !GetVarint64(input, &creation_time_) ||
        !GetVarint32(input, &hot_reads_) ||
        !GetVarint32(input, &cold_accesses_)) {
      return Status::Corruption("bad heat statistics");
    }
    return Status::OK();
  }

  // Get current Unix timestamp
  static uint64_t CurrentTime() {
    return static_cast<uint64_t>(time(nullptr));
  }

  // Update creation time to current time
  void SetCreationTime() {
    creation_time_ = CurrentTime();
    last_access_time_ = creation_time_;
  }

  // Debug string for logging
  std::string DebugString() const {
    return std::string("HeatStats{reads=") + std::to_string(read_count_) +
           ", writes=" + std::to_string(write_count_) +
           ", bytes=" + std::to_string(bytes_read_) +
           ", score=" + std::to_string(CalculateHeatScore()) +
           ", level=" + std::to_string(GetHeatLevel()) +
           ", hot=" + std::to_string(hot_reads_) +
           ", cold=" + std::to_string(cold_accesses_) + "}";
  }
};

// Heat statistics manager for tracking segments across the database
class HeatStatisticsManager {
 public:
  HeatStatisticsManager() {}
  ~HeatStatisticsManager() {}

  // Record access to a segment
  void RecordSegmentAccess(uint32_t segment_id, uint64_t bytes_read, bool sequential) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& stats = segment_stats_[segment_id];
    stats.RecordRead(bytes_read, sequential);
  }

  // Record segment creation
  void RecordSegmentCreation(uint32_t segment_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    segment_stats_[segment_id].SetCreationTime();
  }

  // Get heat statistics for a segment
  HeatStatistics GetSegmentStats(uint32_t segment_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = segment_stats_.find(segment_id);
    if (it != segment_stats_.end()) {
      return it->second;
    }
    return HeatStatistics();
  }

  // Update segment statistics (e.g., during compaction)
  void UpdateSegmentStats(uint32_t segment_id, const HeatStatistics& stats) {
    std::lock_guard<std::mutex> lock(mutex_);
    segment_stats_[segment_id] = stats;
  }

  // Remove statistics for deleted segment
  void RemoveSegmentStats(uint32_t segment_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    segment_stats_.erase(segment_id);
  }

  // Get hot segments (those with high heat scores)
  std::vector<uint32_t> GetHotSegments() const {
    std::vector<uint32_t> hot_segments;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& pair : segment_stats_) {
      if (pair.second.IsHot()) {
        hot_segments.push_back(pair.first);
      }
    }
    return hot_segments;
  }

  // Get cold segments (those with low heat scores)
  std::vector<uint32_t> GetColdSegments() const {
    std::vector<uint32_t> cold_segments;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& pair : segment_stats_) {
      if (pair.second.IsCold()) {
        cold_segments.push_back(pair.first);
      }
    }
    return cold_segments;
  }

  // Reset aging statistics (periodic maintenance)
  void ResetAgingStats() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& pair : segment_stats_) {
      pair.second.Reset();
    }
  }

  // Get total number of tracked segments
  size_t GetSegmentCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return segment_stats_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::unordered_map<uint32_t, HeatStatistics> segment_stats_;
};

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_TABLE_HEAT_STATISTICS_H_
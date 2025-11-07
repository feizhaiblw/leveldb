// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.
//
// Segment migration logic for hot segment promotion

#ifndef STORAGE_LEVELDB_DB_SEGMENT_MIGRATION_H_
#define STORAGE_LEVELDB_DB_SEGMENT_MIGRATION_H_

#include <vector>
#include <cmath>
#include "db/version_edit.h"
#include "db/version_set.h"
#include "leveldb/options.h"

namespace leveldb {

// Statistics for a level's heat
struct LevelHeatStats {
  double mean_heat;      // 平均热度
  double variance;       // 方差
  uint64_t segment_count; // 段数量

  LevelHeatStats() : mean_heat(0.0), variance(0.0), segment_count(0) {}
};

// Candidate segment for migration
struct MigrationCandidate {
  uint64_t file_number;     // 文件编号
  uint32_t segment_id;      // 段ID
  int source_level;         // 源层级
  int target_level;         // 目标层级
  uint64_t heat_score;      // 热度分值
  double migration_cost;    // 上移成本
  SegmentMetaData segment;  // 段元数据

  MigrationCandidate()
    : file_number(0), segment_id(0), source_level(0),
      target_level(0), heat_score(0), migration_cost(0.0) {}
};

// Segment migration manager
class SegmentMigration {
 public:
  explicit SegmentMigration(const Options& options)
    : options_(options),
      heat_threshold_factor_(1.5),  // 控制系数，默认1.5倍标准差
      io_cost_per_byte_(1.0),       // 每字节I/O成本
      read_benefit_factor_(2.0) {}  // 读取收益因子

  // 计算某一层的热度统计信息
  LevelHeatStats ComputeLevelHeatStats(Version* version, int level);

  // 选择备选的上移段
  std::vector<MigrationCandidate> SelectPromotionCandidates(Version* version);

  // 计算段上移到某层级的成本
  double CalculatePromotionCost(
      const MigrationCandidate& candidate,
      int target_level,
      Version* version);

  // 为候选段选择最佳目标层级
  int SelectBestTargetLevel(
      const MigrationCandidate& candidate,
      Version* version);

  // 检查段是否符合上移条件
  bool IsPromotionCandidate(
      const SegmentMetaData& segment,
      int level,
      const LevelHeatStats& upper_level_stats);

  // 获取与给定段键值范围重叠的段列表
  void GetOverlappingSegments(
      Version* version,
      int level,
      const Slice& smallest_key,
      const Slice& largest_key,
      std::vector<FileMetaData*>* inputs);

  // 设置热度阈值因子
  void SetHeatThresholdFactor(double factor) {
    heat_threshold_factor_ = factor;
  }

  // 设置I/O成本和读取收益因子
  void SetCostFactors(double io_cost, double read_benefit) {
    io_cost_per_byte_ = io_cost;
    read_benefit_factor_ = read_benefit;
  }

 private:
  const Options& options_;
  double heat_threshold_factor_;  // 热度阈值控制系数
  double io_cost_per_byte_;       // 每字节I/O成本
  double read_benefit_factor_;    // 读取收益因子

  // 计算上移的I/O开销
  double CalculateIOCost(
      const SegmentMetaData& segment,
      int source_level,
      int target_level,
      Version* version);

  // 计算减少的读取开销
  double CalculateReadBenefit(
      const SegmentMetaData& segment,
      int source_level,
      int target_level);
};

// Segment promotion executor
class SegmentPromotion {
 public:
  SegmentPromotion(const Options& options, VersionSet* versions)
    : options_(options), versions_(versions) {}

  // 执行段上移操作
  Status Execute(const MigrationCandidate& candidate);

 private:
  const Options& options_;
  VersionSet* versions_;

  // 读取并过滤段数据（删除被覆盖的无效版本）
  Status FilterSegmentData(
      const MigrationCandidate& candidate,
      const std::vector<FileMetaData*>& overlapping_files,
      std::vector<std::pair<std::string, std::string>>* valid_entries);

  // 将过滤后的段写入目标层级
  Status WriteToTargetLevel(
      const MigrationCandidate& candidate,
      const std::vector<std::pair<std::string, std::string>>& entries);

  // 检查键是否被更新层级覆盖
  bool IsKeyObsolete(
      const Slice& key,
      uint64_t sequence,
      const std::vector<FileMetaData*>& overlapping_files);
};

// SSTable selection for demotion
struct SSTableScore {
  FileMetaData* file;
  int level;
  double heat_score;        // 热度分值
  double size_score;        // 大小分值
  double overlap_score;     // 重叠度分值
  double total_score;       // 总分（综合评分）

  SSTableScore()
    : file(nullptr), level(0), heat_score(0.0),
      size_score(0.0), overlap_score(0.0), total_score(0.0) {}
};

// Generated segment after merge
struct MergedSegment {
  std::vector<std::pair<std::string, std::string>> entries;  // 键值对
  InternalKey smallest;         // 最小键
  InternalKey largest;          // 最大键
  uint64_t total_size;          // 总大小
  uint64_t heat_score;          // 计算得出的热度
  bool should_demote;           // 是否应该继续下移

  MergedSegment() : total_size(0), heat_score(0), should_demote(false) {}
};

// Preemptive segment demotion
class SegmentDemotion {
 public:
  SegmentDemotion(const Options& options, VersionSet* versions)
    : options_(options),
      versions_(versions),
      heat_weight_(0.5),        // 热度权重
      size_weight_(0.3),        // 大小权重
      overlap_weight_(0.2),     // 重叠度权重
      demotion_threshold_(300)  // 下移热度阈值
  {}

  // 选择需要下移的SSTable
  std::vector<SSTableScore> SelectDemotionCandidates(Version* version);

  // 执行抢占式下移compaction
  Status ExecutePreemptiveCompaction(const SSTableScore& candidate);

  // 设置打分权重
  void SetScoreWeights(double heat, double size, double overlap) {
    heat_weight_ = heat;
    size_weight_ = size;
    overlap_weight_ = overlap;
  }

  // 设置下移热度阈值
  void SetDemotionThreshold(uint64_t threshold) {
    demotion_threshold_ = threshold;
  }

 private:
  const Options& options_;
  VersionSet* versions_;
  double heat_weight_;          // 热度权重
  double size_weight_;          // 大小权重
  double overlap_weight_;       // 重叠度权重
  uint64_t demotion_threshold_; // 下移热度阈值

  // 计算SSTable的热度分值（基于所有段的平均热度）
  double CalculateFileHeatScore(const FileMetaData* file);

  // 计算SSTable的大小分值（越大越应该下移）
  double CalculateSizeScore(const FileMetaData* file, int level);

  // 计算与下层的重叠度分值
  double CalculateOverlapScore(
      const FileMetaData* file,
      int level,
      Version* version);

  // 计算SSTable的综合分值
  double CalculateTotalScore(const SSTableScore& score);

  // 合并段数据
  Status MergeSegments(
      const FileMetaData* source_file,
      int source_level,
      const std::vector<FileMetaData*>& overlapping_files,
      std::vector<MergedSegment>* output_segments);

  // 评估新段的热度
  uint64_t EvaluateSegmentHeat(const MergedSegment& segment);

  // 判断段是否应该继续下移
  bool ShouldDemoteFurther(
      const MergedSegment& segment,
      int current_level);

  // 递归下移段到更低层级
  Status RecursiveDemotion(
      const MergedSegment& segment,
      int current_level,
      int target_level);

  // 将段写入指定层级
  Status WriteSegmentToLevel(
      const MergedSegment& segment,
      int level);

  // 计算段继续下移的成本
  double CalculateDemotionCost(
      const MergedSegment& segment,
      int source_level,
      int target_level);
};

// Segment-level compaction for append-only optimization
// 段级别的 compaction，通过追加写避免大文件重写
class SegmentCompaction {
 public:
  SegmentCompaction(const std::string& dbname, const Options& options,
                   VersionSet* versions, Env* env)
    : dbname_(dbname),
      options_(options),
      versions_(versions),
      env_(env),
      gc_threshold_(0.5)  // 默认阈值：有效数据 < 50% 时触发全量 GC
  {}

  // 将段追加到目标 SSTable
  // incoming_segment: 需要合并进来的段
  // target_file: 目标 SSTable
  // 返回：更新后的 FileMetaData
  Status AppendSegmentToTable(
      const MergedSegment& incoming_segment,
      FileMetaData* target_file);

  // 标记与传入段键值范围重叠的段为失效
  void MarkOverlappingSegmentsInvalid(
      FileMetaData* file,
      const InternalKey& smallest,
      const InternalKey& largest,
      std::vector<uint32_t>* invalidated_segment_ids);

  // 合并失效段和新段，追加写到文件尾部
  Status MergeAndAppend(
      FileMetaData* file,
      const std::vector<uint32_t>& invalid_segment_ids,
      const MergedSegment& incoming_segment,
      SegmentMetaData* new_segment_meta);

  // 重建段索引（在追加新段后）
  Status RebuildSegmentIndex(
      FileMetaData* file,
      uint64_t new_file_size);

  // 检查是否需要全量 GC compaction
  bool NeedsFullCompaction(const FileMetaData* file) const {
    return file->GetValidDataRatio() < gc_threshold_;
  }

  // 执行全量 compaction（GC 失效段）
  Status ExecuteFullCompaction(
      FileMetaData* file,
      int level,
      FileMetaData** new_file);

  // 设置 GC 阈值
  void SetGCThreshold(double threshold) {
    gc_threshold_ = threshold;
  }

 private:
  const std::string& dbname_;
  const Options& options_;
  VersionSet* versions_;
  Env* env_;
  double gc_threshold_;  // GC 阈值：有效数据比例低于此值时触发全量 compaction

  // 从文件中读取失效段的数据
  Status ReadInvalidSegments(
      FileMetaData* file,
      const std::vector<uint32_t>& segment_ids,
      std::vector<std::pair<std::string, std::string>>* entries);

  // 合并多个段的数据（归并排序 + 去重）
  void MergeSegmentEntries(
      const std::vector<std::pair<std::string, std::string>>& entries1,
      const std::vector<std::pair<std::string, std::string>>& entries2,
      std::vector<std::pair<std::string, std::string>>* merged);

  // 将合并后的数据追加到文件尾部
  Status AppendDataToFile(
      const std::string& filename,
      const std::vector<std::pair<std::string, std::string>>& entries,
      uint64_t* bytes_written,
      InternalKey* smallest,
      InternalKey* largest);
};

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_DB_SEGMENT_MIGRATION_H_

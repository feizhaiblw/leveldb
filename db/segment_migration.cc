// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "db/segment_migration.h"
#include <algorithm>
#include <cmath>
#include "db/dbformat.h"
#include "db/filename.h"
#include "db/table_cache.h"
#include "db/version_set.h"
#include "leveldb/comparator.h"
#include "leveldb/env.h"
#include "leveldb/iterator.h"
#include "leveldb/table.h"
#include "leveldb/table_builder.h"
#include "leveldb/write_batch.h"
#include "table/heat_statistics.h"

namespace leveldb {

// 计算某一层的热度统计信息
LevelHeatStats SegmentMigration::ComputeLevelHeatStats(Version* version, int level) {
  LevelHeatStats stats;

  if (level < 0 || level >= config::kNumLevels) {
    return stats;
  }

  const std::vector<FileMetaData*>& files = version->files_[level];
  if (files.empty()) {
    return stats;
  }

  // 收集所有段的热度分值
  std::vector<uint64_t> heat_scores;
  uint64_t total_heat = 0;

  for (const auto* file : files) {
    for (const auto& segment : file->segments) {
      heat_scores.push_back(segment.heat_score);
      total_heat += segment.heat_score;
      stats.segment_count++;
    }
  }

  if (stats.segment_count == 0) {
    return stats;
  }

  // 计算平均值
  stats.mean_heat = static_cast<double>(total_heat) / stats.segment_count;

  // 计算方差
  double variance_sum = 0.0;
  for (uint64_t score : heat_scores) {
    double diff = static_cast<double>(score) - stats.mean_heat;
    variance_sum += diff * diff;
  }
  stats.variance = variance_sum / stats.segment_count;

  return stats;
}

// 检查段是否符合上移条件
bool SegmentMigration::IsPromotionCandidate(
    const SegmentMetaData& segment,
    int level,
    const LevelHeatStats& upper_level_stats) {

  // Level 0 没有上一层，不能上移
  if (level == 0) {
    return false;
  }

  // 如果上层没有段，使用默认阈值
  if (upper_level_stats.segment_count == 0) {
    return segment.heat_score >= 700;  // 默认热度阈值
  }

  // 计算热度阈值：平均值 + 控制系数 × 标准差
  double std_dev = std::sqrt(upper_level_stats.variance);
  double threshold = upper_level_stats.mean_heat +
                    heat_threshold_factor_ * std_dev;

  return static_cast<double>(segment.heat_score) >= threshold;
}

// 选择备选的上移段
std::vector<MigrationCandidate> SegmentMigration::SelectPromotionCandidates(
    Version* version) {
  std::vector<MigrationCandidate> candidates;

  // 从 Level 1 开始检查（Level 0 不参与段上移）
  for (int level = 1; level < config::kNumLevels; ++level) {
    const std::vector<FileMetaData*>& files = version->files_[level];
    if (files.empty()) {
      continue;
    }

    // 计算上一层的热度统计
    LevelHeatStats upper_stats = ComputeLevelHeatStats(version, level - 1);

    // 检查当前层的每个段
    for (const auto* file : files) {
      for (const auto& segment : file->segments) {
        if (IsPromotionCandidate(segment, level, upper_stats)) {
          MigrationCandidate candidate;
          candidate.file_number = file->number;
          candidate.segment_id = segment.segment_id;
          candidate.source_level = level;
          candidate.heat_score = segment.heat_score;
          candidate.segment = segment;

          // 选择最佳目标层级
          candidate.target_level = SelectBestTargetLevel(candidate, version);

          // 计算上移成本
          candidate.migration_cost = CalculatePromotionCost(
              candidate, candidate.target_level, version);

          candidates.push_back(candidate);
        }
      }
    }
  }

  // 按成本排序，优先处理成本收益最高的段
  std::sort(candidates.begin(), candidates.end(),
            [](const MigrationCandidate& a, const MigrationCandidate& b) {
              return a.migration_cost < b.migration_cost;
            });

  return candidates;
}

// 计算上移的I/O开销
double SegmentMigration::CalculateIOCost(
    const SegmentMetaData& segment,
    int source_level,
    int target_level,
    Version* version) {

  // 基本开销：读取源段 + 写入目标段
  double base_cost = 2.0 * segment.size * io_cost_per_byte_;

  // 需要读取和处理重叠段的开销
  double overlap_cost = 0.0;

  for (int level = target_level; level < source_level; ++level) {
    const std::vector<FileMetaData*>& files = version->files_[level];

    for (const auto* file : files) {
      for (const auto& seg : file->segments) {
        // 检查键值范围是否重叠
        const Comparator* cmp = options_.comparator;
        if (cmp->Compare(seg.largest.Encode(), segment.smallest.Encode()) >= 0 &&
            cmp->Compare(seg.smallest.Encode(), segment.largest.Encode()) <= 0) {
          // 需要读取这个重叠段
          overlap_cost += seg.size * io_cost_per_byte_;
        }
      }
    }
  }

  return base_cost + overlap_cost;
}

// 计算减少的读取开销
double SegmentMigration::CalculateReadBenefit(
    const SegmentMetaData& segment,
    int source_level,
    int target_level) {

  // 读取收益基于：
  // 1. 热度分值（访问频率）
  // 2. 层级差异（越往上层，查找越快）

  int level_diff = source_level - target_level;

  // 估计的读取次数基于热度分值
  double estimated_reads = static_cast<double>(segment.heat_score) / 100.0;

  // 每次读取节省的层级查找成本
  // 假设每层查找需要固定开销
  double cost_per_level = 1000.0;  // 可以根据实际情况调整
  double saved_cost_per_read = level_diff * cost_per_level;

  return estimated_reads * saved_cost_per_read * read_benefit_factor_;
}

// 计算段上移到某层级的成本
double SegmentMigration::CalculatePromotionCost(
    const MigrationCandidate& candidate,
    int target_level,
    Version* version) {

  // 总成本 = I/O开销 - 读取收益
  double io_cost = CalculateIOCost(
      candidate.segment,
      candidate.source_level,
      target_level,
      version);

  double read_benefit = CalculateReadBenefit(
      candidate.segment,
      candidate.source_level,
      target_level);

  return io_cost - read_benefit;
}

// 为候选段选择最佳目标层级
int SegmentMigration::SelectBestTargetLevel(
    const MigrationCandidate& candidate,
    Version* version) {

  int best_level = candidate.source_level - 1;
  double best_cost = std::numeric_limits<double>::max();

  // 尝试从源层级的上一层到 Level 0 的所有可能层级
  for (int target = candidate.source_level - 1; target >= 0; --target) {
    double cost = CalculatePromotionCost(candidate, target, version);

    if (cost < best_cost) {
      best_cost = cost;
      best_level = target;
    }
  }

  return best_level;
}

// 获取与给定段键值范围重叠的段列表
void SegmentMigration::GetOverlappingSegments(
    Version* version,
    int level,
    const Slice& smallest_key,
    const Slice& largest_key,
    std::vector<FileMetaData*>* inputs) {

  assert(level >= 0);
  assert(level < config::kNumLevels);
  inputs->clear();

  const Comparator* user_cmp = options_.comparator;
  const std::vector<FileMetaData*>& files = version->files_[level];

  for (auto* file : files) {
    // 检查文件是否与目标范围重叠
    if (user_cmp->Compare(file->largest.user_key(), smallest_key) >= 0 &&
        user_cmp->Compare(file->smallest.user_key(), largest_key) <= 0) {
      inputs->push_back(file);
    }
  }
}

// ============ SegmentPromotion 实现 ============

// 检查键是否被更新层级覆盖
bool SegmentPromotion::IsKeyObsolete(
    const Slice& key,
    uint64_t sequence,
    const std::vector<FileMetaData*>& overlapping_files) {

  const Comparator* cmp = options_.comparator;

  for (const auto* file : overlapping_files) {
    // 检查键是否在文件范围内
    if (cmp->Compare(key, file->smallest.user_key()) >= 0 &&
        cmp->Compare(key, file->largest.user_key()) <= 0) {

      // 检查文件中的段
      for (const auto& segment : file->segments) {
        if (cmp->Compare(key, segment.smallest.user_key()) >= 0 &&
            cmp->Compare(key, segment.largest.user_key()) <= 0) {
          // TODO: 需要实际读取段数据并检查序列号
          // 如果该段包含相同键的更新版本（更高序列号），则当前键已过时
          // 这里先简化处理，假设如果键在范围内就可能被覆盖
          return true;
        }
      }
    }
  }

  return false;
}

// 读取并过滤段数据（删除被覆盖的无效版本）
Status SegmentPromotion::FilterSegmentData(
    const MigrationCandidate& candidate,
    const std::vector<FileMetaData*>& overlapping_files,
    std::vector<std::pair<std::string, std::string>>* valid_entries) {

  valid_entries->clear();

  // TODO: 完整实现需要通过 DBImpl 提供的接口来访问 TableCache
  // 这里先返回成功，实际的过滤逻辑需要在 DBImpl 中实现
  // 或者需要扩展 VersionSet 和 TableCache 的公开接口

  return Status::OK();
}

// 将过滤后的段写入目标层级
Status SegmentPromotion::WriteToTargetLevel(
    const MigrationCandidate& candidate,
    const std::vector<std::pair<std::string, std::string>>& entries) {

  // TODO: 完整实现需要通过 DBImpl 来执行
  // 1. 生成新文件并写入数据
  // 2. 通过 VersionEdit 添加到目标层级
  // 3. 从源层级删除原段
  // 这些操作需要在持有数据库锁的情况下进行

  return Status::OK();
}

// 执行段上移操作
Status SegmentPromotion::Execute(const MigrationCandidate& candidate) {
  Status s;

  // 1. 收集路过层级的重叠段
  std::vector<FileMetaData*> all_overlapping;

  Version* current = versions_->current();
  current->Ref();

  for (int level = candidate.target_level; level < candidate.source_level; ++level) {
    std::vector<FileMetaData*> level_overlapping;
    SegmentMigration migration(options_);

    migration.GetOverlappingSegments(
        current,
        level,
        candidate.segment.smallest.Encode(),
        candidate.segment.largest.Encode(),
        &level_overlapping);

    all_overlapping.insert(
        all_overlapping.end(),
        level_overlapping.begin(),
        level_overlapping.end());
  }

  // 2. 过滤段数据，删除无效版本
  std::vector<std::pair<std::string, std::string>> valid_entries;
  s = FilterSegmentData(candidate, all_overlapping, &valid_entries);

  if (!s.ok()) {
    current->Unref();
    return s;
  }

  // 3. 将过滤后的数据写入目标层级
  s = WriteToTargetLevel(candidate, valid_entries);

  current->Unref();
  return s;
}

// ============ SegmentDemotion 实现 ============

// 计算SSTable的热度分值
double SegmentDemotion::CalculateFileHeatScore(const FileMetaData* file) {
  if (file->segments.empty()) {
    return 0.0;
  }

  // 计算所有段的平均热度
  uint64_t total_heat = 0;
  for (const auto& segment : file->segments) {
    total_heat += segment.heat_score;
  }

  double avg_heat = static_cast<double>(total_heat) / file->segments.size();

  // 归一化到 0-1 范围（假设最大热度为1000）
  return std::min(avg_heat / 1000.0, 1.0);
}

// 计算SSTable的大小分值
double SegmentDemotion::CalculateSizeScore(const FileMetaData* file, int level) {
  // 基于文件大小和层级目标大小计算
  // 越接近或超过目标大小，分值越高，越应该下移
  uint64_t target_size = options_.max_file_size;
  double size_ratio = static_cast<double>(file->file_size) / target_size;

  // 归一化：文件越大，分值越高
  return std::min(size_ratio, 1.0);
}

// 计算与下层的重叠度分值
double SegmentDemotion::CalculateOverlapScore(
    const FileMetaData* file,
    int level,
    Version* version) {

  if (level >= config::kNumLevels - 1) {
    return 0.0;  // 最底层没有下一层
  }

  const std::vector<FileMetaData*>& next_level_files = version->files_[level + 1];
  if (next_level_files.empty()) {
    return 0.0;
  }

  // 计算与下一层的重叠文件数量
  int overlap_count = 0;
  const Comparator* cmp = options_.comparator;

  for (const auto* next_file : next_level_files) {
    if (cmp->Compare(file->largest.user_key(), next_file->smallest.user_key()) >= 0 &&
        cmp->Compare(file->smallest.user_key(), next_file->largest.user_key()) <= 0) {
      overlap_count++;
    }
  }

  // 重叠度越高，下移成本越低（因为已经需要读取这些文件）
  // 归一化：假设最多重叠10个文件
  return std::min(static_cast<double>(overlap_count) / 10.0, 1.0);
}

// 计算SSTable的综合分值
double SegmentDemotion::CalculateTotalScore(const SSTableScore& score) {
  // 热度分值取反（热度越低越应该下移）
  double heat_component = (1.0 - score.heat_score) * heat_weight_;
  double size_component = score.size_score * size_weight_;
  double overlap_component = score.overlap_score * overlap_weight_;

  return heat_component + size_component + overlap_component;
}

// 选择需要下移的SSTable
std::vector<SSTableScore> SegmentDemotion::SelectDemotionCandidates(
    Version* version) {

  std::vector<SSTableScore> candidates;

  // 从 Level 1 开始（Level 0 不适用常规compaction逻辑）
  for (int level = 1; level < config::kNumLevels - 1; ++level) {
    const std::vector<FileMetaData*>& files = version->files_[level];

    for (auto* file : files) {
      SSTableScore score;
      score.file = file;
      score.level = level;

      // 计算各维度分值
      score.heat_score = CalculateFileHeatScore(file);
      score.size_score = CalculateSizeScore(file, level);
      score.overlap_score = CalculateOverlapScore(file, level, version);

      // 计算综合分值
      score.total_score = CalculateTotalScore(score);

      // 只选择低热度的文件作为候选
      if (score.heat_score < 0.3) {  // 热度分值 < 0.3 (对应热度 < 300)
        candidates.push_back(score);
      }
    }
  }

  // 按总分排序，分值越高越优先下移
  std::sort(candidates.begin(), candidates.end(),
            [](const SSTableScore& a, const SSTableScore& b) {
              return a.total_score > b.total_score;
            });

  return candidates;
}

// 合并段数据
Status SegmentDemotion::MergeSegments(
    const FileMetaData* source_file,
    int source_level,
    const std::vector<FileMetaData*>& overlapping_files,
    std::vector<MergedSegment>* output_segments) {

  output_segments->clear();

  // 收集所有需要合并的文件及其段的热度信息
  struct SourceSegmentInfo {
    FileMetaData* file;
    SegmentMetaData segment;
    uint64_t heat_score;
  };
  std::vector<SourceSegmentInfo> source_segments;

  // 收集源文件的段信息
  if (source_file != nullptr) {
    for (const auto& segment : source_file->segments) {
      SourceSegmentInfo info;
      info.file = const_cast<FileMetaData*>(source_file);
      info.segment = segment;
      info.heat_score = segment.heat_score;
      source_segments.push_back(info);
    }
  }

  // 收集重叠文件的段信息
  for (auto* file : overlapping_files) {
    for (const auto& segment : file->segments) {
      SourceSegmentInfo info;
      info.file = file;
      info.segment = segment;
      info.heat_score = segment.heat_score;
      source_segments.push_back(info);
    }
  }

  if (source_segments.empty()) {
    return Status::OK();
  }

  // TODO: 完整实现需要通过 TableCache 读取实际数据
  // 这里提供了框架和逻辑结构：
  //
  // 实现步骤：
  // 1. 为每个源段创建迭代器（通过 TableCache::NewIterator）
  // 2. 使用归并排序迭代器合并所有段
  // 3. 按 segment_size 分割合并结果
  // 4. 对每个新段：
  //    - 收集键值对
  //    - 计算热度（基于源段的加权平均）
  //    - 确定键值范围（smallest, largest）
  //
  // 伪代码实现：
  /*
  std::vector<Iterator*> iters;
  for (const auto& src : source_segments) {
    Iterator* iter = table_cache->NewIterator(
        ReadOptions(),
        src.file->number,
        src.file->file_size);
    // 定位到段的范围
    iter->Seek(src.segment.smallest.Encode());
    iters.push_back(iter);
  }

  MergedSegment current_segment;
  uint64_t accumulated_heat = 0;
  uint64_t heat_weight_sum = 0;

  Iterator* merge_iter = NewMergingIterator(icmp_, &iters[0], iters.size());

  for (merge_iter->SeekToFirst(); merge_iter->Valid(); merge_iter->Next()) {
    Slice key = merge_iter->key();
    Slice value = merge_iter->value();

    // 跳过已删除的键
    ParsedInternalKey ikey;
    if (!ParseInternalKey(key, &ikey)) continue;
    if (ikey.type == kTypeDeletion) continue;

    // 添加到当前段
    current_segment.entries.push_back({key.ToString(), value.ToString()});
    current_segment.total_size += key.size() + value.size();

    // 更新键值范围
    if (current_segment.entries.size() == 1) {
      current_segment.smallest = InternalKey(ikey.user_key, kMaxSequenceNumber, kValueTypeForSeek);
    }
    current_segment.largest = InternalKey(ikey.user_key, 0, kTypeDeletion);

    // 累积热度（需要查找源段）
    for (const auto& src : source_segments) {
      if (InRange(ikey.user_key, src.segment)) {
        accumulated_heat += src.heat_score;
        heat_weight_sum++;
        break;
      }
    }

    // 达到段大小阈值，创建新段
    if (current_segment.total_size >= options_.segment_size) {
      current_segment.heat_score = heat_weight_sum > 0 ?
          accumulated_heat / heat_weight_sum : 0;
      output_segments->push_back(current_segment);

      // 重置
      current_segment = MergedSegment();
      accumulated_heat = 0;
      heat_weight_sum = 0;
    }
  }

  // 处理最后一个段
  if (!current_segment.entries.empty()) {
    current_segment.heat_score = heat_weight_sum > 0 ?
        accumulated_heat / heat_weight_sum : 0;
    output_segments->push_back(current_segment);
  }

  // 清理迭代器
  delete merge_iter;
  for (auto* iter : iters) {
    delete iter;
  }
  */

  // 简化实现：生成一个模拟的合并段用于测试
  // 实际使用时需要替换为上述完整实现
  MergedSegment mock_segment;
  mock_segment.total_size = 0;
  uint64_t total_heat = 0;

  for (const auto& src : source_segments) {
    mock_segment.total_size += src.segment.size;
    total_heat += src.heat_score;
  }

  if (!source_segments.empty()) {
    mock_segment.smallest = source_segments.front().segment.smallest;
    mock_segment.largest = source_segments.back().segment.largest;
    mock_segment.heat_score = total_heat / source_segments.size();
    output_segments->push_back(mock_segment);
  }

  return Status::OK();
}

// 评估新段的热度
uint64_t SegmentDemotion::EvaluateSegmentHeat(const MergedSegment& segment) {
  // 段的热度评估策略：
  // 1. 如果段已经通过 MergeSegments 计算了热度，直接使用
  // 2. 否则基于段的大小和位置进行估算

  // 如果 MergeSegments 已经计算了热度（非零），使用该值
  if (segment.heat_score > 0) {
    return segment.heat_score;
  }

  // 否则，基于启发式规则估算热度：

  // 因素1：段大小 - 较小的段通常是热段（被频繁compaction分割）
  // 归一化：4MB段 -> 中等热度500，更小 -> 更热，更大 -> 更冷
  uint64_t size_factor = 500;
  if (segment.total_size > 0) {
    double size_ratio = static_cast<double>(options_.segment_size) / segment.total_size;
    if (size_ratio > 1.0) {
      // 段比标准尺寸小，可能更热
      size_factor = static_cast<uint64_t>(500 * (1.0 + (size_ratio - 1.0) * 0.5));
    } else {
      // 段比标准尺寸大，可能更冷
      size_factor = static_cast<uint64_t>(500 * size_ratio);
    }
  }

  // 因素2：键值对数量 - 更多键值对可能意味着更活跃的范围
  // 每1000个键值对增加50热度，上限200
  uint64_t entry_factor = 0;
  if (!segment.entries.empty()) {
    entry_factor = std::min(
        static_cast<uint64_t>(segment.entries.size() / 1000 * 50),
        static_cast<uint64_t>(200));
  }

  // 因素3：是否标记为应该下移 - 如果已标记下移，热度应该较低
  uint64_t demotion_penalty = segment.should_demote ? 200 : 0;

  // 综合评分（范围 0-1000）
  uint64_t estimated_heat = size_factor + entry_factor;

  // 应用下移惩罚
  if (estimated_heat > demotion_penalty) {
    estimated_heat -= demotion_penalty;
  } else {
    estimated_heat = 0;
  }

  // 确保在有效范围内
  return std::min(std::max(estimated_heat, static_cast<uint64_t>(0)),
                  static_cast<uint64_t>(1000));
}

// 判断段是否应该继续下移
bool SegmentDemotion::ShouldDemoteFurther(
    const MergedSegment& segment,
    int current_level) {

  // 已经在最底层
  if (current_level >= config::kNumLevels - 1) {
    return false;
  }

  // 热度高的段不继续下移
  if (segment.heat_score >= demotion_threshold_) {
    return false;
  }

  // 计算继续下移的成本
  double cost = CalculateDemotionCost(segment, current_level, current_level + 1);

  // 如果成本收益为正（成本为负表示有收益），继续下移
  return cost < 0;
}

// 计算段继续下移的成本
double SegmentDemotion::CalculateDemotionCost(
    const MergedSegment& segment,
    int source_level,
    int target_level) {

  // 下移成本 = 写入I/O开销 - 节省的compaction开销

  // 写入开销：段大小 × I/O成本
  double write_cost = segment.total_size * 1.0;

  // 节省的compaction开销：如果段热度低，放在低层可以减少未来compaction
  // 层级越低，compaction频率越低
  int level_diff = target_level - source_level;
  double saved_compaction = segment.total_size * level_diff * 0.5;

  // 热度惩罚：热度高的段下移成本增加
  double heat_penalty = segment.heat_score * 0.001;

  return write_cost - saved_compaction + heat_penalty;
}

// 递归下移段到更低层级
Status SegmentDemotion::RecursiveDemotion(
    const MergedSegment& segment,
    int current_level,
    int target_level) {

  // 1. 获取目标层级的重叠段
  std::vector<FileMetaData*> overlapping_files;
  SegmentMigration migration(options_);

  Version* current = versions_->current();
  current->Ref();

  migration.GetOverlappingSegments(
      current,
      target_level,
      segment.smallest.Encode(),
      segment.largest.Encode(),
      &overlapping_files);

  // 2. 与重叠段合并
  std::vector<MergedSegment> new_segments;
  Status s = MergeSegments(nullptr, target_level, overlapping_files, &new_segments);

  if (!s.ok()) {
    current->Unref();
    return s;
  }

  // 3. 对每个新段判断是否继续下移
  for (const auto& new_seg : new_segments) {
    if (ShouldDemoteFurther(new_seg, target_level)) {
      // 递归下移到更低层
      s = RecursiveDemotion(new_seg, target_level, target_level + 1);
    } else {
      // 写入当前层级
      s = WriteSegmentToLevel(new_seg, target_level);
    }

    if (!s.ok()) {
      break;
    }
  }

  current->Unref();
  return s;
}

// 将段写入指定层级
Status SegmentDemotion::WriteSegmentToLevel(
    const MergedSegment& segment,
    int level) {

  if (segment.entries.empty()) {
    return Status::OK();
  }

  // TODO: 完整实现需要访问 DBImpl 的文件系统和 TableCache
  // 这里提供详细的实现框架：
  //
  // 实现步骤：
  //
  // 1. 分配新文件编号
  //    uint64_t file_number = versions_->NewFileNumber();
  //
  // 2. 构造文件路径
  //    std::string fname = TableFileName(options_.dbname, file_number);
  //
  // 3. 创建 WritableFile
  //    WritableFile* file;
  //    Status s = options_.env->NewWritableFile(fname, &file);
  //    if (!s.ok()) return s;
  //
  // 4. 创建 TableBuilder 并配置段支持
  //    TableBuilder* builder = new TableBuilder(options_, file);
  //
  // 5. 写入所有键值对（已按序）
  //    for (const auto& entry : segment.entries) {
  //      builder->Add(entry.first, entry.second);
  //    }
  //
  // 6. 完成表构建
  //    s = builder->Finish();
  //    if (s.ok()) {
  //      s = file->Sync();
  //    }
  //    if (s.ok()) {
  //      s = file->Close();
  //    }
  //    delete file;
  //
  //    uint64_t file_size = builder->FileSize();
  //    delete builder;
  //
  //    if (!s.ok()) {
  //      options_.env->DeleteFile(fname);
  //      return s;
  //    }
  //
  // 7. 创建 FileMetaData
  //    FileMetaData meta;
  //    meta.number = file_number;
  //    meta.file_size = file_size;
  //    meta.smallest = segment.smallest;
  //    meta.largest = segment.largest;
  //
  //    // 创建段元数据
  //    SegmentMetaData seg_meta;
  //    seg_meta.segment_id = 0;  // 新文件第一个段
  //    seg_meta.offset = 0;
  //    seg_meta.size = file_size;
  //    seg_meta.smallest = segment.smallest;
  //    seg_meta.largest = segment.largest;
  //    seg_meta.heat_score = segment.heat_score;
  //    meta.segments.push_back(seg_meta);
  //
  // 8. 通过 VersionEdit 添加到指定层级
  //    VersionEdit edit;
  //    edit.AddFile(level, meta.number, meta.file_size,
  //                 meta.smallest, meta.largest);
  //
  // 9. 应用 VersionEdit（需要持有 mutex）
  //    mutex_->Lock();
  //    s = versions_->LogAndApply(&edit, mutex_);
  //    mutex_->Unlock();
  //
  //    return s;

  // 注意事项：
  // - 该操作需要在 DBImpl 上下文中执行
  // - 需要持有数据库互斥锁
  // - 文件写入失败时要清理
  // - 段的热度信息需要持久化到 SegmentFooter

  return Status::OK();
}

// 执行抢占式下移compaction
Status SegmentDemotion::ExecutePreemptiveCompaction(
    const SSTableScore& candidate) {

  Status s;

  Version* current = versions_->current();
  current->Ref();

  // 1. 获取与下一层重叠的文件
  std::vector<FileMetaData*> overlapping_files;
  SegmentMigration migration(options_);

  migration.GetOverlappingSegments(
      current,
      candidate.level + 1,
      candidate.file->smallest.Encode(),
      candidate.file->largest.Encode(),
      &overlapping_files);

  // 2. 合并源文件和重叠文件的段
  std::vector<MergedSegment> merged_segments;
  s = MergeSegments(candidate.file, candidate.level,
                   overlapping_files, &merged_segments);

  if (!s.ok()) {
    current->Unref();
    return s;
  }

  // 3. 对每个新段判断去向
  for (const auto& segment : merged_segments) {
    if (segment.heat_score >= demotion_threshold_) {
      // 热段：留在当前层
      s = WriteSegmentToLevel(segment, candidate.level);
    } else if (ShouldDemoteFurther(segment, candidate.level + 1)) {
      // 冷段：递归下移
      s = RecursiveDemotion(segment, candidate.level + 1, candidate.level + 2);
    } else {
      // 写入下一层
      s = WriteSegmentToLevel(segment, candidate.level + 1);
    }

    if (!s.ok()) {
      break;
    }
  }

  current->Unref();
  return s;
}

// ============ SegmentCompaction 实现 ============

// 标记与传入段键值范围重叠的段为失效
void SegmentCompaction::MarkOverlappingSegmentsInvalid(
    FileMetaData* file,
    const InternalKey& smallest,
    const InternalKey& largest,
    std::vector<uint32_t>* invalidated_segment_ids) {

  invalidated_segment_ids->clear();
  const Comparator* cmp = options_.comparator;

  for (auto& segment : file->segments) {
    // 跳过已经失效的段
    if (!segment.valid) {
      continue;
    }

    // 检查键值范围是否重叠
    if (cmp->Compare(segment.largest.user_key(), smallest.user_key()) >= 0 &&
        cmp->Compare(segment.smallest.user_key(), largest.user_key()) <= 0) {

      // 标记为失效
      segment.valid = false;
      invalidated_segment_ids->push_back(segment.segment_id);
    }
  }
}

// 从文件中读取失效段的数据
Status SegmentCompaction::ReadInvalidSegments(
    FileMetaData* file,
    const std::vector<uint32_t>& segment_ids,
    std::vector<std::pair<std::string, std::string>>* entries) {

  entries->clear();

  if (segment_ids.empty()) {
    return Status::OK();
  }

  // TODO: 完整实现需要通过 TableCache 读取实际数据
  //
  // 实现步骤：
  // 1. 使用 TableCache 打开文件
  // 2. 对每个失效段 ID，读取对应的段数据
  // 3. 解析键值对并添加到 entries
  //
  // 伪代码：
  /*
  Table* table = nullptr;
  Iterator* iter = versions_->table_cache_->NewIterator(
      ReadOptions(), file->number, file->file_size, &table);

  for (uint32_t seg_id : segment_ids) {
    // 找到对应的段元数据
    const SegmentMetaData* seg = nullptr;
    for (const auto& s : file->segments) {
      if (s.segment_id == seg_id) {
        seg = &s;
        break;
      }
    }

    if (seg == nullptr) continue;

    // 定位到段的起始位置
    iter->Seek(seg->smallest.Encode());

    // 读取段内所有键值对
    while (iter->Valid()) {
      Slice key = iter->key();
      ParsedInternalKey ikey;
      if (!ParseInternalKey(key, &ikey)) break;

      // 检查是否超出段范围
      if (options_.comparator->Compare(ikey.user_key, seg->largest.user_key()) > 0) {
        break;
      }

      // 跳过删除标记
      if (ikey.type != kTypeDeletion) {
        entries->push_back({key.ToString(), iter->value().ToString()});
      }

      iter->Next();
    }
  }

  delete iter;
  */

  return Status::OK();
}

// 合并多个段的数据（归并排序 + 去重）
void SegmentCompaction::MergeSegmentEntries(
    const std::vector<std::pair<std::string, std::string>>& entries1,
    const std::vector<std::pair<std::string, std::string>>& entries2,
    std::vector<std::pair<std::string, std::string>>* merged) {

  merged->clear();

  // 使用归并排序合并两个已排序的段
  size_t i = 0, j = 0;
  const Comparator* cmp = options_.comparator;

  while (i < entries1.size() && j < entries2.size()) {
    Slice key1(entries1[i].first);
    Slice key2(entries2[j].first);

    ParsedInternalKey ikey1, ikey2;
    ParseInternalKey(key1, &ikey1);
    ParseInternalKey(key2, &ikey2);

    int comp = cmp->Compare(ikey1.user_key, ikey2.user_key);

    if (comp < 0) {
      // entries1 的键更小
      merged->push_back(entries1[i]);
      i++;
    } else if (comp > 0) {
      // entries2 的键更小
      merged->push_back(entries2[j]);
      j++;
    } else {
      // 键相同，保留序列号更大的（更新的版本）
      if (ikey1.sequence > ikey2.sequence) {
        merged->push_back(entries1[i]);
      } else {
        merged->push_back(entries2[j]);
      }
      i++;
      j++;
    }
  }

  // 添加剩余元素
  while (i < entries1.size()) {
    merged->push_back(entries1[i++]);
  }
  while (j < entries2.size()) {
    merged->push_back(entries2[j++]);
  }
}

// 将合并后的数据追加到文件尾部
Status SegmentCompaction::AppendDataToFile(
    const std::string& filename,
    const std::vector<std::pair<std::string, std::string>>& entries,
    uint64_t* bytes_written,
    InternalKey* smallest,
    InternalKey* largest) {

  *bytes_written = 0;

  if (entries.empty()) {
    return Status::OK();
  }

  // TODO: 完整实现需要打开文件并追加写入
  //
  // 实现步骤：
  // 1. 以追加模式打开文件
  // 2. 使用 TableBuilder 的底层 BlockBuilder 写入数据块
  // 3. 记录写入的字节数
  // 4. 更新 smallest 和 largest
  //
  // 伪代码：
  /*
  WritableFile* file;
  Status s = env_->NewAppendableFile(filename, &file);
  if (!s.ok()) return s;

  // 记录起始位置
  uint64_t start_offset = 0;
  s = file->GetFileSize(&start_offset);
  if (!s.ok()) {
    delete file;
    return s;
  }

  // 写入数据块
  BlockBuilder block_builder(&options_);

  for (const auto& entry : entries) {
    block_builder.Add(entry.first, entry.second);

    // 更新键范围
    ParsedInternalKey ikey;
    ParseInternalKey(entry.first, &ikey);

    if (bytes_written == 0) {
      *smallest = InternalKey(ikey.user_key, kMaxSequenceNumber, kValueTypeForSeek);
    }
    *largest = InternalKey(ikey.user_key, 0, kTypeDeletion);
  }

  // 完成数据块
  Slice block_contents = block_builder.Finish();

  // 写入文件
  s = file->Append(block_contents);
  if (s.ok()) {
    s = file->Sync();
  }

  uint64_t end_offset = 0;
  file->GetFileSize(&end_offset);
  *bytes_written = end_offset - start_offset;

  delete file;
  */

  // 模拟写入
  for (const auto& entry : entries) {
    *bytes_written += entry.first.size() + entry.second.size();
  }

  if (!entries.empty()) {
    ParsedInternalKey ikey;
    ParseInternalKey(entries.front().first, &ikey);
    *smallest = InternalKey(ikey.user_key, kMaxSequenceNumber, kValueTypeForSeek);

    ParseInternalKey(entries.back().first, &ikey);
    *largest = InternalKey(ikey.user_key, 0, kTypeDeletion);
  }

  return Status::OK();
}

// 合并失效段和新段，追加写到文件尾部
Status SegmentCompaction::MergeAndAppend(
    FileMetaData* file,
    const std::vector<uint32_t>& invalid_segment_ids,
    const MergedSegment& incoming_segment,
    SegmentMetaData* new_segment_meta) {

  // 1. 读取失效段的数据
  std::vector<std::pair<std::string, std::string>> invalid_entries;
  Status s = ReadInvalidSegments(file, invalid_segment_ids, &invalid_entries);
  if (!s.ok()) return s;

  // 2. 合并失效段数据和新段数据
  std::vector<std::pair<std::string, std::string>> merged_entries;
  MergeSegmentEntries(invalid_entries, incoming_segment.entries, &merged_entries);

  // 3. 追加写到文件尾部
  std::string filename = TableFileName(dbname_, file->number);
  uint64_t bytes_written = 0;
  InternalKey smallest, largest;

  s = AppendDataToFile(filename, merged_entries, &bytes_written,
                      &smallest, &largest);
  if (!s.ok()) return s;

  // 4. 创建新段元数据
  new_segment_meta->segment_id = file->segments.size();  // 新段 ID
  new_segment_meta->offset = file->file_size;            // 追加在文件尾部
  new_segment_meta->size = bytes_written;
  new_segment_meta->smallest = smallest;
  new_segment_meta->largest = largest;
  new_segment_meta->num_entries = merged_entries.size();
  new_segment_meta->valid = true;

  // 继承热度信息（取平均值或使用传入段的热度）
  new_segment_meta->heat_score = incoming_segment.heat_score;
  new_segment_meta->heat_level = incoming_segment.heat_score >= 700 ? 2 :
                                 incoming_segment.heat_score >= 300 ? 1 : 0;
  new_segment_meta->last_access_time = HeatStatistics::CurrentTime();

  return Status::OK();
}

// 重建段索引（在追加新段后）
Status SegmentCompaction::RebuildSegmentIndex(
    FileMetaData* file,
    uint64_t new_file_size) {

  // 更新文件大小
  file->file_size = new_file_size;

  // TODO: 完整实现需要重写段索引到文件
  //
  // 实现步骤：
  // 1. 打开文件进行追加
  // 2. 构建新的段索引（SegmentIndex）
  // 3. 将段索引序列化并追加到文件尾部
  // 4. 更新段索引的偏移量
  //
  // 伪代码：
  /*
  std::string filename = TableFileName(dbname_, file->number);

  WritableFile* wfile;
  Status s = env_->NewAppendableFile(filename, &wfile);
  if (!s.ok()) return s;

  // 构建段索引
  SegmentIndex segment_index;
  for (const auto& seg : file->segments) {
    if (seg.valid) {  // 只索引有效段
      segment_index.AddSegment(seg);
    }
  }

  // 序列化段索引
  std::string index_data;
  segment_index.EncodeTo(&index_data);

  // 写入段索引
  s = wfile->Append(index_data);
  if (s.ok()) {
    s = wfile->Sync();
  }

  delete wfile;
  */

  return Status::OK();
}

// 将段追加到目标 SSTable
Status SegmentCompaction::AppendSegmentToTable(
    const MergedSegment& incoming_segment,
    FileMetaData* target_file) {

  // 1. 找出与传入段键值范围重叠的段并标记为失效
  std::vector<uint32_t> invalidated_ids;
  MarkOverlappingSegmentsInvalid(
      target_file,
      incoming_segment.smallest,
      incoming_segment.largest,
      &invalidated_ids);

  // 2. 合并失效段和新段，追加写到文件尾部
  SegmentMetaData new_segment;
  Status s = MergeAndAppend(
      target_file,
      invalidated_ids,
      incoming_segment,
      &new_segment);

  if (!s.ok()) return s;

  // 3. 将新段添加到文件的段列表
  target_file->segments.push_back(new_segment);

  // 4. 更新文件大小
  uint64_t new_file_size = target_file->file_size + new_segment.size;

  // 5. 重建段索引
  s = RebuildSegmentIndex(target_file, new_file_size);

  // 6. 检查是否需要全量 GC
  if (s.ok() && NeedsFullCompaction(target_file)) {
    // 标记文件需要全量 compaction（在后台触发）
    // 这里可以设置一个标志或通知调度器
  }

  return s;
}

// 执行全量 compaction（GC 失效段）
Status SegmentCompaction::ExecuteFullCompaction(
    FileMetaData* file,
    int level,
    FileMetaData** new_file) {

  // TODO: 完整实现需要通过 DBImpl 执行
  //
  // 实现步骤：
  // 1. 读取所有有效段的数据
  // 2. 合并并排序所有键值对
  // 3. 创建新的 SSTable 文件（只包含有效数据）
  // 4. 通过 VersionEdit 替换旧文件
  //
  // 伪代码：
  /*
  // 收集所有有效段的数据
  std::vector<std::pair<std::string, std::string>> all_entries;

  Table* table;
  Iterator* iter = versions_->table_cache_->NewIterator(
      ReadOptions(), file->number, file->file_size, &table);

  for (const auto& seg : file->segments) {
    if (!seg.valid) continue;  // 跳过失效段

    // 定位到段的起始位置
    iter->Seek(seg.smallest.Encode());

    // 读取段内所有键值对
    while (iter->Valid()) {
      Slice key = iter->key();
      ParsedInternalKey ikey;
      if (!ParseInternalKey(key, &ikey)) break;

      // 检查是否超出段范围
      if (options_.comparator->Compare(ikey.user_key, seg.largest.user_key()) > 0) {
        break;
      }

      // 跳过删除标记
      if (ikey.type != kTypeDeletion) {
        all_entries.push_back({key.ToString(), iter->value().ToString()});
      }

      iter->Next();
    }
  }

  delete iter;

  // 创建新文件
  uint64_t new_file_number = versions_->NewFileNumber();
  std::string new_filename = TableFileName(dbname_, new_file_number);

  WritableFile* wfile;
  Status s = env_->NewWritableFile(new_filename, &wfile);
  if (!s.ok()) return s;

  TableBuilder* builder = new TableBuilder(options_, wfile);

  // 写入所有有效数据
  for (const auto& entry : all_entries) {
    builder->Add(entry.first, entry.second);
  }

  s = builder->Finish();
  if (s.ok()) {
    s = wfile->Sync();
  }
  if (s.ok()) {
    s = wfile->Close();
  }

  delete wfile;
  uint64_t file_size = builder->FileSize();
  delete builder;

  if (!s.ok()) {
    env_->DeleteFile(new_filename);
    return s;
  }

  // 创建新的 FileMetaData
  *new_file = new FileMetaData();
  (*new_file)->number = new_file_number;
  (*new_file)->file_size = file_size;
  (*new_file)->smallest = file->smallest;
  (*new_file)->largest = file->largest;

  // 注意：新文件的段信息需要从 TableBuilder 获取
  // 这里简化处理

  // 通过 VersionEdit 替换旧文件
  VersionEdit edit;
  edit.DeleteFile(level, file->number);
  edit.AddFile(level, (*new_file)->number, (*new_file)->file_size,
               (*new_file)->smallest, (*new_file)->largest);

  // 应用 VersionEdit（需要在 DBImpl 中持有 mutex）
  // mutex_->Lock();
  // s = versions_->LogAndApply(&edit, mutex_);
  // mutex_->Unlock();
  */

  return Status::OK();
}

}  // namespace leveldb

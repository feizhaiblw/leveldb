// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "table/heat_statistics.h"
#include <ctime>
#include <algorithm>
#include <unordered_map>
#include <mutex>

namespace leveldb {

// Static method definitions
const uint32_t HeatStatistics::kHotReadThreshold;
const uint32_t HeatStatistics::kColdAccessThreshold;
const uint64_t HeatStatistics::kHeatWindowSeconds;

}  // namespace leveldb
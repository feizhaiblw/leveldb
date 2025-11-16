// Copyright (c) 2020 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.
//
// Asynchronous I/O helper for batch read operations

#ifndef STORAGE_LEVELDB_UTIL_AIO_HELPER_H_
#define STORAGE_LEVELDB_UTIL_AIO_HELPER_H_

// Try to use system libaio if available, otherwise use stub
#if __has_include(<libaio.h>)
#include <libaio.h>
#else
#include "util/libaio_stub.h"
#endif

#include <sys/types.h>
#include <unistd.h>

#include <vector>

#include "leveldb/env.h"
#include "leveldb/status.h"

namespace leveldb {

// Helper class for managing Linux AIO operations
// Allows batching multiple read requests and waiting for completion
class AIOContext {
 public:
  // Create an AIO context with max_events concurrent operations
  explicit AIOContext(int max_events = 128);
  ~AIOContext();

  // Add a read request to the batch
  // offset: file offset to read from
  // size: number of bytes to read
  // buffer: destination buffer (must be 512-byte aligned for O_DIRECT)
  // Returns index of this request in the batch
  int SubmitRead(int fd, uint64_t offset, size_t size, char* buffer);

  // Wait for all submitted requests to complete
  // Returns OK on success, or error status
  Status WaitAll();

  // Get result of a specific request
  // request_id: index returned by SubmitRead
  // Returns number of bytes read, or -1 on error
  ssize_t GetResult(int request_id) const;

  // Clear all pending requests
  void Clear();

 private:
  io_context_t ctx_;
  int max_events_;
  std::vector<struct iocb*> iocbs_;
  std::vector<struct io_event> events_;
  int num_submitted_;

  // No copying allowed
  AIOContext(const AIOContext&);
  void operator=(const AIOContext&);
};

// Synchronous fallback: batch reads using pread
// Used when AIO is not available or disabled
class SyncBatchReader {
 public:
  struct ReadRequest {
    uint64_t offset;
    size_t size;
    char* buffer;
  };

  SyncBatchReader() = default;

  // Execute all read requests synchronously
  static Status ExecuteReads(int fd, const std::vector<ReadRequest>& requests);
};

// Utility: Allocate aligned memory for Direct I/O
// size: number of bytes to allocate
// alignment: alignment requirement (typically 512 or 4096)
// Returns allocated buffer, or nullptr on failure
char* AllocateAligned(size_t size, size_t alignment = 4096);

// Utility: Free aligned memory
void FreeAligned(char* buffer);

}  // namespace leveldb

#endif  // STORAGE_LEVELDB_UTIL_AIO_HELPER_H_

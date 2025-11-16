// Copyright (c) 2020 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "util/aio_helper.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

namespace leveldb {

AIOContext::AIOContext(int max_events)
    : max_events_(max_events), num_submitted_(0) {
  memset(&ctx_, 0, sizeof(ctx_));

  int ret = io_setup(max_events, &ctx_);
  if (ret != 0) {
    // Failed to initialize AIO context
    // This is non-fatal; we'll fall back to synchronous I/O
    ctx_ = nullptr;
  }

  iocbs_.reserve(max_events);
  events_.resize(max_events);
}

AIOContext::~AIOContext() {
  // Free all allocated iocb structures
  for (auto* iocb : iocbs_) {
    delete iocb;
  }

  // Destroy the AIO context
  if (ctx_ != nullptr) {
    io_destroy(ctx_);
  }
}

int AIOContext::SubmitRead(int fd, uint64_t offset, size_t size, char* buffer) {
  if (num_submitted_ >= max_events_) {
    // Too many pending requests; wait for current batch first
    WaitAll();
    Clear();
  }

  // Allocate and initialize iocb
  struct iocb* cb = new struct iocb;
  memset(cb, 0, sizeof(*cb));

  cb->aio_fildes = fd;
  cb->aio_lio_opcode = IOCB_CMD_PREAD;
  cb->aio_buf = reinterpret_cast<uint64_t>(buffer);
  cb->aio_nbytes = size;
  cb->aio_offset = offset;

  iocbs_.push_back(cb);
  return num_submitted_++;
}

Status AIOContext::WaitAll() {
  if (num_submitted_ == 0) {
    return Status::OK();
  }

  if (ctx_ == nullptr) {
    // AIO not available; fall back to synchronous reads
    for (int i = 0; i < num_submitted_; ++i) {
      struct iocb* cb = iocbs_[i];
      ssize_t n = pread(cb->aio_fildes,
                        reinterpret_cast<void*>(cb->aio_buf),
                        cb->aio_nbytes,
                        cb->aio_offset);

      events_[i].res = n;
      events_[i].res2 = (n < 0) ? errno : 0;
      events_[i].obj = cb;
    }
    return Status::OK();
  }

  // Submit all pending requests
  struct iocb* cbs[num_submitted_];
  for (int i = 0; i < num_submitted_; ++i) {
    cbs[i] = iocbs_[i];
  }

  int submitted = io_submit(ctx_, num_submitted_, cbs);
  if (submitted < 0) {
    return Status::IOError("io_submit failed", strerror(-submitted));
  }

  // Wait for all requests to complete
  int completed = io_getevents(ctx_, num_submitted_, num_submitted_,
                                events_.data(), nullptr);
  if (completed < num_submitted_) {
    return Status::IOError("io_getevents failed",
                           "completed fewer events than expected");
  }

  // Check for individual request errors
  for (int i = 0; i < completed; ++i) {
    if (events_[i].res < 0) {
      return Status::IOError("AIO read failed", strerror(-events_[i].res));
    }
  }

  return Status::OK();
}

ssize_t AIOContext::GetResult(int request_id) const {
  if (request_id < 0 || request_id >= static_cast<int>(events_.size())) {
    return -1;
  }
  return events_[request_id].res;
}

void AIOContext::Clear() {
  for (auto* iocb : iocbs_) {
    delete iocb;
  }
  iocbs_.clear();
  num_submitted_ = 0;
}

// SyncBatchReader implementation
Status SyncBatchReader::ExecuteReads(int fd,
                                     const std::vector<ReadRequest>& requests) {
  for (const auto& req : requests) {
    ssize_t n = pread(fd, req.buffer, req.size, req.offset);
    if (n < 0) {
      return Status::IOError("pread failed", strerror(errno));
    }
    if (static_cast<size_t>(n) != req.size) {
      return Status::IOError("pread incomplete", "short read");
    }
  }
  return Status::OK();
}

// Aligned memory allocation
char* AllocateAligned(size_t size, size_t alignment) {
  void* ptr = nullptr;
  int ret = posix_memalign(&ptr, alignment, size);
  if (ret != 0) {
    return nullptr;
  }
  return static_cast<char*>(ptr);
}

void FreeAligned(char* buffer) {
  if (buffer != nullptr) {
    free(buffer);
  }
}

}  // namespace leveldb

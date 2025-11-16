// Copyright (c) 2020 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.
//
// Stub implementation of libaio interface when system libaio is not available.
// Falls back to synchronous pread operations.

#ifndef STORAGE_LEVELDB_UTIL_LIBAIO_STUB_H_
#define STORAGE_LEVELDB_UTIL_LIBAIO_STUB_H_

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

typedef struct io_stub_context* io_context_t;

#define IOCB_CMD_PREAD 0

struct iocb {
  int aio_fildes;
  uint16_t aio_lio_opcode;
  uint64_t aio_buf;
  uint64_t aio_nbytes;
  int64_t aio_offset;
};

struct io_event {
  int64_t res;
  int64_t res2;
  struct iocb* obj;
  void* data;
};

struct io_stub_context {
  long nr;
  struct iocb** iocbpp;
};

static inline int io_setup(int maxevents, io_context_t* ctxp) {
  (void)maxevents;
  struct io_stub_context* ctx =
      (struct io_stub_context*)malloc(sizeof(struct io_stub_context));
  if (ctx == NULL) {
    return -ENOMEM;
  }
  ctx->nr = 0;
  ctx->iocbpp = NULL;
  *ctxp = ctx;
  return 0;
}

static inline int io_submit(io_context_t ctx, long nr, struct iocb** iocbpp) {
  if (ctx == NULL) {
    return -EINVAL;
  }
  ctx->nr = nr;
  ctx->iocbpp = iocbpp;
  return (int)nr;
}

static inline int io_getevents(io_context_t ctx, long min_nr, long nr,
                               struct io_event* events,
                               struct timespec* timeout) {
  (void)timeout;
  (void)min_nr;
  if (ctx == NULL || events == NULL) {
    return -EINVAL;
  }
  long handled = 0;
  for (long i = 0; i < ctx->nr && handled < nr; ++i) {
    struct iocb* cb = ctx->iocbpp[i];
    ssize_t r = pread(cb->aio_fildes,
                      reinterpret_cast<void*>(cb->aio_buf),
                      cb->aio_nbytes,
                      cb->aio_offset);
    if (r < 0) {
      events[handled].res = -errno;
    } else {
      events[handled].res = r;
    }
    events[handled].res2 = 0;
    events[handled].obj = cb;
    events[handled].data = NULL;
    ++handled;
  }
  ctx->nr = 0;
  ctx->iocbpp = NULL;
  return (int)handled;
}

static inline int io_destroy(io_context_t ctx) {
  if (ctx != NULL) {
    free(ctx);
  }
  return 0;
}

#endif  // STORAGE_LEVELDB_UTIL_LIBAIO_STUB_H_

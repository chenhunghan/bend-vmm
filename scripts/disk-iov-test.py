#!/usr/bin/env python3
"""Exercise the VMM file and disk transfer helpers without a VM."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "host/hvf.c").read_text()
start = source.index("// Join only consecutive pieces")
helpers = source[start:source.index("// A pack's files", start)]
disk = source[source.index("Term hvf_disk_copy_run("):source.index("// Disk images by layout")]
prelude = r"""
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

// Exercise the macOS write tracking on either build host.
#ifndef __APPLE__
#define __APPLE__ 1
#endif
typedef uint64_t u64, Term;
typedef uint32_t u32;
typedef int Env, IoWork;
#define HVF_MAX_IOVS 1024
#define HVF_MAX_DISKS 1
#define HVF_ERR UINT32_MAX
#define CID(x) 0
static int fd0, hvf_ndisks = 1, hvf_disks_direct[1];
static struct { u32 moved[1], err[1]; } hvf_dshort;
static u64 cap = UINT64_MAX;
static u64 hvf_short_cap(void) { return cap; }
static int hvf_disk(Term d) { return d ? -1 : fd0; }
static u64 hvf_u64(Term hi, Term lo) { return hi << 32 | lo; }

enum { block = 4096, pages = 32, size = pages * block };
static uint8_t ram[size], data[size], marks[size];
static int calls;
static void hvf_wrote(const uint8_t* p, u64 n) {
  assert(p >= ram && p + n <= ram + size);
  if (n) calls++;
  memset(marks + (p - ram), 1, n);
}
static char* io_cbuf(Env e, Term t, u64* nb, int cid) {
  (void)e; (void)t; (void)cid;
  *nb = pages;
  return NULL;
}
static int hvf_iovs(const char* b, u64 nb, uint8_t** addr, u64* len, int max) {
  (void)b;
  assert(nb <= (u64)max);
  for (int i = 0; i < (int)nb; i++) {
    addr[i] = ram + block * i;
    len[i] = block;
  }
  return (int)nb;
}
"""
mock = r"""
static int attempts, failure;
static ssize_t hinted(int fd, const struct iovec* v, int n, off_t off, int flags) {
  assert(flags == 0x80);
  attempts++;
  if (failure) {
    errno = failure;
    if (failure == EINTR) failure = 0;
    return -1;
  }
  return preadv(fd, v, n, off);
}
"""
test = r"""
static void reset(void) {
  memset(marks, 0, size);
  memset(ram, 0xaa, size);
  calls = 0;
}
static void check_prefix(size_t n) {
  for (size_t i = 0; i < size; i++) {
    assert(marks[i] == (i < n));
    assert(ram[i] == (i < n ? data[i] : 0xaa));
  }
}
int main(void) {
  fd0 = open("image", O_CREAT | O_EXCL | O_RDWR, 0600);
  assert(fd0 >= 0);
  for (size_t i = 0; i < size; i++) data[i] = i % 251;
  assert(write(fd0, data, size) == size);
  Term args[5] = {0};
  reset();
  assert(hvf_disk_copy_run(0, args, NULL) == 0);
  check_prefix(size);
  assert(calls == 1);

  reset();
  cap = block + 5;
  assert(hvf_disk_copy_run(0, args, NULL) == HVF_ERR);
  assert(hvf_dshort.moved[0] == cap && !hvf_dshort.err[0]);
  check_prefix(cap);
  reset();
  cap = 0;
  assert(hvf_disk_copy_run(0, args, NULL) == HVF_ERR);
  assert(hvf_dshort.err[0] == EINTR && !hvf_dshort.moved[0]);
  check_prefix(0);
  cap = UINT64_MAX;
  args[3] = size;
  assert(hvf_disk_copy_run(0, args, NULL) == HVF_ERR);
  check_prefix(0);
  args[3] = 0;

  // Test single and vectored pack reads and unsupported hints. An
  // interrupted call retries the hint. A rejection disables it per file.
  uint8_t* spans[] = {ram, ram + 2 * block};
  u64 lengths[] = {block, block};
  int hint = 1;
  failure = EINTR;
  assert(hvf_iov_io(fd0, 0, 0, spans, lengths, 2, 0, &hint) == 2 * block);
  assert(hint && attempts == 2 && !memcmp(ram, data, block));
  assert(!memcmp(ram + 2 * block, data + block, block));
  reset();
  assert(hvf_iov_io(fd0, 0, size - 5, spans, lengths, 1, 0, &hint) == 5);
  assert(hint && !memcmp(ram, data + size - 5, 5) && ram[5] == 0xaa);
  failure = EIO;
  assert(hvf_iov_io(fd0, 0, 0, spans, lengths, 1, 0, &hint) == -1);
  assert(hint && errno == EIO);
  int unsupported[] = {EOPNOTSUPP, ENOSYS, EINVAL, EPERM};
  for (int i = 0; i < 4; i++) {
    attempts = 0;
    hint = 1;
    failure = unsupported[i];
    for (int j = 0; j < 2; j++) {
      reset();
      assert(hvf_iov_io(fd0, 0, 0, spans, lengths, 1, 0, &hint) == block);
      assert(!hint && attempts == 1);
      check_prefix(block);
    }
  }
  puts("PASS pack cache hint, unsupported hosts, interrupted and short reads");

  // Out of order, adjacent, empty, overlapping and repeated segments.
  uint8_t* p[] = {ram + 8, ram, ram + 4, ram + 4, ram + 1, ram + 8};
  u64 len[] = {4, 4, 0, 4, 2, 4};
  assert(hvf_iov_io(fd0, 0, 0, p, len, 6, 0, NULL) == 18);
  const uint8_t result[] = {4, 12, 13, 7, 8, 9, 10, 11, 14, 15, 16, 17};
  assert(!memcmp(ram, result, sizeof result));
  reset();
  assert(hvf_iov_io(-1, 0, 0, p, len, 6, 0, NULL) == -1);
  check_prefix(0);
  assert(hvf_iov_io(fd0, 0, size - 5, p, len, 6, 0, NULL) == 5);
  for (int i = 0; i < size; i++) assert(marks[i] == (!i || (i >= 8 && i < 12)));
  reset();
  assert(hvf_iov_io(fd0, 0, size, p, len, 6, 1, NULL) == 0);
  for (int i = 0; i < size; i++) {
    assert(marks[i] == (i < 12));
    assert(ram[i] == (i < 12 ? 0 : 0xaa));
  }

  reset();
  memcpy(ram, data, size);
  assert(hvf_iov_io(fd0, 1, 0, p, len, 6, 0, NULL) == 18);
  uint8_t saved[18];
  assert(pread(fd0, saved, 18, 0) == 18);
  const uint8_t expect[] = {8,9,10,11,0,1,2,3,4,5,6,7,1,2,8,9,10,11};
  assert(!memcmp(saved, expect, sizeof expect));
  args[1] = 1;
  assert(hvf_disk_copy_run(0, args, NULL) == 0);
  assert(!calls);
  close(fd0);
  puts("PASS disk and file IO, short transfers, EOF, ordering and RAM marks");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "iov.c"
    path.write_text(prelude + mock + "#define HVF_PREADV2 hinted\n" + helpers + disk + test)
    subprocess.run([os.environ.get("CC", "cc"), "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "iov.c", "-o", "iov"], cwd=tmp, check=True)
    subprocess.run(["./iov"], cwd=tmp, check=True)

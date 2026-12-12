#!/usr/bin/env python3
"""Exercise the snapshot RAM writer with private mappings, without a VM."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "host/hvf.c").read_text()
# Compile the actual host implementation without Bend or a hypervisor.
write = source.index("static int hvf_pwrite_all(")
start = source.index("enum { HVF_SAME, HVF_EMPTY, HVF_DATA }")
end = source.index("// What a snapshot being written", start)
punch = source.index("static int hvf_punch(int fd, off_t off, off_t len) {")
prelude = r"""
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
static int hvf_base_fd = -1, hvf_commit_cloned;
static uint64_t hvf_base_off, hvf_ram_size;
static uint8_t *hvf_ram;
static size_t written, short_write, punched, requested;
static int no_punch, interrupt_write, fail_write;
static int native_punch(int fd, off_t off, off_t len);
static int hvf_punch(int fd, off_t off, off_t len) {
  requested += len;
  if (no_punch) { errno = ENOTSUP; return -1; }
  int rc = native_punch(fd, off, len);
  if (!rc) punched += len;
  return rc;
}
static ssize_t counted(int fd, const void *buf, size_t n, off_t off) {
  if (fail_write) { errno = ENOSPC; return -1; }
  if (interrupt_write) { interrupt_write = 0; errno = EINTR; return -1; }
  if (short_write && n > short_write) n = short_write;
  written += n;
  return pwrite(fd, buf, n, off);
}
#define pwrite counted
"""
# Replay a Linux pagemap on either OS. Include one untouched file page,
# an absent page, a swapped page and a changed run spanning two batches.
linux_update = source[source.index("  if (!hvf_ram || hvf_base_fd < 0 || !hvf_base_private)"):]
linux_update = linux_update[:linux_update.index("#endif")]
mock = r"""
typedef uint32_t Term, u32;
static int hvf_base_private, dropped;
static ssize_t page_entries(int fd, uint64_t* entries, size_t n, off_t off) {
  assert(fd == 42);
  size_t page = off / 8 - (uintptr_t)hvf_ram / 4096;
  for (size_t j = 0; j < n / 8; j++, page++) {
    entries[j] = page == 5 ? (5ull << 61) : page == 7 ? 0 :
                 page == 511 ? 1ull << 62 : 1ull << 63;
  }
  return n;
}
#define getpagesize() 4096
#define open(path, flags) 42
#define pread page_entries
#define close(fd) ((void)(fd))
#define madvise(addr, n, how) (dropped++)
static Term update(void) {
"""
test = r"""
}
#undef getpagesize
#undef open
#undef pread
#undef close
#undef madvise
#undef pwrite
static void check(int fd, size_t at) {
  struct stat st;
  assert(fstat(fd, &st) == 0 && (size_t)st.st_size == at + hvf_ram_size);
  uint8_t buf[4096];
  for (size_t i = 0; i < hvf_ram_size; i += sizeof buf) {
    size_t n = hvf_ram_size - i;
    if (n > sizeof buf) n = sizeof buf;
    assert(pread(fd, buf, n, at + i) == (ssize_t)n);
    assert(memcmp(buf, hvf_ram + i, n) == 0);
  }
}

int main(void) {
  size_t pg = getpagesize(), chunk = 65536, n = 32 * chunk;
  assert(pg >= 4096 && chunk % pg == 0);
  int base = open("base", O_CREAT | O_EXCL | O_RDWR, 0600);
  int fd = open("target", O_CREAT | O_EXCL | O_RDWR, 0600);
  assert(base >= 0 && fd >= 0);
  uint8_t data[65536];
  memset(data, 0x55, sizeof data);
  for (size_t i = 0; i < n; i += chunk) {
    assert(write(base, data, chunk) == (ssize_t)chunk);
    assert(write(fd, data, chunk) == (ssize_t)chunk);
  }
  hvf_ram_size = n;
  hvf_ram = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE, base, 0);
  assert(hvf_ram != MAP_FAILED);
  hvf_base_fd = base;
  hvf_commit_cloned = 1;
  for (size_t i = 0; i < n; i += chunk) {
    hvf_ram[i + (i / chunk % (chunk / pg)) * pg] = 0x77;
  }
  assert(hvf_put_ram(fd, 0) == 0);
  check(fd, 0);
  printf("one changed page per chunk: %zu bytes written for %zu bytes RAM\n", written, n);
  assert(written == n / chunk * pg);
  // Once all pages are dirty the writer must handle short writes,
  // including when a run crosses the 1 MiB batching boundary.
  short_write = 9001;
  memset(hvf_ram, 0x44, n);
  written = 0;
  assert(hvf_put_ram(fd, 0) == 0);
  assert(written == n);
  check(fd, 0);
  short_write = 0;
  // Clearing pages must replace inherited bytes, including the last page.
  memset(hvf_ram, 0, chunk);
  memset(hvf_ram + n - pg, 0, pg);
  assert(hvf_put_ram(fd, 0) == 0);
  check(fd, 0);
  // Within each dirty 64 KiB span only the final 4 KiB contains data.
  memset(hvf_ram, 0, n);
  for (size_t i = chunk - 1; i < n; i += chunk) hvf_ram[i] = 0x33;
  written = punched = requested = 0;
  interrupt_write = 1;
  assert(hvf_put_ram(fd, 0) == 0);
  assert(written + punched == n && !interrupt_write);
  assert(requested == n - n / chunk * 4096);
  struct stat st;
  assert(fstat(fd, &st) == 0);
  printf("allocated: %lld bytes\n", (long long)st.st_blocks * 512);
  printf("mixed zero and data: %zu bytes written, %zu punched\n", written, punched);
  check(fd, 0);
  // A filesystem without hole punching must replace stale data too.
  assert(pwrite(fd, data, chunk, 0) == (ssize_t)chunk);
  no_punch = 1;
  short_write = 3001;
  written = 0;
  assert(hvf_put_ram(fd, 0) == 0 && written == n);
  check(fd, 0);
  no_punch = short_write = 0;
  // A different layout must copy unchanged base data too.
  assert(hvf_put_ram(fd, pg) == 0);
  check(fd, pg);
  assert(munmap(hvf_ram, n) == 0);
  hvf_base_fd = -1;
  hvf_commit_cloned = 0;
  assert(ftruncate(fd, 0) == 0);
  hvf_ram = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  assert(hvf_ram != MAP_FAILED);
  memset(hvf_ram, 0x33, 17 * chunk);
  hvf_ram_size = n - 71;
  hvf_ram[hvf_ram_size - 1] = 0x99;
  written = 0;
  assert(hvf_put_ram(fd, 0) == 0);
  assert(written == 17 * chunk + 4096 - 71);
  check(fd, 0);
  assert(munmap(hvf_ram, n) == 0);
  // The Linux private hibernation file is updated in place. Model
  // 513 pages, a nonzero file offset and pre-existing nonzero data.
  hvf_base_fd = fd;
  hvf_base_off = chunk;
  hvf_ram_size = n + 4096;
  hvf_ram = calloc(1, hvf_ram_size);
  assert(hvf_ram);
  for (size_t i = 0; i < hvf_ram_size; i += chunk) {
    size_t k = hvf_ram_size - i < chunk ? hvf_ram_size - i : chunk;
    assert(pwrite(fd, data, k, chunk + i) == (ssize_t)k);
  }
  memset(hvf_ram + 5 * 4096, 0x55, 4096);
  memset(hvf_ram + 7 * 4096, 0x55, 4096);
  hvf_ram[n - 1] = 0x11;
  hvf_ram[n] = 0x22;
  assert(update() == ENOENT && !dropped);
  hvf_base_private = 1;
  fail_write = no_punch = 1;
  assert(update() == ENOSPC && !dropped);
  fail_write = no_punch = 0;
  written = punched = requested = 0;
  assert(!update() && dropped == 1);
  assert(written + punched == hvf_ram_size - 8192);
  assert(requested == hvf_ram_size - 4 * 4096);
  check(fd, chunk);
  free(hvf_ram);
  puts("PASS private hibernation, clean gaps, swapped page and failure recovery");
  puts("PASS incremental, cleared, relocated and fresh RAM");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "ram.c"
    writer = source[write:source.index("\n}", write) + 2]
    hole = source[punch:source.index("\n}", punch) + 2]
    hole = hole.replace("hvf_punch(", "native_punch(")
    path.write_text(prelude + writer + source[start:end] + hole + mock + linux_update + test)
    subprocess.run([os.environ.get("CC", "cc"), "-Wall", "-Wextra", "-Werror",
                    "ram.c", "-o", "ram"], cwd=tmp, check=True)
    subprocess.run(["./ram"], cwd=tmp, check=True)

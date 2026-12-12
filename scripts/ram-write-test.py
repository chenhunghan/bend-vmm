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
static size_t written, short_write;
static ssize_t counted(int fd, const void *buf, size_t n, off_t off) {
  if (short_write && n > short_write) n = short_write;
  written += n;
  return pwrite(fd, buf, n, off);
}
#define pwrite counted
"""
test = r"""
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
  puts("PASS incremental, cleared, relocated and fresh RAM");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "ram.c"
    writer = source[write:source.index("\n}", write) + 2]
    hole = source[punch:source.index("\n}", punch) + 2]
    path.write_text(prelude + writer + source[start:end] + hole + test)
    subprocess.run([os.environ.get("CC", "cc"), "-Wall", "-Wextra", "-Werror",
                    "ram.c", "-o", "ram"], cwd=tmp, check=True)
    subprocess.run(["./ram"], cwd=tmp, check=True)

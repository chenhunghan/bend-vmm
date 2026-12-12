#!/usr/bin/env python3
"""Check balloon batching against a page bitmap without a VM or hypervisor."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "host/hvf.c").read_text()
start = source.index("// A single validated report")
end = source.index("Term hvf_ram_release_run(", start)
limit = next(line for line in source.splitlines() if line.startswith("#define HVF_MAX_IOVS "))
prelude = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
static int hvf_trace;
enum { unit = 4096, units = 1024 };
static uintptr_t base = 0x100000000ULL;
static unsigned char reported[units], dropped[units];
static int calls;
static uintptr_t page;

static void hvf_ram_drop(uint8_t *addr, uint64_t len) {
  uintptr_t a = (uintptr_t)addr;
  assert(a >= base && a + len <= base + units * unit);
  assert(a % page == 0 && len && len % page == 0);
  calls++;
  for (size_t j = 0; j < len; j += unit) {
    size_t i = (a - base + j) / unit;
    assert(!dropped[i]);
    dropped[i] = 1;
  }
}
"""
test = r"""
static uint8_t *hva[HVF_MAX_IOVS];
static u64 lengths[HVF_MAX_IOVS];

static void set(int i, int offset, int count) {
  hva[i] = (uint8_t *)(base + offset * unit);
  lengths[i] = count * unit;
}

static int check(int n, int stride) {
  page = unit * stride;
  memset(reported, 0, sizeof reported);
  memset(dropped, 0, sizeof dropped);
  calls = 0;
  for (int i = 0; i < n; i++) {
    memset(reported + ((uintptr_t)hva[i] - base) / unit, 1, lengths[i] / unit);
  }
  hvf_ram_drop_batch(hva, lengths, n, page);
  int runs = 0, prev = 0;
  for (int i = 0; i < units; i += stride) {
    int full = !memchr(reported + i, 0, stride);
    runs += full && !prev;
    prev = full;
    for (int j = i; j < i + stride; j++) assert(dropped[j] == full);
  }
  assert(calls == runs);
  return calls;
}

int main(void) {
  // Adjacent, out of order, and separated across two reports.
  for (int i = 0; i < 32; i++) set(i, (31 - i) * 4, 4);
  assert(check(32, 4) == 1 && check(32, 16) == 1);
  assert(check(3, 16) == 0);
  set(0, 112, 4);
  assert(check(1, 16) == 0);
  // A single missing 4 KiB piece prevents release of its host page.
  set(0, 0, 23);
  set(1, 24, 24);
  set(2, 0, 16);
  assert(check(3, 16) == 2);
  assert(!dropped[16] && !dropped[31]);
  // Contained duplicates, overlaps, gaps, zero lengths and full capacity.
  srand(42);
  for (int k = 0; k < 128; k++) {
    int n = k == 0 ? HVF_MAX_IOVS : rand() % 64;
    for (int i = 0; i < n; i++) set(i, rand() % (units - 64), rand() % 65);
    for (int stride = 1; stride <= 16; stride *= 4) check(n, stride);
  }
  puts("PASS balloon release on 4, 16 and 64 KiB host pages");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "release.c"
    path.write_text(prelude + limit + "\n" + source[start:end] + test)
    subprocess.run([os.environ.get("CC", "cc"), "-Wall", "-Wextra", "-Werror",
                    "release.c", "-o", "release"], cwd=tmp, check=True)
    subprocess.run(["./release"], cwd=tmp, check=True)

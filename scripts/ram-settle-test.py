#!/usr/bin/env python3
"""Check macOS double-charge tracking across balloon releases without a VM."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "host/hvf.c").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


prelude = r"""
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef __APPLE__
#define __APPLE__ 1
#endif

enum { page = 16384, pages = 201, HVF_ERR = -1 };
typedef uint32_t Term, u32;
typedef int Env, IoWork, vm_prot_t;
typedef uintptr_t mach_vm_address_t;
static uint8_t ram[pages * page], *hvf_ram = ram;
static uint64_t hvf_ram_size = sizeof ram, hvf_ram_base;
static int hvf_trace, fail_unmap, fail_replace, calls;
static unsigned char expected[pages], seen[pages];

#define vmb_unmap(gpa,n) ((void)(gpa), fail_unmap)
#define vmb_map(...) 0
#define madvise(...) ((void)0)
#define MAP_FAILED ((void *)-1)
#define mmap(a,...) (fail_replace ? MAP_FAILED : (a))
#define mach_vm_remap(task,addr,len,...) remap(*(addr), len)
enum { KERN_SUCCESS = 0 };
static int fail_call;
static void hvf_wrote(const uint8_t*, uint64_t);
static int remap(uintptr_t addr, uint64_t len) {
  size_t off = addr - (uintptr_t)hvf_ram;
  assert(off % page == 0 && len && len % page == 0 && off + len <= sizeof ram);
  calls++;
  for (size_t i = off / page; i < (off + len) / page; ++i) {
    assert(!seen[i]);
    seen[i] = 1;
  }
  if (calls == fail_call) {
    // Simulate a device marking a different page of the word taken
    // earlier in this pass. Requeueing the failure must preserve it.
    hvf_wrote(ram + 54 * page, 1);
    return 1;
  }
  return KERN_SUCCESS;
}
"""
test = r"""
static void write_bytes(size_t a, size_t n) {
  hvf_wrote(ram + a, n);
  if (n) memset(expected + a / page, 1, (a + n - 1) / page - a / page + 1);
}
static void release(size_t a, size_t n) {
  hvf_ram_drop(ram + a, n);
  if (!fail_unmap && !fail_replace) {
    for (size_t i = 0; i < pages; ++i)
      if (i * page >= a && (i + 1) * page <= a + n) expected[i] = 0;
  }
}
static void settle(void) {
  int runs = 0, count = 0;
  for (int i = 0; i < pages; ++i) {
    count += expected[i];
    runs += expected[i] && (!i || !expected[i - 1]);
  }
  calls = 0;
  memset(seen, 0, sizeof seen);
  assert(hvf_ram_settle_run(0, NULL, NULL) == (Term)(count * 16));
  assert(calls == runs && !memcmp(seen, expected, sizeof seen));
  memset(expected, 0, sizeof expected);
}
int main(void) {
  _Atomic uint64_t bits[(pages + 63) / 64] = {0};
  hvf_ram_drop(ram, page);
  assert(hvf_ram_settle_run(0, NULL, NULL) == (Term)HVF_ERR);
  hvf_hw = bits;
  for (int i = 0; i < 128; i += 2) {
    write_bytes(i * page, 1);
    release(i * page, page);
  }
  settle();
  assert(calls == 0);
  write_bytes(0, sizeof ram);
  release(63 * page, 130 * page);
  write_bytes(128 * page - 1, 2);
  settle();
  settle();
  write_bytes(0, sizeof ram);
  fail_unmap = 1;
  release(0, page);
  fail_unmap = 0;
  fail_replace = 1;
  release(page, 64 * page);
  fail_replace = 0;
  release(65 * page + 1, 3 * page);
  settle();
  // Only the middle run fails. It crosses two word boundaries.
  hvf_wrote(ram, page);
  write_bytes(62 * page, 71 * page);
  hvf_wrote(ram + 200 * page, page);
  calls = 0;
  memset(seen, 0, sizeof seen);
  fail_call = 2;
  assert(hvf_ram_settle_run(0, NULL, NULL) == 32 && calls == 3);
  fail_call = 0;
  release(63 * page, page);
  expected[54] = 1;
  settle();
  settle();
  // A fully marked word and padding bits in the last word.
  write_bytes(0, sizeof ram);
  bits[3] = UINT64_MAX;
  settle();
  assert(calls == 1);
  for (int i = 0; i < pages; i += 2) write_bytes(i * page, 1);
  settle();
  for (int i = 0; i < pages; ++i) {
    write_bytes(i * page, page);
    settle();
  }
  srand(42);
  for (int j = 0; j < 256; ++j) {
    for (int i = 0; i < 100; ++i) {
      size_t a = rand() % sizeof ram, n = rand() % (sizeof ram - a + 1);
      if (rand() % 2) write_bytes(a, n);
      else release(a, n);
    }
    settle();
  }
  puts("PASS settle skips replaced pages and retries failed remaps and keeps later writes");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "settle.c"
    path.write_text(prelude +
                    section("#define HVF_HW_SHIFT", "static uint64_t hvf_u64") +
                    section("// Hvf.ram_settle()", "// Hvf.ram_kib") +
                    section("static void hvf_ram_drop_locked(", "#else") + test)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-Wno-unused-variable", "-Werror",
                    "-pthread", "settle.c", "-o", "settle"], cwd=tmp, check=True)
    subprocess.run(["./settle"], cwd=tmp, check=True)

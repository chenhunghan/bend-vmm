#!/usr/bin/env python3
"""Exercise the VMM's LAN receive buffers and fragment assembly without a VM."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "host/hvf.c").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


headers = """
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
"""

test = r"""
static uint32_t deliver(const char* from, uint32_t off, uint8_t value) {
  uint32_t total = HVF_LAN_FRAME;
  uint32_t n = total - off < HVF_LAN_PIECE ? total - off : HVF_LAN_PIECE;
  uint8_t* d = hvf_lan.dgram;
  d[0] = 0xff;
  memcpy(d + 4, &total, 4);
  memcpy(d + 8, &off, 4);
  memset(d + 12, value, n);
  return hvf_lan_piece(from, d, 12 + n);
}

int main(void) {
  assert(hvf_lan_io.fd == -1);
  assert(hvf_lan_io.wake[0] == -1 && hvf_lan_io.wake[1] == -1);
  assert(!hvf_lan.held_len && !hvf_lan.part_next);
  for (int i = 0; i < HVF_LAN_PARTS; i++) assert(!hvf_lan.part[i].total);
  assert(!deliver("a", 0, 1));
  assert(!deliver("a", 2 * HVF_LAN_PIECE, 1));
  assert(!deliver("a", HVF_LAN_PIECE, 1));
  for (uint32_t off = 0; off < HVF_LAN_FRAME; off += HVF_LAN_PIECE) {
    for (int i = 0; i < HVF_LAN_PARTS; i++) {
      char name[] = {(char)('a' + i), 0};
      uint32_t got = deliver(name, off, i + 1);
      if (off + HVF_LAN_PIECE < HVF_LAN_FRAME) {
        assert(!got);
      } else {
        assert(got == HVF_LAN_FRAME);
        for (uint32_t j = 0; j < got; j++) assert(hvf_lan.held[j] == i + 1);
      }
    }
  }
  puts("PASS LAN descriptors, startup state and interleaved full-size frames");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "lan.c"
    path.write_text(headers + section("#define HVF_LAN_FRAME", "static int hvf_lan_addr")
                    + section("static uint32_t hvf_lan_piece", "static Term hvf_lan_read") + test)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "lan.c", "-o", "lan"], cwd=tmp, check=True)
    subprocess.run(["./lan"], cwd=tmp, check=True)

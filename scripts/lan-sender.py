"""Test the VMM's connected datagram sender without starting a VM."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
host = (root / "host/hvf.c").read_text()


def section(start, end):
    i = host.index(start)
    return host[i:host.index(end, i)]


with tempfile.TemporaryDirectory() as tmp:
    header = (section("#define HVF_LAN_FRAME ", "// Hvf.lan_open(dir,")
              + section("// A packet to one peer.", "// Hvf.lan_send(name,")
              + section("static uint32_t hvf_lan_piece(", "static Term hvf_lan_read("))
    (Path(tmp) / "sender.h").write_text(header)
    for flags in [["-DMOCK_LAN"]] + ([[]] if sys.platform == "linux" else []):
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-pthread", *flags,
                        "-I", tmp, root / "scripts/lan-sender.c", "-o", "sender"], cwd=tmp, check=True)
        subprocess.run(["./sender"], cwd=tmp, timeout=15, check=True)

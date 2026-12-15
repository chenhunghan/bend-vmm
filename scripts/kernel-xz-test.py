#!/usr/bin/env python3
"""Exercise the direct XZ loader without a VM, including its memory bounds."""
import ctypes
import lzma
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "host/hvf.c").read_text()
start = source.index("static int64_t hvf_unxz(")
end = source.index("// Hvf.load(", start)
with tempfile.TemporaryDirectory() as work:
    lib = Path(work) / "decode.so"
    code = "#include <stdint.h>\n#include <stddef.h>\n#include <dlfcn.h>\n"
    code += source[start:end].removeprefix("static ")
    subprocess.run([os.environ.get("CC", "cc"), "-Wall", "-Werror", "-fPIC",
                    "-shared", "-x", "c", "-", "-ldl", "-o", lib],
                   input=code, text=True, check=True)
    decode = ctypes.CDLL(str(lib)).hvf_unxz
    decode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
    decode.restype = ctypes.c_int64

    def check(data, room, expected=None):
        out = ctypes.create_string_buffer(room + 16)
        out[room:] = b"!" * 16
        got = decode(data, len(data), out, room)
        assert out[room:] == b"!" * 16
        if expected is None:
            assert got == -1, got
        else:
            assert got == len(expected) and out[:got] == expected

    raw = bytes(range(256)) * 300
    size = len(raw)
    stream = lzma.compress(raw, preset=1)
    check(stream, size, raw)
    check(stream, size + 8, raw)
    check(stream, size - 1)
    check(stream, 0)
    check(stream[:-1], size)
    check(stream + b"!", size)
    check(stream * 2, size * 2)
    check(stream[:40] + bytes([stream[40] ^ 1]) + stream[41:], size)
    check(lzma.compress(b""), size)
    # Large dictionary advertised in a small stream.
    check(lzma.compress(raw, filters=[{"id": lzma.FILTER_LZMA2, "dict_size": 64 << 20}]), size)
print("PASS direct kernel XZ decode and bounds")

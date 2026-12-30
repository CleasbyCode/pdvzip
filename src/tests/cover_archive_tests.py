"""Check metadata warnings and descriptor compatibility without launching outputs."""

import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

from linux_extraction_tests import cover_png, indexed_cover_png, png_chunk


class Stream(io.BytesIO):
    def seek(self, *args):
        raise io.UnsupportedOperation("non-seekable ZIP destination")


def exif(order, orientation):
    # IFD0 at offset 12, with a preceding unrelated entry.
    header = (b"II" if order == "<" else b"MM") + struct.pack(order + "HI4xH", 42, 12, 2)
    width = struct.pack(order + "HHII", 0x100, 4, 1, 100)
    tag = struct.pack(order + "HHIH2xI", 0x112, 3, 1, orientation, 0)
    return png_chunk(b"eXIf", header + width + tag)


def animated():
    # The white default image is excluded from the red/green animation.
    header = png_chunk(b"IHDR", struct.pack(">IIBBBBB", 100, 80, 8, 2, 0, 0, 0))

    def frame(rgb):
        return zlib.compress((b"\0" + rgb * 100) * 80)

    data = b"\x89PNG\r\n\x1a\n" + header + png_chunk(b"acTL", struct.pack(">II", 2, 0))
    data += png_chunk(b"IDAT", frame(b"\xff\xff\xff"))
    for i, rgb in enumerate((b"\xff\0\0", b"\0\xff\0")):
        control = struct.pack(">IIIIIHHBB", 2*i, 100, 80, 0, 0, 1, 10, 0, 0)
        data += png_chunk(b"fcTL", control)
        data += png_chunk(b"fdAT", struct.pack(">I", 2*i+1) + frame(rgb))
    return data + png_chunk(b"IEND", b"")


def check(executable, root):
    def run(png, method=zipfile.ZIP_DEFLATED, *, rejected=False):
        stream = Stream()
        with zipfile.ZipFile(stream, "w", compression=method) as archive:
            archive.writestr("notes.txt", "hello")
        (root / "data.zip").write_bytes(stream.getvalue())
        (root / "cover.png").write_bytes(png)
        result = subprocess.run([executable, "cover.png", "data.zip"], cwd=root,
                                capture_output=True, timeout=10, stdin=subprocess.DEVNULL)
        outputs = list(root.glob("pzip_*.png"))
        if rejected:
            assert result.returncode == 1 and not outputs, result
        else:
            assert result.returncode == 0 and len(outputs) == 1, result
            with zipfile.ZipFile(outputs[0]) as archive:
                assert archive.read("notes.txt") == b"hello"
            outputs[0].unlink()
        return result.stderr

    plain = cover_png()
    for order in ("<", ">"):
        for orientation in range(1, 9):
            chunk = exif(order, orientation)
            png = plain[:33] + chunk + plain[33:] if order == "<" else plain[:-12] + chunk + plain[-12:]
            assert (b"EXIF orientation" in run(png)) == (orientation != 1)
    for malformed in (b"", b"II*\0\xff\xff\xff\xff", b"MM\0*\0\0\0\x08\0\x01"):
        assert not run(plain[:33] + png_chunk(b"eXIf", malformed) + plain[33:])
    indexed = indexed_cover_png(100, 100)
    assert b"EXIF orientation" in run(indexed[:33] + exif("<", 6) + indexed[33:])
    apng = animated()
    warnings = run(apng[:33] + exif(">", 8) + apng[33:])
    assert b"default APNG image" in warnings and b"EXIF orientation" in warnings
    assert b"Streamed Stored entry 1" in run(plain, zipfile.ZIP_STORED, rejected=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check(Path(sys.argv[1]).resolve(), Path(directory))

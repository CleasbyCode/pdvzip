"""Warm-cache CLI benchmarks. Run with --help for usage. Outputs are never launched."""

import argparse
import hashlib
from pathlib import Path
import random
import statistics
import struct
import subprocess
import tempfile
import time
import zipfile
import zlib


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def cover(width, height, depth=8, adam=False):
    header = struct.pack(">IIBBBBB", width, height, depth, 6 if adam else 3, 0, 0, int(adam))
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
    compressor = zlib.compressobj(4)
    parts = []
    if adam:
        # Maximum RGBA image. Different pass colours exercise reconstruction.
        for i, (dx, dy) in enumerate(((8, 8), (8, 8), (4, 8), (4, 4), (2, 4), (2, 2), (1, 2))):
            row = b"\0" + bytes((i, 23, 57, 255)) * (width // dx)
            for _ in range(height // dy):
                parts.append(compressor.compress(row))
    else:
        png += chunk(b"PLTE", b"".join(bytes([i]) * 3 for i in range(1 << depth)))
        size = (width * depth + 7) // 8
        row = b"\0" + (bytes(range(256)) * ((size + 255) // 256))[:size]
        for _ in range(height):
            parts.append(compressor.compress(row))
    return png + chunk(b"IDAT", b"".join(parts) + compressor.flush()) + chunk(b"IEND", b"")


def fixtures(root):
    cases = []
    for name, args in (("small", (128, 128)), ("adam7", (4096, 4096, 8, True)),
                       ("resize", (3880, 4096)), ("packed", (3881, 4095, 4))):
        (root / (name + ".png")).write_bytes(cover(*args))
        cases.append((name, name + ".png", "tiny.zip"))
    with zipfile.ZipFile(root / "tiny.zip", "w") as archive:
        archive.writestr("notes.txt", b"hello")
    ids = list(range(40000))
    for name in ("ordered", "shuffled"):
        if name == "shuffled":
            random.Random(42).shuffle(ids)
        with zipfile.ZipFile(root / (name + ".zip"), "w") as archive:
            for i in ids:
                archive.writestr(f"file{i:05}.txt", b"x" * 64)
        cases.append((name, "small.png", name + ".zip"))
    with zipfile.ZipFile(root / "uneven.zip", "w") as archive:
        with archive.open("large.dat", "w") as member:
            block = b"a" * (1 << 20)
            for _ in range(64):
                member.write(block)
        archive.writestr("notes.txt", b"hello")
    cases.append(("uneven", "small.png", "uneven.zip"))
    return cases


def measure(root, executable, image, archive, extra):
    start = time.perf_counter_ns()
    result = subprocess.run([executable, image, archive, *extra], cwd=root,
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=120)
    elapsed = (time.perf_counter_ns() - start) / 1e6
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors="replace"))
    output, = root.glob("pzip_*.png")
    with output.open("rb") as f:
        digest = hashlib.sha256()
        for block in iter(lambda: f.read(1 << 20), b""):
            digest.update(block)
    output.unlink()
    return elapsed, digest.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path, help="previous binary of the same variant for byte comparison")
    parser.add_argument("--web", action="store_true", help="supply the web argument files")
    parser.add_argument("--runs", type=int, default=7, help="timed runs per case after one warm-up")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    binaries = [args.binary.resolve(strict=True)]
    if args.baseline:
        binaries.insert(0, args.baseline.resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="pdvzip-bench-") as tmp:
        root = Path(tmp)
        (root / "empty.txt").touch()
        extra = ["empty.txt", "empty.txt"] if args.web else []
        print("Median wall time in ms", *binaries, sep="\t")
        for case, image, archive in fixtures(root):
            samples = [[] for _ in binaries]
            expected = None
            for trial in range(args.runs + 1):
                order = range(len(binaries))
                for i in reversed(order) if trial % 2 else order:
                    elapsed, digest = measure(root, binaries[i], image, archive, extra)
                    if expected is None:
                        expected = digest
                    if digest != expected:
                        raise RuntimeError(f"{case} output changed for {binaries[i]}")
                    if trial:
                        samples[i].append(elapsed)
            print(case, *(f"{statistics.median(times):.2f}" for times in samples), sep="\t", flush=True)


if __name__ == "__main__":
    main()

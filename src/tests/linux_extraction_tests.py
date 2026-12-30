#!/usr/bin/env python3
"""Run Linux extraction regressions against a built pdvzip executable.

Usage: python3 tests/linux_extraction_tests.py /path/to/pdvzip
All generated archives, programs, and output files live in temporary directories.
"""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib


def png_chunk(name, data):
    return (struct.pack(">I", len(data)) + name + data
            + struct.pack(">I", zlib.crc32(name + data)))


def cover_png():
    # More than 256 colors keeps this fixture in truecolor mode.
    pixels = b"".join(
        b"\0" + b"".join(bytes((x, y, (x + y) % 256)) for x in range(100))
        for y in range(100)
    )
    return (b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 100, 100, 8, 2, 0, 0, 0))
            + png_chunk(b"IDAT", zlib.compress(pixels))
            + png_chunk(b"IEND", b""))


def indexed_cover_png(width, height):
    # Keep an explicit 8-bit indexed IHDR to exercise its binary shell prefix.
    pixels = (b"\0" * (width + 1)) * height
    return (b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0))
            + png_chunk(b"PLTE", b"\0\0\0\xff\xff\xff")
            + png_chunk(b"IDAT", zlib.compress(pixels))
            + png_chunk(b"IEND", b""))


def command_stub(directory, name, text):
    path = directory / name
    path.write_text("#!/bin/sh\n" + text)
    path.chmod(0o700)


def extraction_directory(filename):
    stem = filename.rsplit(".", 1)[0] if "." in filename else filename
    return filename + "_files" if stem in ("", ".", "..", filename) else stem


def check_case(executable, *, filename="bundle.png", collision=None,
               invocation="relative", handler="python", failure=None, status=0,
               cover_image=None, linux_arguments="", expected_arguments=None,
               member_path=None, shell="bash", decoy_files=None,
               ambient_env=None, clear_status=0, viewer_status=0,
               available_apps=None, retry_after_failure=False, unix_mode=None, run_umask=-1, broken_pipe=False,
               prompt_stdout_mode=None, extra_members=None, made_by=None, cover_note=None):
    with tempfile.TemporaryDirectory(prefix="pdvzip-linux-extract-") as temporary:
        root = Path(temporary)
        source_dir = root / "source"
        source_dir.mkdir()
        run_dir = source_dir
        if invocation in ("absolute", "relative-remote"):
            run_dir = root / "run"
            run_dir.mkdir()

        cover = root / "cover.png"
        cover.write_bytes(cover_png() if cover_image is None else cover_image)
        archive = root / ("input.jar" if handler == "jar" else "input.zip")
        contents = {}
        if handler in ("python", "executable"):
            argument_capture = (
                "import json, sys\n"
                "Path('arguments.json').write_text(json.dumps(sys.argv[1:]))\n"
                if expected_arguments is not None else ""
            )
            program_name = member_path or ("main.py" if handler == "python" else "runner")
            contents[program_name] = (
                ("#!/usr/bin/env python3\n" if handler == "executable" else "")
                + "from pathlib import Path\n"
                "Path('launched.txt').write_text('launched')\n"
                + argument_capture
                + f"raise SystemExit({status})\n"
            ).encode()
        elif handler == "folder":
            contents["docs/"] = b""
            contents["docs/readme.txt"] = b"folder fixture\n"
        elif handler == "media":
            contents["movie.mp4"] = b"media handler fixture\n"
        elif handler == "pdf":
            contents["document.pdf"] = b"%PDF-1.4\n"
        elif handler == "windows":
            contents["program.exe"] = b"extraction-only fixture on Linux\n"
        elif handler == "jar":
            contents["META-INF/MANIFEST.MF"] = b"Manifest-Version: 1.0\r\nMain-Class: App\r\n\r\n"
        elif handler == "unknown":
            contents["notes.xyz"] = b"generic file fixture\n"
        else:
            raise AssertionError("unknown test handler")

        member_bytes = b"ordinary archive member, not the source polyglot\n"
        if collision == "file":
            contents[filename] = member_bytes
        elif collision == "directory":
            contents[filename + "/"] = b""
            contents[filename + "/child.txt"] = member_bytes
        contents.update(extra_members or {})
        contents["later.txt"] = b"entry following any filename collision\n"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_STORED) as zipped:
            for name, data in contents.items():
                zipped.writestr(name, data)
            if unix_mode is not None:
                # writestr replaces zero attributes; the central directory is
                # written on close, so set them here.
                for info in zipped.infolist():
                    info.create_system = 3
                    info.external_attr = unix_mode << 16
            if made_by is not None:
                for info in zipped.infolist():
                    info.create_system, info.create_version = made_by
                    info.external_attr = 0x20

        if prompt_stdout_mode is not None:
            cmd = [str(executable), str(cover), str(archive)]
            if prompt_stdout_mode in ("broken-pipe", "dev-full"):
                if prompt_stdout_mode == "broken-pipe":
                    reader, writer = os.pipe()
                    os.close(reader)
                    out_file = os.fdopen(writer, "wb")
                else:
                    out_file = open("/dev/full", "wb")
                with out_file:
                    # Keep stdin open with no input; prompt failure must exit immediately instead of blocking.
                    proc = subprocess.Popen(
                        cmd, cwd=source_dir, stdin=subprocess.PIPE, stdout=out_file, stderr=subprocess.PIPE
                    )
                    try:
                        try:
                            proc.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            proc.wait()
                            raise AssertionError(f"CLI blocked waiting for stdin on {prompt_stdout_mode} prompt")
                        err = proc.stderr.read() if proc.stderr is not None else b""
                    finally:
                        if proc.stdin is not None:
                            proc.stdin.close()
                        if proc.stderr is not None:
                            proc.stderr.close()
                assert proc.returncode == 1, f"expected failure exit on {prompt_stdout_mode}, got {proc.returncode}"
                assert b"Output Error:" in err, f"missing output error diagnostic: {err!r}"
                assert not list(source_dir.glob("pzip_*.png")), "failed prompt must not create output"
                return
            if prompt_stdout_mode == "closed":
                # Deliberately closed stdout (>&-) should keep prompting and succeed.
                def close_stdout():
                    os.close(1)
                proc = subprocess.run(
                    cmd, cwd=source_dir, input=b"\n\n", stderr=subprocess.PIPE,
                    preexec_fn=close_stdout, timeout=10,
                )
                assert proc.returncode == 0, f"closed stdout prompt failed: {proc.stderr!r}"
                published = list(source_dir.glob("pzip_*.png"))
                assert len(published) == 1, "closed stdout prompt did not create output"
                with zipfile.ZipFile(published[0]) as output:
                    assert output.testzip() is None
                return
            raise AssertionError(f"unknown prompt_stdout_mode: {prompt_stdout_mode}")

        built = subprocess.run(
            [str(executable), str(cover), str(archive)], cwd=source_dir,
            input=(linux_arguments + "\n\n").encode(), capture_output=True, timeout=20,
        )
        assert built.returncode == 0, f"creation failed: {built.stderr!r}"
        note = [line for line in built.stdout.splitlines() if b"Note: " in line]
        assert note == ([cover_note] if cover_note else []), f"unexpected notes: {note!r}"
        generated = list(source_dir.glob("pjar_*.png" if handler == "jar" else "pzip_*.png"))
        assert len(generated) == 1, "expected one generated polyglot"
        if broken_pipe:
            # Close the read end before spawning so EPIPE is deterministic.
            reader, writer = os.pipe()
            os.close(reader)
            with os.fdopen(writer, "wb") as pipe:
                failed = subprocess.run(built.args, cwd=root, stdin=subprocess.DEVNULL,
                                        stdout=pipe, stderr=subprocess.PIPE, timeout=20)
            published, = root.glob("pzip_*.png")
            assert failed.returncode == 1 and published.name.encode() in failed.stderr, failed
            with zipfile.ZipFile(published) as output:
                assert output.testzip() is None
            return
        original = generated[0].read_bytes()
        source = source_dir / filename
        generated[0].rename(source)
        for decoy_name in decoy_files or ():
            with zipfile.ZipFile(source_dir / decoy_name, "w", compression=zipfile.ZIP_STORED) as decoy_zip:
                decoy_zip.writestr("decoy.txt", b"DECOY")
        destination = run_dir / extraction_directory(filename)

        mocks = root / "commands"
        mocks.mkdir()
        command_stub(mocks, "clear", f"exit {clear_status}\n")
        if handler == "jar":
            command_stub(
                mocks,
                "java",
                f"'{sys.executable}' -c "
                "'import json, pathlib, sys; pathlib.Path(\"java_argv.json\").write_text(json.dumps(sys.argv[1:]))' \"$@\"\n"
                f"exit {status}\n",
            )
        apps_to_stub = ("xdg-open", "mpv", "evince") if available_apps is None else available_apps
        for name in apps_to_stub:
            command_stub(mocks, name, f"printf '%s\\n' \"$@\" > opened.txt\nexit {viewer_status}\n")
        if failure == "unzip":
            command_stub(mocks, "unzip", "exit 9\n")
        elif failure == "unzip-partial":
            command_stub(
                mocks,
                "unzip",
                'dest=""\n'
                'while [ $# -gt 0 ]; do\n'
                '  if [ "$1" = "-d" ]; then dest=$2; shift 2; continue; fi\n'
                '  shift\n'
                'done\n'
                'printf "partial\\n" > "$dest/partial.txt"\n'
                'exit 50\n',
            )
        elif failure == "chmod":
            command_stub(mocks, "chmod", "exit 13\n")
        elif failure == "move":
            command_stub(mocks, "mv", "exit 13\n")
        elif failure == "existing-directory":
            destination.mkdir()
            (destination / "keep.txt").write_bytes(b"pre-existing file\n")
        elif failure == "existing-empty-directory":
            destination.mkdir()

        environment = os.environ.copy()
        if available_apps is not None:
            # Build a minimal PATH containing only core extraction utilities so
            # host-installed viewers/players cannot satisfy the missing-app check.
            for tool in ("sh", "bash", "mkdir", "rmdir", "mv", "chmod", "unzip", "python3"):
                if (mocks / tool).exists():
                    continue
                for base in os.defpath.split(os.pathsep):
                    candidate = Path(base) / tool
                    if candidate.is_file() and os.access(candidate, os.X_OK):
                        (mocks / tool).symlink_to(candidate)
                        break
            environment["PATH"] = str(mocks)
        else:
            environment["PATH"] = str(mocks) + os.pathsep + os.defpath
        environment["TERM"] = "dumb"
        for variable in ("UNZIP", "UNZIPOPT", "BASH_ENV", "ENV"):
            environment.pop(variable, None)
        if ambient_env:
            environment.update(ambient_env)
        if invocation == "absolute":
            script_path = str(source)
        elif invocation == "relative-remote":
            script_path = os.path.relpath(source, run_dir)
        elif invocation == "bare":
            script_path = filename
        else:
            script_path = "./" + filename
        result = subprocess.run(
            [shell, "--", script_path], cwd=run_dir, env=environment, umask=run_umask,
            capture_output=True, timeout=10,
        )

        if failure:
            assert result.returncode != 0, "failed preparation must not launch the payload"
            assert source.exists() and source.read_bytes() == original, "failure lost the original polyglot"
            assert not (destination / "launched.txt").exists(), "payload ran after preparation failed"
            if failure == "chmod":
                assert result.returncode == 13, result
            elif failure == "existing-directory":
                assert list(destination.iterdir()) == [destination / "keep.txt"]
                assert (destination / "keep.txt").read_bytes() == b"pre-existing file\n"
            elif failure == "existing-empty-directory":
                assert destination.is_dir(), "pre-existing empty directory must not be removed"
                assert list(destination.iterdir()) == []
            elif failure == "unzip":
                assert result.returncode == 9, f"expected unzip status 9, got {result.returncode}"
                assert not destination.exists(), "empty directory created by failed unzip should be removed"
                if retry_after_failure:
                    (mocks / "unzip").unlink()
                    retry = subprocess.run(
                        [shell, "--", script_path], cwd=run_dir, env=environment,
                        capture_output=True, timeout=10,
                    )
                    assert retry.returncode == status, f"retry after failed unzip failed: {retry.stderr!r}"
                    assert (destination / "launched.txt").read_text() == "launched", "retry did not launch payload"
            elif failure == "unzip-partial":
                assert result.returncode == 50, f"expected partial unzip status 50, got {result.returncode}"
                assert (destination / "partial.txt").read_text() == "partial\n", "partial file must be preserved"
                assert b"partial files remain" in result.stderr, f"missing recovery diagnostic: {result.stderr!r}"
            return

        if available_apps == ():
            assert result.returncode == 127, f"expected status 127 when no app is available, got {result.returncode}"
            assert b"pdvzip:" in result.stderr, f"missing unavailable-app diagnostic: {result.stderr!r}"
            return

        if handler == "jar":
            assert result.returncode == status, (
                f"unexpected JAR execution status {result.returncode}, expected {status}: {result.stderr!r}"
            )
            java_argv = json.loads((run_dir / "java_argv.json").read_text())
            expected_jar_path = ("./" + script_path) if script_path.startswith(("-", "@")) else script_path
            assert java_argv[:2] == ["-jar", expected_jar_path], (
                f"expected java -jar {expected_jar_path!r}, got {java_argv!r}"
            )
            assert (run_dir / java_argv[1]).resolve() == source.resolve(), "JAR target resolved to wrong file"
            if expected_arguments is not None:
                assert java_argv[2:] == expected_arguments, (
                    f"expected JAR arguments {expected_arguments!r}, got {java_argv[2:]!r}"
                )
            return

        if handler in ("python", "executable"):
            expected_status = status
        elif handler in ("folder", "media", "pdf", "unknown"):
            expected_status = viewer_status
        else:
            expected_status = 0
        assert result.returncode == expected_status, (
            f"unexpected execution status {result.returncode}, expected {expected_status}: {result.stderr!r}"
        )
        assert (destination.stat().st_mode & 0o777) == 0o700, (
            f"extraction directory mode is {destination.stat().st_mode & 0o777:04o}, expected 0700"
        )
        if cover_image is not None:
            assert b"#" not in original[16:24] + original[29:33], "comment byte survived in IHDR"
            width, height = struct.unpack(">II", original[16:24])
            input_width, input_height = struct.unpack(">II", cover_image[16:24])
            assert 68 <= width <= input_width and 68 <= height <= input_height, "invalid resized dimensions"
            assert original[24:29] == cover_image[24:29], "indexed PNG format changed"
            assert struct.unpack(">I", original[29:33])[0] == zlib.crc32(original[12:29]), "invalid IHDR CRC"
        for name, data in contents.items():
            extracted = destination / name
            if name.endswith("/"):
                assert extracted.is_dir(), f"missing extracted directory: {name}"
            else:
                assert extracted.read_bytes() == data, f"archive member changed: {name}"
        if collision:
            assert source.exists(), "colliding member removed the original polyglot"
            assert source.read_bytes() == original, "colliding member changed the original polyglot"
        else:
            assert not source.exists(), "normal extraction should move the source into its folder"
            assert (destination / filename).read_bytes() == original, "moved polyglot changed"
        assert not (destination / "decoy.txt").exists(), "unzip matched a sibling decoy archive"
        if handler in ("python", "executable"):
            assert (destination / "launched.txt").read_text() == "launched", "program payload did not run"
            assert not (destination / "opened.txt").exists(), "program was opened instead of executed"
            if expected_arguments is not None:
                actual_arguments = json.loads((destination / "arguments.json").read_text())
                assert actual_arguments == expected_arguments, (
                    f"expected arguments {expected_arguments!r}, got {actual_arguments!r}"
                )
                assert not list(root.rglob("ARGUMENT_SENTINEL")), "argument text executed as a shell command"
        elif handler in ("folder", "media", "pdf", "unknown"):
            expected_item = {
                "folder": "./docs/",
                "media": "./movie.mp4",
                "pdf": "./document.pdf",
                "unknown": "./notes.xyz",
            }[handler]
            assert expected_item in (destination / "opened.txt").read_text().splitlines(), "wrong item launched"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=lambda value: Path(value).resolve(strict=True))
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--collision-only", action="store_true", help="run the original regression alone")
    selection.add_argument("--header-only", action="store_true", help="run PNG-header comment regressions alone")
    selection.add_argument("--arguments-only", action="store_true", help="run Linux argument regressions alone")
    selection.add_argument("--classification-only", action="store_true", help="run extensionless program regressions alone")
    args = parser.parse_args()
    run_all = not (args.collision_only or args.header_only or args.arguments_only or args.classification_only)
    cases = [("file collision", {"collision": "file"})] if run_all or args.collision_only else []
    if run_all:
        cases += [
            ("directory collision", {"collision": "directory"}),
            ("normal extraction", {}),
            ("broken output pipe", {"handler": "unknown", "broken_pipe": True}),
            ("broken output pipe fails prompt without blocking", {"handler": "python", "prompt_stdout_mode": "broken-pipe"}),
            ("/dev/full stdout fails prompt without blocking", {"handler": "python", "prompt_stdout_mode": "dev-full"}),
            ("deliberately closed stdout still prompts and succeeds", {"handler": "python", "prompt_stdout_mode": "closed"}),
            ("permission repair failure", {"failure": "chmod"}),
            ("owner execute masked", {"handler": "executable", "unix_mode": 0o600, "run_umask": 0o111}),
            ("payload exit status", {"collision": "file", "status": 23}),
            ("absolute source", {"invocation": "absolute", "collision": "file"}),
            ("relative source from another directory", {"invocation": "relative-remote"}),
            ("spaces in source name", {"filename": "bundle with spaces.png", "collision": "file"}),
            ("leading dash in source name", {"filename": "-bundle.png", "invocation": "bare", "collision": "file"}),
            ("extensionless source", {"filename": "bundle", "collision": "file"}),
            ("dotfile source", {"filename": ".png", "collision": "file"}),
            ("folder handler", {"handler": "folder", "collision": "file"}),
            ("media handler", {"handler": "media", "collision": "file"}),
            ("extraction-only handler", {"handler": "windows", "collision": "file"}),
            ("unzip failure", {"failure": "unzip", "retry_after_failure": True}),
            ("partial unzip failure preserves files and diagnoses", {"failure": "unzip-partial"}),
            ("move failure", {"failure": "move"}),
            ("existing extraction directory", {"failure": "existing-directory"}),
            ("existing empty extraction directory preserved", {"failure": "existing-empty-directory"}),
            ("extraction-only succeeds when clear fails", {"handler": "windows", "clear_status": 1, "shell": "sh"}),
            ("folder handler preserves xdg-open exit status", {"handler": "folder", "viewer_status": 23, "clear_status": 0, "shell": "sh"}),
            ("pdf fallback preserves firefox exit status", {"handler": "pdf", "available_apps": ("firefox",), "viewer_status": 23, "clear_status": 0, "shell": "sh"}),
            ("media handler reports missing players", {"handler": "media", "available_apps": (), "shell": "sh"}),
            ("pdf handler reports missing viewers", {"handler": "pdf", "available_apps": (), "shell": "sh"}),
            ("folder handler reports missing xdg-open", {"handler": "folder", "available_apps": (), "shell": "sh"}),
            ("unknown handler preserves xdg-open status", {"handler": "unknown", "viewer_status": 23, "clear_status": 1, "shell": "sh"}),
            ("unknown handler reports missing xdg-open", {"handler": "unknown", "available_apps": (), "shell": "sh"}),
            ("POSIX sh normal extraction", {"shell": "sh"}),
            ("script without recorded permissions", {"unix_mode": 0}),
            ("percent signs in the launched path", {"shell": "sh", "member_path": "50%/a%~z %PATH%.py"}),
            ("program without owner read permission", {"handler": "executable", "member_path": "pkg/runner", "unix_mode": 0o044, "shell": "sh"}),
            ("directory without recorded permissions", {"handler": "folder", "unix_mode": 0}),
            ("POSIX sh leading dash in source name", {"shell": "sh", "filename": "-bundle.png", "invocation": "bare", "collision": "file"}),
            ("POSIX sh media handler", {"shell": "sh", "handler": "media", "collision": "file"}),
            ("POSIX sh pdf handler", {"shell": "sh", "handler": "pdf", "collision": "file"}),
            ("wildcard brackets in source name", {"shell": "sh", "filename": "bundle_[1].png", "decoy_files": ["bundle_1.png"]}),
            ("wildcard asterisk in source name", {"shell": "sh", "filename": "bundle_*a.png", "decoy_files": ["bundle_xa.png"]}),
            ("wildcard question mark in source name", {"shell": "sh", "filename": "bundle_?a.png", "decoy_files": ["bundle_xa.png"]}),
            ("leading dash and wildcard brackets", {"shell": "sh", "filename": "-bundle_[1].png", "invocation": "bare", "decoy_files": ["-bundle_1.png"]}),
            ("ambient UNZIP and UNZIPOPT ignored", {"shell": "sh", "handler": "executable", "member_path": "pkg/runner", "ambient_env": {"UNZIP": "-l", "UNZIPOPT": "-j"}}),
            ("JAR leading dash in bare filename (sh)", {"shell": "sh", "handler": "jar", "filename": "-app.png", "invocation": "bare", "status": 17, "linux_arguments": 'hello "two words"', "expected_arguments": ["hello", "two words"]}),
            ("JAR leading dash in bare filename (bash)", {"shell": "bash", "handler": "jar", "filename": "-app.png", "invocation": "bare", "status": 17, "linux_arguments": "hello", "expected_arguments": ["hello"]}),
            ("JAR leading at-sign in bare filename (sh)", {"shell": "sh", "handler": "jar", "filename": "@app.png", "invocation": "bare", "status": 19, "decoy_files": ["app.png"], "linux_arguments": "--flag", "expected_arguments": ["--flag"]}),
            ("JAR leading at-sign in bare filename (bash)", {"shell": "bash", "handler": "jar", "filename": "@app.png", "invocation": "bare", "status": 19, "decoy_files": ["app.png"], "linux_arguments": "--flag", "expected_arguments": ["--flag"]}),
        ]
    if run_all or args.header_only:
        # Each fixture has newline/# in the named field and no metacharacter
        # caught by the old check, so Bash previously skipped the Linux branch.
        cases += [
            ("comment byte in PNG width", {"cover_image": indexed_cover_png(2595, 69)}),
            ("comment byte in PNG height", {"cover_image": indexed_cover_png(69, 2595)}),
            ("comment byte in PNG CRC", {"cover_image": indexed_cover_png(102, 518)}),
        ]
    if run_all or args.arguments_only:
        cases += [
            ("double-quoted Windows path", {
                "linux_arguments": r'"C:\Users\nick"',
                "expected_arguments": [r"C:\Users\nick"],
            }),
            ("double-quoted regular expression", {
                "linux_arguments": r'"\d+\.txt"',
                "expected_arguments": [r"\d+\.txt"],
            }),
            ("ordinary backslashes inside double quotes", {
                "linux_arguments": '"a\\ b" "c\\\'d"',
                "expected_arguments": ["a\\ b", "c\\'d"],
            }),
            ("special escapes inside double quotes", {
                "linux_arguments": r'"\$" "\`" "\"" "\\"',
                "expected_arguments": ["$", "`", '"', "\\"],
            }),
            ("empty arguments and mixed quoted segments", {
                "linux_arguments": '"" \'\' pre"C:\\Users\\nick"\' tail\'',
                "expected_arguments": ["", "", "preC:\\Users\\nick tail"],
            }),
            ("single-quoted backslash control", {
                "linux_arguments": "'C:\\Users\\nick' '\\$\\`\\\"\\\\'",
                "expected_arguments": [r"C:\Users\nick", '\\$\\`\\"\\\\'],
            }),
            ("unquoted escape control", {
                "linux_arguments": r'one\ two \$ \` \" \\ \q',
                "expected_arguments": ["one two", "$", "`", '"', "\\", "q"],
            }),
            ("quoted shell syntax stays literal", {
                "linux_arguments": '"$(touch ARGUMENT_SENTINEL)" "`touch ARGUMENT_SENTINEL`" '
                                   '"$HOME" "; touch ARGUMENT_SENTINEL" "a|b&c>d<e#f*?"',
                "expected_arguments": ["$(touch ARGUMENT_SENTINEL)", "`touch ARGUMENT_SENTINEL`",
                                       "$HOME", "; touch ARGUMENT_SENTINEL", "a|b&c>d<e#f*?"],
            }),
        ]
    if run_all:
        for tail, amount in ((b"\0", b"1 byte"), (b"PK\x05\x06" + bytes(1230), b"1,234 bytes")):
            cases.append((f"cover with {amount.decode()} after IEND", {
                "cover_image": cover_png() + tail,
                "cover_note": b"Note: Removed " + amount + b" of trailing data from the cover image.",
            }))
    if run_all:
        # UnZip applies its OEM table to names from these creators, even with
        # the UTF-8 flag, turning the second name into the first.
        for made_by in ((0, 20), (0, 63), (6, 20), (11, 50)):
            cases.append((f"non-ASCII name from creator {made_by} keeps its name", {
                "member_path": "++.py", "made_by": made_by,
                "extra_members": {"\u00fb.py": b"raise SystemExit('wrong program ran')\n"},
            }))
    if run_all or args.classification_only:
        cases += [
            ("extensionless program at archive root", {
                "handler": "executable", "member_path": "runner",
            }),
            ("extensionless program in undotted directory", {
                "handler": "executable", "member_path": "pkg/runner",
            }),
            ("extensionless program in dotted directory", {
                "handler": "executable", "member_path": "pkg.v1/runner", "status": 23,
                "linux_arguments": "--flag 'two words'", "expected_arguments": ["--flag", "two words"],
            }),
            ("extensionless program in nested dotted directories with spaces", {
                "handler": "executable", "member_path": "release.v2/pkg.v1 with spaces/runner",
                "linux_arguments": "--flag 'two words'", "expected_arguments": ["--flag", "two words"],
            }),
        ]
    failures = 0
    for label, options in cases:
        try:
            check_case(args.executable, **options)
            print("PASS:", label)
        except (AssertionError, OSError, subprocess.SubprocessError) as error:
            failures += 1
            print("FAIL:", label, "-", error)
    print(f"Linux extraction tests: {len(cases)} cases, {failures} failures.")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())

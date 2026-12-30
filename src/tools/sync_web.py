"""Check shared web sources by default. Use --sync to copy from the native tree."""
import argparse
from pathlib import Path
from shutil import copyfile, copymode
from zipfile import ZIP_DEFLATED, ZipFile

SOURCE = Path(__file__).resolve().parents[1]
SHARED = """
archive_analysis.cpp archive_internal.h binary_utils.cpp binary_utils.h byte_buffer.h
compile_pdvzip.sh crc32.cpp crc32.h file_io.cpp file_type.h image_processing.cpp
image_processing_internal.h image_resize.cpp lodepng/LICENSE lodepng/lodepng.cpp
lodepng/lodepng.h pdvzip.h png_zlib.cpp polyglot_assembly.cpp scoped_thread.h script_builder.cpp
script_builder_internal.h script_text_builder.cpp text_utils.h version.h zip_format.h
tools/generate_upcase_table.py tests/archive_path_resource_tests.cpp tests/benchmark.py
tests/image_transparency_tests.cpp tests/indexed_image_tests.cpp tests/input_file_tests.cpp
tests/libpng_compare.cpp tests/output_descriptor_tests.cpp tests/png_fixtures.h
""".split()
WEB_ONLY = """
CMakeLists.txt cli.h main.cpp program_args.cpp user_input.cpp tests/README.md
tests/build_permissions_test.sh tests/cover_archive_tests.py tests/indexed_image_memory_test.py
tests/linux_extraction_tests.py tests/main_error_sanitization.cpp tests/review_fixes_tests.cpp
tests/run_tests.py tests/web_arguments_tests.cpp
""".split()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--web", type=Path, default=SOURCE.parent / "xcpzip_web")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="report divergence without copying (default)")
    mode.add_argument("--sync", action="store_true", help="replace divergent shared files")
    parser.add_argument("--package", type=Path, help="create and verify a new standalone ZIP")
    args = parser.parse_args()
    web = args.web.resolve()
    if web == SOURCE or not (web / "tests/web_arguments_tests.cpp").is_file():
        parser.error(f"Expected an existing web source tree at {web}")
    # Fail visibly when a new production source has no distribution policy.
    sources = {path.name for root in (SOURCE, web) for pattern in ("*.cpp", "*.h")
               for path in root.glob(pattern)}
    unknown = sources.difference(SHARED, WEB_ONLY, {"display_info.cpp"})
    if unknown:
        parser.error("Unclassified sources: " + ", ".join(sorted(unknown)))
    problems = []
    for name in SHARED:
        src, dst = SOURCE / name, web / name
        if not dst.is_file() or src.read_bytes() != dst.read_bytes():
            if args.sync:
                dst.parent.mkdir(parents=True, exist_ok=True)
                copyfile(src, dst)
                copymode(src, dst)
                print(f"Updated {name}")
            if not dst.is_file() or src.read_bytes() != dst.read_bytes():
                problems.append(name)
    problems.extend(name for name in WEB_ONLY if not (web / name).is_file())
    if problems:
        parser.error("Missing or divergent files\n" + "\n".join(problems))
    print(f"Verified {len(SHARED)} shared files")
    if args.package:
        files = {"xcpzip_web/" + name: web / name for name in SHARED + WEB_ONLY}
        with ZipFile(args.package, "x", compression=ZIP_DEFLATED) as package:
            for entry, path in files.items():
                package.write(path, entry)
        with ZipFile(args.package) as package:
            if package.namelist() != list(files) or any(
                package.read(entry) != path.read_bytes() for entry, path in files.items()
            ):
                parser.error("Packaged files differ from web sources")
        print(f"Verified {args.package}")


if __name__ == "__main__":
    main()

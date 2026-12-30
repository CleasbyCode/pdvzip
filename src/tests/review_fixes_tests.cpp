// Regression tests for archive metadata and reserved Windows device names,
// Linux script/header safety, output creation/write failures, and version consistency.
//
/*
g++ -std=c++23 -O0 -g -I.. \
  review_fixes_tests.cpp ../archive_analysis.cpp ../binary_utils.cpp \
  ../crc32.cpp ../script_text_builder.cpp ../script_builder.cpp \
  ../file_io.cpp ../display_info.cpp ../program_args.cpp ../user_input.cpp \
  ../image_processing.cpp ../image_resize.cpp ../png_zlib.cpp ../polyglot_assembly.cpp \
  ../lodepng/lodepng.cpp -ldeflate -lz -o review_fixes_tests
*/

#include "archive_internal.h"
#include "image_processing_internal.h"
#include "script_builder_internal.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <print>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <zlib.h>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void expectTrue(bool condition, std::string_view label) {
	if (!condition) {
		std::println(std::cerr, "FAIL: {}", label);
		++g_failures;
	}
}

void expectContains(std::string_view actual, std::string_view expected, std::string_view label) {
	if (actual.find(expected) == std::string_view::npos) {
		std::println(std::cerr, "FAIL: {} (missing \"{}\")", label, expected);
		++g_failures;
	}
}

void expectThrows(const auto& fn, std::string_view label) {
	try {
		fn();
		std::println(std::cerr, "FAIL: {} (expected exception)", label);
		++g_failures;
	}
	catch (const std::exception&) {
	}
	catch (...) {
		std::println(std::cerr, "FAIL: {} (non-std exception)", label);
		++g_failures;
	}
}

void appendLe16(vBytes& out, uint16_t value) {
	out.push_back(static_cast<Byte>(value & 0xFF));
	out.push_back(static_cast<Byte>((value >> 8) & 0xFF));
}

void appendLe32(vBytes& out, uint32_t value) {
	out.push_back(static_cast<Byte>(value & 0xFF));
	out.push_back(static_cast<Byte>((value >> 8) & 0xFF));
	out.push_back(static_cast<Byte>((value >> 16) & 0xFF));
	out.push_back(static_cast<Byte>((value >> 24) & 0xFF));
}

void appendBytes(vBytes& out, std::string_view s) {
	out.insert(out.end(), s.begin(), s.end());
}

struct ZipFixtureOptions {
	uint16_t version_made_by = 0x0314;
	uint16_t version_needed = 20;
	std::optional<uint16_t> local_version_needed = std::nullopt;
	uint16_t flags = 0;
	uint32_t external_attributes = static_cast<uint32_t>(0100644) << 16;
	vBytes local_extra = {};
	vBytes central_extra = {};
	std::string_view entry_comment = {};
	// When set, the entry is stored with method 8 and these raw DEFLATE bytes,
	// which must inflate to the entry's payload.
	std::optional<std::string_view> deflated = std::nullopt;
	// When set, written as the entry's CRC-32 instead of the payload's own.
	std::optional<uint32_t> crc32 = std::nullopt;
	// When set, the local header carries this name instead of the entry's.
	std::optional<std::string_view> local_name = std::nullopt;
	// When set, the local header's CRC and sizes are zero and these bytes follow
	// the payload.
	std::optional<vBytes> data_descriptor = std::nullopt;
};

struct ZipFixtureEntry {
	std::string_view name;
	std::string_view payload = "x";
	ZipFixtureOptions options = {};
};

ByteBuffer toByteBuffer(const vBytes& source) {
	ByteBuffer buffer(source.size());
	std::ranges::copy(source, buffer.begin());
	return buffer;
}

PolyglotImage embedArchive(vBytes image, vBytes script, const vBytes& archive) {
	return embedChunks(std::move(image), std::move(script), toByteBuffer(archive));
}

vBytes makeWrappedZip(std::span<const ZipFixtureEntry> entries, std::string_view archive_comment = {}) {
	vBytes local;
	vBytes central;
	for (const ZipFixtureEntry& entry : entries) {
		const ZipFixtureOptions& options = entry.options;
		const uint32_t crc = options.crc32.value_or(static_cast<uint32_t>(::crc32(
			::crc32(0L, Z_NULL, 0),
			reinterpret_cast<const Bytef*>(entry.payload.data()),
			static_cast<uInt>(entry.payload.size()))));
		const uint32_t size = static_cast<uint32_t>(entry.payload.size());
		const std::string_view stored_bytes = options.deflated.value_or(entry.payload);
		const uint32_t stored_size = static_cast<uint32_t>(stored_bytes.size());
		const uint16_t method = options.deflated ? 8 : 0;
		const std::string_view local_name = options.local_name.value_or(entry.name);
		const uint16_t name_len = static_cast<uint16_t>(entry.name.size());
		const uint32_t local_offset = static_cast<uint32_t>(local.size());

		appendLe32(local, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
		appendLe16(local, options.local_version_needed.value_or(options.version_needed));
		appendLe16(local, options.flags);
		appendLe16(local, method);
		appendLe16(local, 0);
		appendLe16(local, 0);
		const bool streamed = options.data_descriptor.has_value();
		appendLe32(local, streamed ? 0 : crc);
		appendLe32(local, streamed ? 0 : stored_size);
		appendLe32(local, streamed ? 0 : size);
		appendLe16(local, static_cast<uint16_t>(local_name.size()));
		appendLe16(local, static_cast<uint16_t>(options.local_extra.size()));
		appendBytes(local, local_name);
		local.insert(local.end(), options.local_extra.begin(), options.local_extra.end());
		appendBytes(local, stored_bytes);
		if (streamed) local.insert(local.end(), options.data_descriptor->begin(), options.data_descriptor->end());

		appendLe32(central, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
		appendLe16(central, options.version_made_by);
		appendLe16(central, options.version_needed);
		appendLe16(central, options.flags);
		appendLe16(central, method);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe32(central, crc);
		appendLe32(central, stored_size);
		appendLe32(central, size);
		appendLe16(central, name_len);
		appendLe16(central, static_cast<uint16_t>(options.central_extra.size()));
		appendLe16(central, static_cast<uint16_t>(options.entry_comment.size()));
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe32(central, options.external_attributes);
		appendLe32(central, local_offset);
		appendBytes(central, entry.name);
		central.insert(central.end(), options.central_extra.begin(), options.central_extra.end());
		appendBytes(central, options.entry_comment);
	}

	vBytes eocd;
	appendLe32(eocd, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
	appendLe16(eocd, 0);
	appendLe16(eocd, 0);
	appendLe16(eocd, static_cast<uint16_t>(entries.size()));
	appendLe16(eocd, static_cast<uint16_t>(entries.size()));
	appendLe32(eocd, static_cast<uint32_t>(central.size()));
	appendLe32(eocd, static_cast<uint32_t>(local.size()));
	appendLe16(eocd, static_cast<uint16_t>(archive_comment.size()));
	appendBytes(eocd, archive_comment);

	vBytes zip;
	zip.insert(zip.end(), local.begin(), local.end());
	zip.insert(zip.end(), central.begin(), central.end());
	zip.insert(zip.end(), eocd.begin(), eocd.end());

	vBytes wrapped(8 + zip.size() + 4, 0);
	wrapped[4] = 'I';
	wrapped[5] = 'D';
	wrapped[6] = 'A';
	wrapped[7] = 'T';
	std::copy(zip.begin(), zip.end(), wrapped.begin() + 8);
	writeBe32(wrapped, 0, zip.size());
	return wrapped;
}

vBytes makeWrappedSingleFileZip(std::string_view entry_name, std::string_view payload,
                               const ZipFixtureOptions& options = {}) {
	const ZipFixtureEntry entry{ .name = entry_name, .payload = payload, .options = options };
	return makeWrappedZip(std::span(&entry, 1));
}

vBytes makeZipExtraField(uint16_t id, const vBytes& data) {
	vBytes extra;
	appendLe16(extra, id);
	appendLe16(extra, static_cast<uint16_t>(data.size()));
	extra.insert(extra.end(), data.begin(), data.end());
	return extra;
}

void expectArchiveRejected(const vBytes& archive, std::string_view reason, std::string_view label) {
	try {
		(void)analyzeArchive(archive, true);
		expectTrue(false, std::format("{} was accepted", label));
	}
	catch (const std::exception& e) {
		expectContains(e.what(), reason, label);
	}
}

void testArchiveFileTypesCannotHideBehindCreatorHost() {
	// Exercise all possible creator IDs, including FAT, VMS, Atari, BeOS,
	// AtheOS, and unknown hosts. Only type bits change; framing and CRC stay valid.
	constexpr std::array<uint32_t, 5> unsafe_types = {
		0120000, 0010000, 0020000, 0060000, 0140000 // link, FIFO, char/block device, socket
	};
	for (unsigned host = 0; host <= 255; ++host) {
		for (const uint32_t type : unsafe_types) {
			const ZipFixtureOptions options{
				.version_made_by = static_cast<uint16_t>((host << 8) | 20),
				// Owner rw permissions match the DOS bits, as Info-ZIP requires for FAT.
				.external_attributes = ((type | 0666U) << 16) | 0x20U,
				.local_extra = {},
				.central_extra = {}
			};
			const auto archive = makeWrappedSingleFileZip("entry.txt", "target.txt", options);
			expectArchiveRejected(archive,
				type == 0120000 ? "Symlink archive entry" : "Special archive entry",
				std::format("host {} rejects file type {:o}", host, type));
		}
	}
}

void testArchiveFileTypeOverrideExtrasAreRejected() {
	// Well-formed ASi Unix data, including its own CRC, with a symlink mode.
	vBytes asi_body;
	appendLe16(asi_body, 0120777);
	appendLe32(asi_body, 10); // link-name length
	appendLe16(asi_body, 0);  // uid
	appendLe16(asi_body, 0);  // gid
	appendBytes(asi_body, "target.txt");
	vBytes asi_data;
	appendLe32(asi_data, static_cast<uint32_t>(::crc32(0, asi_body.data(),
		static_cast<uInt>(asi_body.size()))));
	asi_data.insert(asi_data.end(), asi_body.begin(), asi_body.end());

	// xl supplies UNIX creator metadata and a symlink external-attribute word.
	vBytes xl_data{0x05};
	appendLe16(xl_data, 0x0314);
	appendLe32(xl_data, static_cast<uint32_t>(0120777) << 16);
	const std::array<vBytes, 2> extras = {
		makeZipExtraField(0x756e, asi_data), makeZipExtraField(0x6c78, xl_data)
	};
	for (const auto& extra : extras) {
		for (const uint32_t attributes : {0U, static_cast<uint32_t>(0100644) << 16}) {
			for (const bool in_local_header : {false, true}) {
				ZipFixtureOptions options;
				options.external_attributes = attributes;
				(in_local_header ? options.local_extra : options.central_extra) = extra;
				expectArchiveRejected(makeWrappedSingleFileZip("entry.txt", "target.txt", options),
					"File-type override extra field",
					std::format("reject extra 0x{:04x} in {} with attributes 0x{:08x}",
						readLe16(extra, 0), in_local_header ? "local header" : "central directory", attributes));
			}
		}
	}
}

void testOrdinaryArchiveMetadataRemainsSupported() {
	vBytes safe_extras = makeZipExtraField(0x5455, vBytes{1, 0, 0, 0, 0}); // UT timestamp
	const vBytes ownership = makeZipExtraField(0x7875, vBytes{1, 1, 0, 1, 0}); // ux uid/gid
	safe_extras.insert(safe_extras.end(), ownership.begin(), ownership.end());
	for (const unsigned host : {0U, 2U, 3U, 5U, 10U, 16U, 19U, 30U}) {
		for (const uint32_t attributes : {0U, 0x10U, 0644U << 16, 0100644U << 16, (0040755U << 16) | 0x10U}) {
			const bool directory = (attributes & 0x10U) != 0;
			const ZipFixtureOptions options{
				.version_made_by = static_cast<uint16_t>((host << 8) | 20),
				.external_attributes = attributes,
				.local_extra = safe_extras,
				.central_extra = safe_extras
			};
			try {
				const auto archive = makeWrappedSingleFileZip(
					directory ? "docs/" : "docs/readme.txt", directory ? "" : "hello", options);
				const auto metadata = analyzeArchive(archive, true);
				expectTrue(metadata.file_type == (directory ? FileType::FOLDER : FileType::UNKNOWN_FILE_TYPE),
					"ordinary archive metadata retains classification");
			}
			catch (const std::exception& e) {
				expectTrue(false, std::format("ordinary host {} metadata rejected: {}", host, e.what()));
			}
		}
	}
	// JAR tools commonly omit all external attributes and use a CAFE marker.
	ZipFixtureOptions jar_options;
	jar_options.version_made_by = 20;
	jar_options.external_attributes = 0;
	jar_options.local_extra = makeZipExtraField(0xcafe, {});
	const auto jar = makeWrappedSingleFileZip("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\r\n\r\n", jar_options);
	expectTrue(analyzeArchive(jar, false).file_type == FileType::JAR,
		"JAR manifest without external mode metadata remains supported");
}

void testArchiveClassificationUsesTheBasename() {
	const auto cases = std::to_array<std::pair<std::string_view, FileType>>({
		{"runner", FileType::LINUX_EXECUTABLE},
		{"pkg/runner", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/runner", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/bin/runner", FileType::LINUX_EXECUTABLE},
		{"a.b/c.d/runner", FileType::LINUX_EXECUTABLE},
		{".hidden/runner", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/my runner", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/x", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/main.PY", FileType::PYTHON},
		{"pkg.v1/run.sh", FileType::BASH_SHELL},
		{"pkg.v1/program.exe", FileType::WINDOWS_EXECUTABLE},
		{"pkg.v1/movie.mp4", FileType::VIDEO_AUDIO},
		{"movie.XVID", FileType::VIDEO_AUDIO},
		{"file.PdF", FileType::PDF},
		{"index.JS", FileType::JAVASCRIPT},
		{"start.Ps1", FileType::POWERSHELL},
		{"pkg.v1/file.xyz", FileType::UNKNOWN_FILE_TYPE},
		{".bashrc", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/.profile", FileType::LINUX_EXECUTABLE},
		{"pkg.v1/.py", FileType::LINUX_EXECUTABLE},
		{".hidden.py", FileType::PYTHON},
		{".hidden.xyz", FileType::UNKNOWN_FILE_TYPE},
		{"docs/", FileType::FOLDER},
		{"pkg.v1/", FileType::FOLDER},
		{"pkg.v1/docs/", FileType::FOLDER},
		{"pkg.v1/docs.v2/", FileType::FOLDER},
		{".hidden/", FileType::FOLDER}
	});
	for (const auto& [filename, expected] : cases) {
		ZipFixtureOptions options;
		const bool directory = filename.ends_with('/');
		options.external_attributes = (directory ? 0040755U : 0100644U) << 16;
		try {
			const auto metadata = analyzeArchive(
				makeWrappedSingleFileZip(filename, directory ? "" : "x", options), true);
			expectTrue(metadata.file_type == expected,
				std::format("{} is classified using only its basename", filename));
			expectTrue(metadata.first_filename == filename,
				"archive classification retains the complete entry path for the launcher");
		}
		catch (const std::exception& e) {
			expectTrue(false, std::format("classification of {} failed: {}", filename, e.what()));
		}
	}
	ZipFixtureOptions directory_options;
	directory_options.external_attributes = 0040755U << 16;
	expectArchiveRejected(makeWrappedSingleFileZip("pkg.v1/dir./", "", directory_options),
		"Unsafe archive entry path", "dotted parent does not bypass invalid directory validation");
	expectArchiveRejected(makeWrappedSingleFileZip(".py", "x"),
		"Name length of first file", "root filename minimum length remains enforced");
}

void testWindowsDeviceNamesAreRejected() {
	const vBytes safe = makeWrappedSingleFileZip("docs/readme.txt", "hi");
	try {
		validateArchiveEntryPaths(safe);
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "FAIL: safe path rejected: {}", e.what());
		++g_failures;
	}

	const std::array<std::string_view, 17> reserved = {
		"nul .py",
		"con .txt",
		"aux   .pdf",
		"com1 .exe",
		"dir/LPT9  .log",
		"conout$ .txt",
		"CONIN$",
		"CONOUT$.txt",
		"CLOCK$",
		"conin$",
		"ConOut$.log",
		"clock$.dat",
		"COM\xC2\xB9",
		"com\xC2\xB2.txt",
		"LPT\xC2\xB3.log",
		"dir/lpt\xC2\xB9",
		"C:drive.txt",
	};
	for (const std::string_view name : reserved) {
		// Flag names as UTF-8 so superscript-digit names reach the reserved-name check.
		const vBytes bad = makeWrappedSingleFileZip(name, "x", { .flags = 0x0800 });
		expectThrows([&] {
			validateArchiveEntryPaths(bad);
		}, std::format("reject Windows device name \"{}\"", name));
	}

	for (const std::string_view name : {"com\xE2\x81\xB4.txt"sv, "COM0.txt"sv, "company.txt"sv, "nul x.txt"sv, " nul.txt"sv}) {
		try {
			validateArchiveEntryPaths(makeWrappedSingleFileZip(name, "x", { .flags = 0x0800 }));
		}
		catch (const std::exception& e) {
			std::println(std::cerr, "FAIL: non-reserved name \"{}\" rejected: {}", name, e.what());
			++g_failures;
		}
	}
}

vBytes makeOverlappingEntriesZip() {
	// Two entries whose declared compressed payloads overlap. Entry "a" lies
	// about its compressed size so that its payload span runs to the central
	// directory, covering entry "b"'s local header and payload. Those
	// overlapping bytes are not a valid DEFLATE stream, so if payloads were
	// decompressed before the overlap check, the archive would be rejected with
	// a DEFLATE error rather than the overlap error -- which is exactly the
	// "decompress before rejecting overlaps" amplification bug.
	constexpr uint16_t METHOD_DEFLATE = 8;
	constexpr uint32_t UNCOMP = 100;

	const auto appendLocalHeader = [](vBytes& out, std::string_view name,
	                                  uint32_t comp_size, uint32_t uncomp_size) {
		appendLe32(out, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
		appendLe16(out, 20);             // version needed
		appendLe16(out, 0);              // flags
		appendLe16(out, METHOD_DEFLATE); // compression method
		appendLe16(out, 0);              // mod time
		appendLe16(out, 0);              // mod date
		appendLe32(out, 0);              // crc-32
		appendLe32(out, comp_size);
		appendLe32(out, uncomp_size);
		appendLe16(out, static_cast<uint16_t>(name.size()));
		appendLe16(out, 0);              // extra-field length
		appendBytes(out, name);
	};
	const auto appendCentralRecord = [](vBytes& out, std::string_view name, uint32_t comp_size,
	                                    uint32_t uncomp_size, uint32_t local_offset) {
		appendLe32(out, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
		appendLe16(out, 0x0314);         // version made by (UNIX)
		appendLe16(out, 20);             // version needed
		appendLe16(out, 0);              // flags
		appendLe16(out, METHOD_DEFLATE); // compression method
		appendLe16(out, 0);              // mod time
		appendLe16(out, 0);              // mod date
		appendLe32(out, 0);              // crc-32
		appendLe32(out, comp_size);
		appendLe32(out, uncomp_size);
		appendLe16(out, static_cast<uint16_t>(name.size()));
		appendLe16(out, 0);              // extra-field length
		appendLe16(out, 0);              // comment length
		appendLe16(out, 0);              // disk start
		appendLe16(out, 0);              // internal attributes
		appendLe32(out, static_cast<uint32_t>(0100644) << 16); // external attributes
		appendLe32(out, local_offset);
		appendBytes(out, name);
	};

	vBytes local;
	appendLocalHeader(local, "a", 32, UNCOMP); // 31-byte header, declared payload overruns into "b"
	const uint32_t local_offset_b = static_cast<uint32_t>(local.size());
	appendLocalHeader(local, "b", 1, UNCOMP);
	local.push_back(0); // entry "b"'s single payload byte

	vBytes central;
	appendCentralRecord(central, "a", 32, UNCOMP, 0);
	appendCentralRecord(central, "b", 1, UNCOMP, local_offset_b);

	vBytes eocd;
	appendLe32(eocd, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
	appendLe16(eocd, 0); // disk number
	appendLe16(eocd, 0); // central-directory disk
	appendLe16(eocd, 2); // records on this disk
	appendLe16(eocd, 2); // total records
	appendLe32(eocd, static_cast<uint32_t>(central.size()));
	appendLe32(eocd, static_cast<uint32_t>(local.size()));
	appendLe16(eocd, 0); // comment length

	vBytes zip;
	zip.insert(zip.end(), local.begin(), local.end());
	zip.insert(zip.end(), central.begin(), central.end());
	zip.insert(zip.end(), eocd.begin(), eocd.end());

	vBytes wrapped(8 + zip.size() + 4, 0);
	wrapped[4] = 'I';
	wrapped[5] = 'D';
	wrapped[6] = 'A';
	wrapped[7] = 'T';
	std::copy(zip.begin(), zip.end(), wrapped.begin() + 8);
	writeBe32(wrapped, 0, zip.size());
	return wrapped;
}

void testOverlappingEntriesRejectedBeforeDecompression() {
	// The overlap must be detected before any payload is inflated. The
	// overlapping bytes are not valid DEFLATE, so decompressing first would
	// surface a DEFLATE error instead.
	expectArchiveRejected(makeOverlappingEntriesZip(),
		"Local ZIP entry payloads overlap",
		"overlapping local entries are rejected before their payloads are decompressed");
}

void testInfoZipVersionSuffixNamesAreRejected() {
	// Info-ZIP's unzip strips a trailing ";<digits>" version suffix unless -V is
	// given, so "main.py;1" extracts as "main.py": it overwrites a sibling
	// "main.py" and diverges from the validated/launched name. Reject such names.
	for (const std::string_view name : {"main.py;1", "run.sh;12", "pkg/app.js;0", "weird;007"}) {
		expectArchiveRejected(makeWrappedSingleFileZip(name, "x"),
			"version suffix", std::format("reject Info-ZIP version suffix \"{}\"", name));
	}
	// Names Info-ZIP would not rewrite stay valid: a ";<digits>" that is not the
	// final characters, a ";" with no trailing digits, trailing digits with no
	// ";", and an interior semicolon.
	for (const std::string_view name : {"main;1.py", "data;.py", "report2024.py", "a;b.py"}) {
		try {
			(void)analyzeArchive(makeWrappedSingleFileZip(name, "x"), true);
		}
		catch (const std::exception& e) {
			expectTrue(false, std::format("portable name \"{}\" was rejected: {}", name, e.what()));
		}
	}
}

void expectArchivePathsAccepted(const vBytes& archive, std::string_view label) {
	try {
		validateArchiveEntryPaths(archive);
	}
	catch (const std::exception& e) {
		expectTrue(false, std::format("{} was rejected: {}", label, e.what()));
	}
}

void expectArchivePathsRejected(const vBytes& archive, std::string_view reason, std::string_view label) {
	try {
		validateArchiveEntryPaths(archive);
		expectTrue(false, std::format("{} was accepted", label));
	}
	catch (const std::exception& e) {
		expectContains(e.what(), reason, label);
	}
}

void testDosDirectoryAttributeMustMatchPath() {
	constexpr uint32_t DOS_DIRECTORY = 0x10;
	// libarchive extracts these as directories, so the launcher would target a
	// directory named main.py instead of the validated Python file.
	expectArchiveRejected(makeWrappedSingleFileZip("main.py", "print(1)",
		{ .version_made_by = 0x0014, .external_attributes = DOS_DIRECTORY }),
		"Directory metadata does not match", "DOS directory attribute on a file path");
	expectArchiveRejected(makeWrappedSingleFileZip("main.py", "print(1)",
		{ .external_attributes = (static_cast<uint32_t>(0100644) << 16) | DOS_DIRECTORY }),
		"Directory metadata does not match", "UNIX file mode with a DOS directory attribute");
	// Directories may carry the attribute, or omit it as Java's jar tool does.
	for (const uint32_t attributes : {DOS_DIRECTORY, 0u}) {
		expectArchivePathsAccepted(makeWrappedSingleFileZip("docs/", "",
			{ .version_made_by = 0x0014, .external_attributes = attributes }),
			std::format("directory entry with DOS attributes 0x{:x}", attributes));
	}
}

void testDosVolumeLabelAttributeIsRejected() {
	constexpr uint32_t DOS_VOLUME_LABEL = 0x08;
	// unzip -V skips these as volume labels from DOS (0), OS/2 HPFS (6) and
	// NTFS (11) hosts, so the file would be missing after Linux extraction.
	for (const uint16_t host : {uint16_t{0x0014}, uint16_t{0x0614}, uint16_t{0x0B14}}) {
		for (const std::string_view name : {"main.py"sv, "META-INF/MANIFEST.MF"sv}) {
			expectArchiveRejected(makeWrappedSingleFileZip(name, "print(1)",
				{ .version_made_by = host, .external_attributes = DOS_VOLUME_LABEL | 0x20U }),
				"volume label", std::format("volume-label attribute on {} from host 0x{:04x}", name, host));
		}
	}
	expectArchiveRejected(makeWrappedSingleFileZip("main.py", "print(1)",
		{ .external_attributes = (static_cast<uint32_t>(0100644) << 16) | DOS_VOLUME_LABEL }),
		"volume label", "UNIX file mode with a volume-label attribute");
	// The neighbouring archive (0x20) and read-only (0x01) bits stay accepted.
	expectArchivePathsAccepted(makeWrappedSingleFileZip("main.py", "print(1)",
		{ .version_made_by = 0x0014, .external_attributes = 0x21U }),
		"DOS archive + read-only attributes");
}

// Raw DEFLATE, optionally primed with a preset dictionary so that the output
// refers back to bytes that are not part of the stream itself.
std::string rawDeflate(std::string_view input, std::string_view dictionary = {}) {
	z_stream stream{};
	if (::deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
		throw std::runtime_error("deflateInit2 failed");
	}
	if (!dictionary.empty()) {
		(void)::deflateSetDictionary(&stream, reinterpret_cast<const Bytef*>(dictionary.data()),
			static_cast<uInt>(dictionary.size()));
	}
	std::string output(::deflateBound(&stream, static_cast<uLong>(input.size())), '\0');
	stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
	stream.avail_in = static_cast<uInt>(input.size());
	stream.next_out = reinterpret_cast<Bytef*>(output.data());
	stream.avail_out = static_cast<uInt>(output.size());
	const int status = ::deflate(&stream, Z_FINISH);
	output.resize(stream.total_out);
	(void)::deflateEnd(&stream);
	if (status != Z_STREAM_END) {
		throw std::runtime_error("deflate failed");
	}
	return output;
}

void testCrc32UpdateMatchesZlib() {
	expectTrue(crc32Update(0x9E3779B9U, {}) == 0x9E3779B9U, "null empty span preserves running CRC");
	// Every length around the 16- and 64-byte folding boundaries, at every
	// alignment, from zero and from a running CRC, against zlib's crc32.
	vBytes data(1 << 20);
	uint32_t seed = 0x2545F491U;
	for (Byte& byte : data) {
		seed = seed * 1664525U + 1013904223U;
		byte = static_cast<Byte>(seed >> 24);
	}
	const auto zlibCrc = [](uLong crc, std::span<const Byte> bytes) {
		return static_cast<uint32_t>(::crc32(crc, bytes.data(), static_cast<uInt>(bytes.size())));
	};
	unsigned mismatches = 0;
	for (std::size_t offset = 0; offset < 16; ++offset) {
		for (std::size_t length = 0; length <= 600; ++length) {
			const std::span<const Byte> bytes(data.data() + offset, length);
			mismatches += crc32Update(0, bytes) != zlibCrc(0, bytes);
			mismatches += crc32Update(0x9E3779B9U, bytes) != zlibCrc(0x9E3779B9U, bytes);
		}
	}
	expectTrue(mismatches == 0, std::format("crc32Update matches zlib for short inputs ({} mismatches)", mismatches));

	const std::span<const Byte> all(data);
	const uint32_t whole = zlibCrc(0, all);
	expectTrue(crc32Update(0, all) == whole, "crc32Update matches zlib for 1 MiB");
	for (const std::size_t split : {1uz, 15uz, 64uz, 127uz, 4096uz + 3, all.size() - 65}) {
		expectTrue(crc32Update(crc32Update(0, all.first(split)), all.subspan(split)) == whole,
			std::format("crc32Update continues across a split at {}", split));
	}
}

void testPayloadCrcMismatchIsRejected() {
	// Payloads long enough for the vector CRC, stored and deflated.
	std::string text;
	for (int i = 0; text.size() < 5000; ++i) text += std::format("{} bottles of pop on the wall\n", i * 37 % 101);
	const std::string deflated = rawDeflate(text);
	const uint32_t good = static_cast<uint32_t>(::crc32(0L, reinterpret_cast<const Bytef*>(text.data()),
		static_cast<uInt>(text.size())));
	for (const bool use_deflate : {false, true}) {
		const std::string_view label = use_deflate ? "deflated" : "stored";
		ZipFixtureOptions options{ .crc32 = good };
		if (use_deflate) options.deflated = deflated;
		const ZipFixtureEntry entry{ .name = "main.py", .payload = text, .options = options };
		try {
			(void)analyzeArchive(makeWrappedZip(std::span(&entry, 1)), true);
		}
		catch (const std::exception& e) {
			std::println(std::cerr, "FAIL: {} entry with a correct CRC-32 rejected: {}", label, e.what());
			++g_failures;
		}
		for (const uint32_t bad : {good ^ 1U, good ^ 0x80000000U}) {
			options.crc32 = bad;
			const ZipFixtureEntry wrong{ .name = "main.py", .payload = text, .options = options };
			expectArchiveRejected(makeWrappedZip(std::span(&wrong, 1)), "CRC-32 verification failed",
				std::format("{} entry with a wrong CRC-32", label));
		}
	}
}

void testLocalNameCheckedOnlyWhenItDiffers() {
	// A local name equal to the (already validated) central name is not
	// validated again, but a different one keeps the old error order: its own
	// name checks, then the local extra field, then the name mismatch.
	using namespace std::string_literals;
	const vBytes malformed_extra{0x55, 0x54, 0x05, 0x00, 0x01};
	const auto archive = [](std::string_view local_name, vBytes local_extra = {}) {
		ZipFixtureOptions options{ .local_extra = std::move(local_extra), .local_name = local_name };
		const ZipFixtureEntry entry{ .name = "main.py", .payload = "print(1)\n", .options = options };
		return makeWrappedZip(std::span(&entry, 1));
	};
	try {
		(void)analyzeArchive(archive("main.py"), true);
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "FAIL: matching local name rejected: {}", e.what());
		++g_failures;
	}
	expectArchiveRejected(archive("../main.py", malformed_extra), "Unsafe local archive entry path",
		"unsafe local name reported before the local extra field");
	expectArchiveRejected(archive("main\x01.py"s, malformed_extra), "Local entry 1 contains unsupported control characters",
		"control character in the local name reported before the local extra field");
	expectArchiveRejected(archive("other.py", malformed_extra), "Malformed local-header extra field",
		"local extra field reported before the name mismatch");
	expectArchiveRejected(archive("other.py"), "Local and central directory names differ",
		"different safe local name");
}

void testSupportedZipFlags() {
	const auto stream = rawDeflate("x");
	for (unsigned bit = 1; bit < 16; ++bit) {
		if (bit == 3 || bit == 6 || bit == 11) continue; // descriptor, encryption, UTF-8
		const auto flag = static_cast<uint16_t>(1u << bit);
		expectArchiveRejected(makeWrappedSingleFileZip("file.txt", "x", { .flags = flag }),
			"Unsupported ZIP flags", std::format("Stored flag bit {}", bit));
		if (bit > 2) {
			expectArchiveRejected(makeWrappedSingleFileZip("file.txt", "x", { .flags = flag, .deflated = stream }),
				"Unsupported ZIP flags", std::format("DEFLATE flag bit {}", bit));
		}
	}
	for (uint16_t options = 0; options <= 6; options += 2) {
		validateArchiveEntryPaths(makeWrappedSingleFileZip("file.txt", "x",
			{ .flags = static_cast<uint16_t>(options | 0x0800), .deflated = stream }));
	}
}

void testDeflatedEntriesShareOneInflater() {
	// Every deflated entry is verified with one reused inflater. Each must
	// still start from a clean stream: its own totals, and no window left over
	// from the entry before it.
	const std::string text = [] {
		std::string value;
		for (int i = 0; i < 40; ++i) value += std::format("line {} of a shared paragraph\n", i * 7919 % 1000);
		return value;
	}();
	const std::string other = "a second, shorter body " + std::string(500, 'z');
	const std::string first = rawDeflate(text);
	const std::string second = rawDeflate(other);
	const std::string empty = rawDeflate("");
	const std::array<ZipFixtureEntry, 4> entries = {{
		{ .name = "main.py", .payload = text, .options = { .deflated = first } },
		{ .name = "b.txt", .payload = other, .options = { .deflated = second } },
		{ .name = "c.txt", .payload = "", .options = { .deflated = empty } },
		{ .name = "d.txt", .payload = text, .options = { .deflated = first } },
	}};
	try {
		(void)analyzeArchive(makeWrappedZip(entries), true);
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "FAIL: consecutive deflated entries rejected: {}", e.what());
		++g_failures;
	}

	// The second entry's stream refers back into the first entry's bytes, which
	// a stream carrying the previous entry's window would accept.
	const std::string primed = rawDeflate(text, text);
	expectTrue(primed.size() < first.size(), "dictionary-primed fixture refers to its dictionary");
	const std::array<ZipFixtureEntry, 2> dependent = {{
		{ .name = "main.py", .payload = text, .options = { .deflated = first } },
		{ .name = "b.txt", .payload = text, .options = { .deflated = primed } },
	}};
	expectArchiveRejected(makeWrappedZip(dependent), "DEFLATE stream on entry 2",
		"deflated entry that depends on the previous entry's window");
}

void testTruncatedDeflateIsNamed() {
	std::string text;
	for (int i = 0; i < 40; ++i) text += std::format("line {}\n", i * 7919 % 1000);
	const std::string complete = rawDeflate(text);
	for (const std::size_t kept : {std::size_t{0}, std::size_t{1}, complete.size() / 2, complete.size() - 1}) {
		const std::string cut = complete.substr(0, kept);
		expectArchiveRejected(makeWrappedSingleFileZip("main.py", text, { .deflated = cut }),
			"Truncated DEFLATE stream on entry 1", std::format("DEFLATE stream cut to {} bytes", kept));
	}
	expectArchiveRejected(makeWrappedSingleFileZip("main.py", text, { .deflated = "\xff\xff\xff\xff"sv }),
		"Corrupt DEFLATE stream on entry 1", "invalid DEFLATE block type");
}

// Large enough to be shared between threads, with small and large entries
// mixed.
struct ParallelFixture {
	static constexpr std::size_t COUNT = 40;
	std::vector<std::string> names, texts, streams;

	ParallelFixture() {
		for (std::size_t i = 0; i < COUNT; ++i) {
			std::string text;
			const std::size_t size = i % 5 == 0 ? 300 + i : 100'000 + i * 7'001;
			for (std::size_t line = i; text.size() < size; ++line) {
				text += std::format("entry {} line {}\n", i, line * 7919 % 100'003);
			}
			names.push_back(std::format("file{}.txt", i));
			streams.push_back(rawDeflate(text));
			texts.push_back(std::move(text));
		}
	}

	[[nodiscard]] std::vector<ZipFixtureEntry> entries() const {
		std::vector<ZipFixtureEntry> result;
		for (std::size_t i = 0; i < COUNT; ++i) {
			ZipFixtureEntry entry{ .name = names[i], .payload = texts[i] };
			if (i % 7 != 3) entry.options.deflated = streams[i];
			result.push_back(entry);
		}
		return result;
	}
};

void testSmallEntryBatches() {
	// More than 2 MiB, with a one-entry final batch.
	const std::string text(2048, 'x');
	const auto stream = rawDeflate(text);
	std::vector<std::string> names(1025);
	std::vector<ZipFixtureEntry> entries;
	for (std::size_t i = 0; i < names.size(); ++i) {
		names[i] = std::format("file{}.txt", i);
		entries.push_back({ .name = names[i], .payload = text, .options = { .deflated = stream } });
	}
	validateArchiveEntryPaths(makeWrappedZip(entries));
	entries.back().options.crc32 = 1;
	expectArchiveRejected(makeWrappedZip(entries), "CRC-32 verification failed on entry 1025.",
		"partial last batch is verified");
	entries[64].options.crc32 = 1;
	entries[63].options.crc32 = 1;
	expectArchiveRejected(makeWrappedZip(entries), "CRC-32 verification failed on entry 64.",
		"earliest failure across batch boundary");
}

void testEntriesVerifiedInParallel() {
	const ParallelFixture fixture;
	try {
		(void)analyzeArchive(makeWrappedZip(fixture.entries()), true);
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "FAIL: archive large enough for several threads rejected: {}", e.what());
		++g_failures;
	}

	// Later entries are larger, so they are verified first; the earliest bad
	// entry must be reported all the same.
	std::vector<ZipFixtureEntry> damaged = fixture.entries();
	for (const std::size_t i : {std::size_t{6}, std::size_t{22}, std::size_t{39}}) {
		damaged[i].options.crc32 = 1;
	}
	const vBytes archive = makeWrappedZip(damaged);
	for (int run = 0; run < 20; ++run) {
		expectArchiveRejected(archive, "CRC-32 verification failed on entry 7.",
			"earliest of several bad entries");
	}
}

void testArchiveOrderAndRefusalGaps() {
	// 1. Launching chooses the earliest stored local entry (lowest local_header_offset),
	//    not whichever entry happens to appear first in the central directory.
	{
		const std::string_view first_name = "first.py", second_name = "second.sh";
		const std::string_view first_body = "print(1)\n", second_body = "echo 2\n";
		const auto crcOf = [](std::string_view s) {
			return crc32Update(0, std::span<const Byte>(reinterpret_cast<const Byte*>(s.data()), s.size()));
		};
		vBytes local;
		const auto emitLocal = [&](std::string_view name, std::string_view body) {
			const uint32_t off = static_cast<uint32_t>(local.size());
			appendLe32(local, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
			appendLe16(local, 20); appendLe16(local, 0); appendLe16(local, 0);
			appendLe16(local, 0); appendLe16(local, 0);
			appendLe32(local, crcOf(body));
			appendLe32(local, static_cast<uint32_t>(body.size()));
			appendLe32(local, static_cast<uint32_t>(body.size()));
			appendLe16(local, static_cast<uint16_t>(name.size()));
			appendLe16(local, 0);
			appendBytes(local, name);
			appendBytes(local, body);
			return off;
		};
		const uint32_t off_first = emitLocal(first_name, first_body);
		const uint32_t off_second = emitLocal(second_name, second_body);

		vBytes central;
		const auto emitCentral = [&](std::string_view name, std::string_view body, uint32_t off) {
			appendLe32(central, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
			appendLe16(central, 0x0314); appendLe16(central, 20);
			appendLe16(central, 0); appendLe16(central, 0);
			appendLe16(central, 0); appendLe16(central, 0);
			appendLe32(central, crcOf(body));
			appendLe32(central, static_cast<uint32_t>(body.size()));
			appendLe32(central, static_cast<uint32_t>(body.size()));
			appendLe16(central, static_cast<uint16_t>(name.size()));
			appendLe16(central, 0); appendLe16(central, 0);
			appendLe16(central, 0); appendLe16(central, 0);
			appendLe32(central, static_cast<uint32_t>(0100644) << 16);
			appendLe32(central, off);
			appendBytes(central, name);
		};
		// Deliberately list second.sh first in the central directory.
		emitCentral(second_name, second_body, off_second);
		emitCentral(first_name, first_body, off_first);

		vBytes wrapped(8, 0);
		wrapped.insert(wrapped.end(), local.begin(), local.end());
		wrapped.insert(wrapped.end(), central.begin(), central.end());
		appendLe32(wrapped, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
		appendLe16(wrapped, 0); appendLe16(wrapped, 0);
		appendLe16(wrapped, 2); appendLe16(wrapped, 2);
		appendLe32(wrapped, static_cast<uint32_t>(central.size()));
		appendLe32(wrapped, static_cast<uint32_t>(local.size()));
		appendLe16(wrapped, 0);
		wrapped.insert(wrapped.end(), 4, 0);

		const ArchiveMetadata meta = analyzeArchive(wrapped, true);
		expectTrue(meta.file_type == FileType::PYTHON && meta.first_filename == first_name,
			"launching picks earliest stored local entry over first central-directory entry");
	}

	// 2. A JAR without META-INF/MANIFEST.MF is refused.
	{
		std::string err;
		try {
			(void)analyzeArchive(makeWrappedSingleFileZip("App.class", "bytecode", {}), false);
		} catch (const std::exception& e) {
			err = e.what();
		}
		expectContains(err, "Archive does not appear to be a valid JAR file.",
			"JAR without META-INF/MANIFEST.MF is refused");
	}

	// 3. Local vs central flags or compression method mismatches are refused.
	{
		vBytes bad_flags = makeWrappedSingleFileZip("main.txt", "hello", {});
		writeLe16(bad_flags, 8 + 6, 0x0800);
		expectArchiveRejected(bad_flags, "Local and central ZIP flags differ for entry 1.",
			"mismatched local vs central flags");

		vBytes bad_method_stored = makeWrappedSingleFileZip("main.txt", "hello", {});
		writeLe16(bad_method_stored, 8 + 8, 8);
		expectArchiveRejected(bad_method_stored, "Local and central compression methods differ for entry 1.",
			"mismatched local DEFLATE vs central Stored method");

		const std::string comp = rawDeflate("hello");
		vBytes bad_method_deflate = makeWrappedSingleFileZip("main.txt", "hello", { .deflated = comp });
		writeLe16(bad_method_deflate, 8 + 8, 0);
		expectArchiveRejected(bad_method_deflate, "Local and central compression methods differ for entry 1.",
			"mismatched local Stored vs central DEFLATE method");
	}

	// 4. Unix mode file type mismatching the entry name is refused (both directions).
	{
		ZipFixtureOptions dir_mode_only;
		dir_mode_only.external_attributes = static_cast<uint32_t>(0040755) << 16; // no DOS 0x10 bit
		expectArchiveRejected(makeWrappedSingleFileZip("file.txt", "hello", dir_mode_only),
			"Directory metadata does not match archive entry path 1.",
			"Unix S_IFDIR mode on a file path is refused");

		ZipFixtureOptions reg_mode_only;
		reg_mode_only.external_attributes = static_cast<uint32_t>(0100644) << 16;
		expectArchiveRejected(makeWrappedSingleFileZip("docs/", "", reg_mode_only),
			"File metadata does not match archive entry path 1.",
			"Unix S_IFREG mode on a directory path is refused");
	}

	// 5. A folder entry with non-zero content is refused.
	{
		ZipFixtureOptions dir_opts;
		dir_opts.external_attributes = (static_cast<uint32_t>(0040755) << 16) | 0x10u;
		expectArchiveRejected(makeWrappedSingleFileZip("docs/", "non-empty", dir_opts),
			"Directory entry 1 has non-zero uncompressed size.",
			"directory entry with content is refused");
	}

	// 6. ZIP64 entry sizes and local-header offset sentinels are refused.
	{
		const vBytes base = makeWrappedSingleFileZip("main.txt", "abcd", {});
		const std::size_t cd_start = 8 + 30 + 8 + 4;

		vBytes zip64_comp = base;
		writeLe32(zip64_comp, cd_start + 20, UINT32_MAX);
		expectArchiveRejected(zip64_comp, "ZIP64 size metadata is not supported for entry 1.",
			"ZIP64 compressed_size sentinel is refused");

		vBytes zip64_uncomp = base;
		writeLe32(zip64_uncomp, cd_start + 24, UINT32_MAX);
		expectArchiveRejected(zip64_uncomp, "ZIP64 size metadata is not supported for entry 1.",
			"ZIP64 uncompressed_size sentinel is refused");

		vBytes zip64_off = base;
		writeLe32(zip64_off, cd_start + 42, UINT32_MAX);
		expectArchiveRejected(zip64_off, "ZIP64 local-header offset is not supported on entry 1.",
			"ZIP64 local_header_offset sentinel is refused");
	}

	// 7. Entry payload (or local header) running into the central directory is refused.
	{
		const vBytes base = makeWrappedSingleFileZip("main.txt", "abcd", {});
		const std::size_t cd_start = 8 + 30 + 8 + 4;

		vBytes data_into_cd = base;
		writeLe32(data_into_cd, 8 + 18, 5);
		writeLe32(data_into_cd, 8 + 22, 5);
		writeLe32(data_into_cd, cd_start + 20, 5);
		writeLe32(data_into_cd, cd_start + 24, 5);
		expectArchiveRejected(data_into_cd, "Compressed data for entry 1 extends into the central directory.",
			"entry payload extending into central directory is refused");

		vBytes header_into_cd = base;
		writeLe16(header_into_cd, 8 + 28, 5);
		expectArchiveRejected(header_into_cd, "Local file header extends into the central directory.",
			"local header extending into central directory is refused");
	}
}

void testParallelVerificationWithoutThreads() {
	const ParallelFixture fixture;
	const vBytes archive = makeWrappedZip(fixture.entries());
	std::vector<ZipFixtureEntry> damaged = fixture.entries();
	damaged[6].options.crc32 = 1;
	damaged.back().options.crc32 = 1;
	const vBytes damaged_archive = makeWrappedZip(damaged);

	// Prepare a 17 MiB file (>= PARALLEL_READ_THRESHOLD) in the parent so the
	// RLIMIT_NPROC=0 child also exercises readRawIntoSpanParallel fallback.
	std::string dir_tmpl = (fs::temp_directory_path() / "pdvzip-nothreads-XXXXXX").string();
	const char* dir_created = ::mkdtemp(dir_tmpl.data());
	if (!dir_created) throw std::runtime_error("Could not create temp dir for no-threads test.");
	struct DirCleanup {
		fs::path dir;
		~DirCleanup() { std::error_code ec; fs::remove_all(dir, ec); }
	} cleanup{fs::path(dir_created)};

	constexpr std::size_t LARGE_FILE_BYTES = 17uz * 1024 * 1024 + 37;
	vBytes large_file(LARGE_FILE_BYTES);
	large_file[0] = 'P'; large_file[1] = 'K'; large_file[2] = 3; large_file[3] = 4;
	for (std::size_t i = 4; i < large_file.size(); ++i) {
		large_file[i] = static_cast<Byte>((i * 73u + (i >> 9)) & 0xFFu);
	}
	const std::uint32_t expected_large_crc = crc32Update(0, large_file);
	const fs::path large_path = cleanup.dir / "large.zip";
	{
		std::ofstream out(large_path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(large_file.data()),
			static_cast<std::streamsize>(large_file.size()));
		if (!out) throw std::runtime_error("Could not write large temp file.");
	}
	const std::uint32_t expected_crc_9m = crc32Update(0, std::span<const Byte>(large_file).first(9uz * 1024 * 1024));

	const pid_t child = ::fork();
	if (child == 0) {
		// Root ignores RLIMIT_NPROC; when non-root, verify threads really cannot start.
		const rlimit none{ .rlim_cur = 0, .rlim_max = 0 };
		int status = ::setrlimit(RLIMIT_NPROC, &none) == 0 ? 0 : 2;
		if (status == 0 && ::geteuid() != 0) {
			bool blocked = false;
			try {
				std::thread([] {}).join();
			} catch (const std::system_error&) {
				blocked = true;
			}
			if (!blocked) status = 3;
		}
		if (status == 0) {
			try {
				// 1. Archive verification worker pool fallback (archive_analysis.cpp):
				//    a good archive passes and a damaged archive is still rejected by the main thread.
				(void)analyzeArchive(archive, true);
				bool caught_damaged = false;
				try {
					(void)analyzeArchive(damaged_archive, true);
				} catch (const std::exception& e) {
					if (std::string_view(e.what()).contains("CRC-32 verification failed on entry 7.")) {
						caught_damaged = true;
					}
				}
				if (!caught_damaged) status = 9;

				// 2. Parallel CRC-32 slice fallback (scoped_thread.h + crc32.cpp).
				if (crc32Parallel(std::span<const Byte>(large_file).first(9uz * 1024 * 1024)) != expected_crc_9m) {
					status = 4;
				}

				// 3. Parallel file read fallback (scoped_thread.h + file_io.cpp).
				const ByteBuffer wrapped = OpenedArchiveFile::open(large_path.string()).readWrapped();
				if (wrapped.size() != LARGE_FILE_BYTES + CHUNK_FIELDS_COMBINED_LENGTH
					|| crc32Update(0, std::span<const Byte>(wrapped).subspan(ZIP_WRAP_PREFIX_SIZE, LARGE_FILE_BYTES))
						!= expected_large_crc) {
					status = 5;
				}

				// 4. Parallel system-zlib block deflate fallback (png_zlib.cpp, >= 4 MiB).
				constexpr unsigned W = 2048, H = 2048;
				vBytes raw_idx(static_cast<std::size_t>(W) * H);
				for (std::size_t i = 0; i < raw_idx.size(); ++i) raw_idx[i] = static_cast<Byte>((i / W + i) & 3u);
				image_processing_internal::ScopedLodePngState enc;
				image_processing_internal::useSystemZlib(enc);
				enc.info_png.color.colortype = LCT_PALETTE;
				enc.info_png.color.bitdepth = 8;
				for (unsigned c = 0; c < 4; ++c) {
					if (lodepng_palette_add(&enc.info_png.color, static_cast<Byte>(c * 60), 0, 0, 255) != 0) status = 6;
				}
				vBytes png;
				if (status == 0 && image_processing_internal::encodePngWithState(png, raw_idx.data(), W, H, enc) != 0) {
					status = 7;
				}
				if (status == 0) {
					image_processing_internal::ScopedLodePngState dec;
					image_processing_internal::useSystemZlib(dec);
					unsigned char* out_px = nullptr;
					unsigned dw = 0, dh = 0;
					const unsigned derr = lodepng_decode(&out_px, &dw, &dh, &dec, png.data(), png.size());
					image_processing_internal::PngBufferPtr owner(out_px);
					if (derr != 0 || dw != W || dh != H
						|| std::memcmp(owner.get(), raw_idx.data(), raw_idx.size()) != 0) {
						status = 8;
					}
				}
			}
			catch (...) {
				status = 1;
			}
		}
		::_exit(status);
	}
	int status = -1;
	expectTrue(child > 0 && ::waitpid(child, &status, 0) == child && status == 0,
		"archive verification, parallel CRC, parallel file read, and parallel zlib carry on when threads cannot start");
}

void testPercentIsNeutralInLinuxScript() {
	const UserArguments arguments{"%~q '%PATH%' 50%", "%PATH%"};
	const std::string script = script_builder_internal::buildScriptText(FileType::PYTHON, "a%~z.py", arguments);
	expectContains(script, "ITEM='./a%''~z.py';", "% in the Linux filename is followed by empty quotes");
	expectContains(script, "python3 \"$ITEM\" '%''~q' '%''PATH%''' '50%''';",
		"% in Linux arguments is followed by empty quotes");
	expectContains(script, "python3.exe \".\\a%%~z.py\" \"%%PATH%%\"", "% in the Windows command is doubled");
}

// A dynamic block that declares 287 literal/length codes, one more than DEFLATE
// allows, and then `count` times 'A'. zlib and UnZip refuse it; some faster
// decoders do not, and CRC-32 and size are right.
std::string overlongCodeTableStream(std::size_t count) {
	std::string out;
	unsigned used = 0;
	const auto put = [&](unsigned value, unsigned bits) {
		for (; bits != 0; --bits, value >>= 1, used = (used + 1) % 8) {
			if (used == 0) out.push_back('\0');
			out.back() = static_cast<char>(static_cast<unsigned char>(out.back()) | ((value & 1U) << used));
		}
	};
	put(1, 1); put(2, 2); put(30, 5); put(0, 5); put(15, 4);
	for (const int symbol : {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15}) {
		put(symbol <= 2 || symbol == 18 ? 2 : 0, 3); // 0, 1, 2 and 18 get two-bit codes.
	}
	const auto zeros = [&](unsigned run) { put(3, 2); put(run - 11, 7); };
	const auto one = [&] { put(2, 2); };
	zeros(65); one();              // 'A'
	zeros(138); zeros(52); one();  // End of block.
	zeros(31);                     // Codes 257..286 and the one distance code.
	for (std::size_t i = 0; i < count; ++i) put(0, 1);
	put(1, 1);
	return out;
}

void testOverlongCodeTableIsRejected() {
	for (const std::size_t count : {std::size_t{100}, std::size_t{5000}, std::size_t{300'000}}) {
		const std::string text(count, 'A');
		const std::string stream = overlongCodeTableStream(count);
		expectArchiveRejected(makeWrappedSingleFileZip("main.txt", text, { .deflated = stream }),
			"Corrupt DEFLATE stream on entry 1 (zlib status -3).",
			std::format("{}-byte entry with too many length codes", count));
	}
}

void testLargeEntryErrors() {
	const ParallelFixture fixture;
	const std::string& text = fixture.texts[1];
	const std::string& complete = fixture.streams[1];
	const std::string cut = complete.substr(0, complete.size() / 2);
	const std::string trailing = complete + "x";
	std::string corrupt = complete;
	corrupt[0] = '\x07'; // Final block, reserved type 3.
	const std::string longer = rawDeflate(text + "y");
	const std::string shorter = rawDeflate(std::string_view(text).substr(1));
	const auto rejected = [&](std::string_view stream, std::string_view message) {
		expectArchiveRejected(makeWrappedSingleFileZip("main.py", text, { .deflated = stream }), message,
			std::format("large entry: {}", message));
	};
	rejected(cut, "Truncated DEFLATE stream on entry 1.");
	rejected(trailing, "DEFLATE stream on entry 1 has trailing compressed bytes.");
	rejected(corrupt, "Corrupt DEFLATE stream on entry 1 (zlib status -3).");
	rejected(longer, "Actual output for entry 1 exceeds its permitted size.");
	rejected(shorter, "Actual uncompressed size differs from metadata on entry 1.");
	expectArchiveRejected(makeWrappedSingleFileZip("main.py", text, { .deflated = complete, .crc32 = 1 }),
		"CRC-32 verification failed on entry 1.", "large entry: wrong CRC-32");
}

void testHiddenEndOfCentralDirectoryIsRejected() {
	using namespace std::string_literals;
	const ZipFixtureEntry main_entry{ .name = "main.txt" };
	const std::span<const ZipFixtureEntry> entries(&main_entry, 1);

	// Info-ZIP selects the last EOCD signature in the file even when its comment
	// length does not reach the end, so a second record in the comment could
	// point it at an unvalidated central directory.
	const std::string hidden_eocd = "PK\x05\x06"s + std::string(18, '\0') + "padding";
	expectArchiveRejected(makeWrappedZip(entries, hidden_eocd),
		"end-of-central-directory signature", "archive comment containing a second EOCD record");
	expectArchiveRejected(makeWrappedZip(entries, "notes PK\x05\x06 more"s),
		"end-of-central-directory signature", "archive comment containing a bare EOCD signature");

	// A ZIP64 locator directly before the EOCD would switch extractors to ZIP64
	// metadata. Here it is smuggled in through the last central record's comment.
	const std::string zip64_locator = "PK\x06\x07"s + std::string(16, '\0');
	const ZipFixtureEntry locator_entry{ .name = "main.txt", .options = { .entry_comment = zip64_locator } };
	expectArchiveRejected(makeWrappedZip(std::span(&locator_entry, 1)),
		"ZIP64 locator", "ZIP64 locator signature preceding the EOCD");

	try {
		(void)analyzeArchive(makeWrappedZip(entries, "an ordinary archive comment"), true);
	}
	catch (const std::exception& e) {
		expectTrue(false, std::format("archive with an ordinary comment was rejected: {}", e.what()));
	}
}

void testLegacyFilenameEncodingsAreRejected() {
	// Unflagged non-ASCII names are decoded per extractor: Info-ZIP turns DOS
	// CP437 "caf\x82" into "caf\xe9", leaving the launcher pointing nowhere.
	expectArchiveRejected(makeWrappedSingleFileZip("caf\x82.py", "x", { .version_made_by = 0x0014 }),
		"UTF-8 flag", "unflagged CP437 filename");
	expectArchiveRejected(makeWrappedSingleFileZip("dir/caf\xC3\xA9.py", "x"),
		"UTF-8 flag", "unflagged UTF-8 bytes from a UNIX host");

	constexpr uint16_t UTF8_FLAG = 0x0800;
	for (const std::string_view name : {"caf\xC3.py", "\xC0\xAF.py", "\xED\xA0\x80.py", "\xF4\x90\x80\x80.py", "\xFF.py"}) {
		expectArchivePathsRejected(makeWrappedSingleFileZip(name, "x", { .flags = UTF8_FLAG }),
			"not valid UTF-8", "malformed UTF-8 filename");
	}
	expectArchivePathsRejected(makeWrappedSingleFileZip("a\xC2\x85.txt", "x", { .flags = UTF8_FLAG }),
		"control characters", "C1 control character in filename");

	// Flagged UTF-8 is fine for entries the script does not name...
	const std::array<ZipFixtureEntry, 2> mixed{{
		{ .name = "main.py" },
		{ .name = "données/naïve.txt", .options = { .flags = UTF8_FLAG } },
	}};
	try {
		const ArchiveMetadata metadata = analyzeArchive(makeWrappedZip(mixed), true);
		expectTrue(metadata.first_filename == "main.py", "ASCII launch target is selected");
	}
	catch (const std::exception& e) {
		expectTrue(false, std::format("flagged UTF-8 secondary entry was rejected: {}", e.what()));
	}
	// ...but the launch target is written into the script, so it must be ASCII.
	expectArchiveRejected(makeWrappedSingleFileZip("café.py", "x", { .flags = UTF8_FLAG }),
		"ASCII characters only", "non-ASCII launch target");
}

void testUnicodeCaseConflictsAreRejected() {
	constexpr uint16_t UTF8_FLAG = 0x0800;
	const auto pair = [](std::string_view first, std::string_view second) {
		return makeWrappedZip(std::array<ZipFixtureEntry, 2>{{
			{ .name = first, .options = { .flags = UTF8_FLAG } },
			{ .name = second, .options = { .flags = UTF8_FLAG } },
		}});
	};
	// These collide on case-insensitive Windows filesystems.
	for (const auto& [first, second] : std::to_array<std::pair<std::string_view, std::string_view>>({
			{"Ä.txt", "ä.txt"}, {"dir/Σ.txt", "dir/ς.txt"}, {"ǅ.txt", "ǆ.txt"},
			{"ÿ.txt", "Ÿ.txt"}, {"Ωmega/a.txt", "ωMEGA/A.TXT"}})) {
		expectArchivePathsRejected(pair(first, second), "case-conflicting",
			std::format("case conflict \"{}\" / \"{}\"", first, second));
	}
	expectArchivePathsRejected(pair("Ä", "ä/x.txt"), "conflicts with an existing file path",
		"Unicode case conflict between a file and a directory");
	// NTFS keeps these distinct: no Kelvin-sign or ß expansion, no
	// normalization, and supplementary characters are not case-folded.
	for (const auto& [first, second] : std::to_array<std::pair<std::string_view, std::string_view>>({
			{"K.txt", "K.txt"}, {"Straße.txt", "STRASSE.txt"}, {"ä.txt", "ä.txt"},
			{"\U00010428.txt", "\U00010400.txt"}})) {
		expectArchivePathsAccepted(pair(first, second),
			std::format("distinct names \"{}\" / \"{}\"", first, second));
	}
}

void testEmbeddedArchiveOffsetsAndCrc() {
	vBytes archive = makeWrappedSingleFileZip("main.py", "print(1)");
	vBytes image(0x21 + 12, Byte{0xAA});
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	std::copy(iend.begin(), iend.end(), image.end() - 12);
	vBytes script(20, Byte{0x55});

	const PolyglotImage polyglot = embedArchive(image, script, archive);
	vBytes out;
	for (const auto part : polyglot.parts()) {
		out.insert(out.end(), part.begin(), part.end());
	}
	expectTrue(out.size() == image.size() + script.size() + archive.size(), "output contains every part once");
	expectTrue(std::equal(iend.begin(), iend.end(), out.end() - 12), "IEND stays last");

	const std::size_t idat = image.size() + script.size() - 12;
	const std::size_t zip_start = idat + 8;
	const std::size_t eocd = out.size() - 16 - 22;
	expectTrue(hasLe32Signature(out, eocd, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE), "EOCD found at its new position");
	expectTrue(readLe16(out, eocd + 20) == 16, "EOCD comment covers the PNG trailer");
	const std::size_t central = readLe32(out, eocd + 16);
	expectTrue(hasLe32Signature(out, central, ZIP_CENTRAL_DIRECTORY_SIGNATURE), "central offset is absolute");
	const std::size_t local = readLe32(out, central + 42);
	expectTrue(local == zip_start && hasLe32Signature(out, local, ZIP_LOCAL_FILE_HEADER_SIGNATURE),
		"local offset is absolute");

	const std::size_t crc_index = out.size() - 16;
	const uint32_t expected_crc = static_cast<uint32_t>(::crc32(
		::crc32(0L, Z_NULL, 0), out.data() + idat + 4, static_cast<uInt>(crc_index - idat - 4)));
	expectTrue(readBe32(out, crc_index) == expected_crc, "final IDAT CRC is correct");

	using namespace std::string_literals;
	const ZipFixtureEntry entry{ .name = "main.py" };
	expectThrows([&] {
		(void)embedArchive(image, script, makeWrappedZip(std::span(&entry, 1), "PK\x05\x06"s + std::string(18, '\0') + "x"));
	}, "assembly re-checks for a hidden EOCD record");
}

// Rebasing rewrites bytes inside and just before the EOCD record after the
// archive was validated; none of them may spell a signature that an extractor
// would act on instead of the real record.
void testRebasedOffsetsCannotFormSignatures() {
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	const vBytes script(20, Byte{0x55});
	const auto cover = [&](std::size_t size) {
		vBytes image(size, Byte{0xAA});
		std::copy(iend.begin(), iend.end(), image.end() - 12);
		return image;
	};
	// The ZIP data starts here once the archive chunk replaces IEND's slot.
	const auto coverSizeForBase = [&](std::size_t zip_base) { return zip_base - script.size() + 12 - 8; };
	const auto expectEmbedRejected = [&](const vBytes& image, const vBytes& archive,
	                                     std::string_view reason, std::string_view label) {
		try {
			(void)embedArchive(image, script, archive);
			expectTrue(false, std::format("{} was embedded", label));
		}
		catch (const std::exception& e) {
			expectContains(e.what(), reason, label);
		}
	};
	const vBytes small_cover = cover(0x21 + 12);
	const ZipFixtureEntry entry{ .name = "main.py" };
	const auto zipWithComment = [&](std::string comment) { return makeWrappedZip(std::span(&entry, 1), comment); };

	// A central directory rebased to 0x054B5000 writes 00 50 4B 05 into
	// EOCD + 16..19; a 246-byte comment grows by 16 to 0x0106, writing 06 at
	// EOCD + 20 and completing an EOCD signature across EOCD + 17..20.
	constexpr std::size_t CENTRAL_RELATIVE_OFFSET = 30 + 7 + 1;
	expectEmbedRejected(
		cover(coverSizeForBase(0x054B5000 - CENTRAL_RELATIVE_OFFSET)),
		zipWithComment(std::string(246, '\0')),
		"end-of-central-directory signature",
		"rebased central offset and comment length forming an EOCD signature at EOCD + 17");
	// The same 246-byte comment with an ordinary base offset is fine.
	(void)embedArchive(small_cover, script, zipWithComment(std::string(246, '\0')));

	// A central directory rebased to 0x06054B50 writes the signature itself
	// into the EOCD's offset field (EOCD + 16). The local header, the name
	// and the one-byte payload come first.
	expectEmbedRejected(cover(coverSizeForBase(0x06054B50 - CENTRAL_RELATIVE_OFFSET)), zipWithComment({}),
		"end-of-central-directory signature", "rebased central directory offset forming an EOCD signature");

	// The last record's local header offset sits 20 bytes before the EOCD
	// when its name, extra field and comment total 16 bytes: rebased to
	// 0x07064B50 it reads as a ZIP64 locator.
	const ZipFixtureEntry sixteen{ .name = "sixteen_name.txt" };
	expectEmbedRejected(cover(coverSizeForBase(0x07064B50)), makeWrappedZip(std::span(&sixteen, 1)),
		"ZIP64 locator", "rebased local header offset forming a ZIP64 locator before the EOCD");

	// Exact IEEE CRC-32 4-byte suffix solver: returns 4 bytes such that
	// crc32Update(crc_before, patch) == target_crc.
	const auto crc32PatchForTarget = [](uint32_t crc_before, uint32_t target_crc) {
		std::array<uint32_t, 256> tbl{};
		std::array<uint8_t, 256> inv_top{};
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t c = i;
			for (int b = 0; b < 8; ++b) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			tbl[i] = c;
			inv_top[c >> 24] = static_cast<uint8_t>(i);
		}
		const uint32_t s4 = ~target_crc;
		const uint8_t i3 = inv_top[s4 >> 24];
		const uint32_t x3 = s4 ^ tbl[i3];
		const uint8_t i2 = inv_top[x3 >> 16];
		const uint32_t x2 = x3 ^ (tbl[i2] >> 8);
		const uint8_t i1 = inv_top[(x2 >> 8) & 0xFFu];
		const uint32_t x1 = x2 ^ (tbl[i1] >> 16);
		const uint8_t i0 = inv_top[x1 & 0xFFu];
		uint32_t s = ~crc_before;
		std::string patch(4, '\0');
		const std::array<uint8_t, 4> idxs{i0, i1, i2, i3};
		for (std::size_t k = 0; k < 4; ++k) {
			patch[k] = static_cast<char>((s ^ idxs[k]) & 0xFFu);
			s = (s >> 8) ^ tbl[idxs[k]];
		}
		return patch;
	};

	// Final IDAT CRC itself spelling PK\x05\x06 (0x504B0506 big-endian).
	{
		const PolyglotImage base = embedArchive(small_cover, script, zipWithComment(std::string(4, '\0')));
		const std::span<const Byte> chunk = base.archive_chunk;
		// Hash "IDAT" through the byte just before the 4-byte comment.
		const uint32_t prefix_crc = crc32Update(0, chunk.subspan(4, chunk.size() - 4 - 4 - 4));
		const std::string patch = crc32PatchForTarget(prefix_crc, 0x504B0506u);
		expectEmbedRejected(small_cover, zipWithComment(patch),
			"final IDAT CRC forms a ZIP end-of-central-directory signature",
			"IDAT CRC equal to PK\\x05\\x06 is refused");
	}

	// EOCD signature straddling the end of the ZIP comment ("PK\x05") and the
	// first byte (0x06) of the final IDAT CRC.
	{
		const std::string template_comment("AA\x00\x00PK\x05", 7);
		const PolyglotImage base = embedArchive(small_cover, script, zipWithComment(template_comment));
		const std::span<const Byte> chunk = base.archive_chunk;
		const uint32_t prefix_crc = crc32Update(0, chunk.subspan(4, chunk.size() - 4 - 4 - template_comment.size()));
		std::string straddle;
		for (uint32_t v = 0; v < 65536; ++v) {
			std::string cand = template_comment;
			cand[0] = static_cast<char>(v & 0xFFu);
			cand[1] = static_cast<char>((v >> 8) & 0xFFu);
			const uint32_t c = crc32Update(prefix_crc,
				std::span<const Byte>(reinterpret_cast<const Byte*>(cand.data()), cand.size()));
			if ((c >> 24) == 0x06u && cand.find("PK\x05\x06"sv) == std::string::npos) {
				straddle = std::move(cand);
				break;
			}
		}
		expectTrue(!straddle.empty(), "found comment forming straddling PK\\x05 + 0x06 CRC signature");
		if (!straddle.empty()) {
			expectEmbedRejected(small_cover, zipWithComment(straddle),
				"final IDAT CRC forms a ZIP end-of-central-directory signature",
				"straddling comment + IDAT CRC EOCD signature is refused");
		}
	}
}

void testWindowsScriptsDisableCurrentDirectoryLookup() {
	// CMD would otherwise run a #, where, tar, java or interpreter planted in the
	// current directory (Downloads for a JAR, the extracted archive for the
	// rest). The Windows section must start with internal builtins only and set
	// NoDefaultCurrentDirectoryInExePath=1 on its very first line.
	constexpr std::string_view WINDOWS_PROLOGUE =
		"@echo off&setlocal EnableExtensions DisableDelayedExpansion&set \"NoDefaultCurrentDirectoryInExePath=1\"&set \"ERRORLEVEL=\"&set \"S=%SystemRoot%\\System32\"&cls\r\n";
	const std::array<std::pair<FileType, std::string_view>, 11> cases = {{
		{FileType::VIDEO_AUDIO, "media.mp4"}, {FileType::PDF, "document.pdf"},
		{FileType::PYTHON, "script.py"}, {FileType::JAVASCRIPT, "app.js"},
		{FileType::POWERSHELL, "script.ps1"}, {FileType::BASH_SHELL, "script.sh"},
		{FileType::WINDOWS_EXECUTABLE, "program.exe"}, {FileType::UNKNOWN_FILE_TYPE, "data.bin"},
		{FileType::FOLDER, "folder"}, {FileType::LINUX_EXECUTABLE, "program"},
		{FileType::JAR, "program.jar"},
	}};
	for (const auto& [file_type, filename] : cases) {
		const std::string script = script_builder_internal::buildScriptText(
			file_type, std::string(filename), UserArguments{});
		expectTrue(script.find("#&cls") == std::string::npos,
			std::format("{} Windows script never invokes external '#' command", filename));
		const std::size_t windows_start = script.find("\r\n@echo off&");
		expectTrue(windows_start != std::string::npos
			&& std::string_view(script).substr(windows_start + 2).starts_with(WINDOWS_PROLOGUE),
			std::format("{} Windows script disables current-directory program lookup on line 1", filename));
		expectTrue(script.find("NoDefaultCurrentDirectoryInExePath") == script.rfind("NoDefaultCurrentDirectoryInExePath"),
			std::format("{} Windows script sets it once", filename));
		// Built-in Windows tools use System32 (%S%) explicitly and runtime probes search only PATH for .exe.
		for (std::size_t at = script.find("where"); at != std::string::npos; at = script.find("where", at + 1)) {
			expectTrue(at >= 5 && std::string_view(script).substr(at - 5).starts_with("\"%S%\\where.exe\" $PATH:"),
				std::format("{} runtime check uses System32\\where.exe and searches only PATH", filename));
		}
	}
}

// Every code point the sanitized text decodes to, with stray bytes reported
// as negative values, so a test can check what a terminal would see.
std::vector<long> displayedCodePoints(std::string_view text) {
	std::vector<long> points;
	for (std::size_t i = 0; i < text.size();) {
		const std::size_t length = utf8SequenceLength(text, i);
		const auto lead = static_cast<unsigned char>(text[i]);
		if (lead < 0x80) {
			points.push_back(lead);
			++i;
		} else if (length == 0) {
			points.push_back(-static_cast<long>(lead));
			++i;
		} else {
			long value = lead & (0x7F >> length);
			for (std::size_t k = 1; k < length; ++k) value = (value << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
			points.push_back(value);
			i += length;
		}
	}
	return points;
}

bool showsTerminalControl(std::string_view text) {
	return std::ranges::any_of(displayedCodePoints(text), [](long point) {
		return (point >= 0 && point < 0x20) || point == 0x7F || (point >= 0x80 && point <= 0x9F)
			|| (point < 0 && -point >= 0x80 && -point <= 0x9F);
	});
}

void testDiagnosticsNeutralizeC1Controls() {
	using namespace std::string_literals;
	const std::array<std::pair<std::string, std::string>, 16> cases = {{
		{"a\x1b[2Jb", "a?[2Jb"},                  // ESC
		{"\xC2\x9B" "2J", "?2J"},                   // U+009B CSI
		{"\xC2\x9D" "0;title\x07", "?0;title?"},    // U+009D OSC, BEL
		{"\xC2\x80\xC2\x9F", "??"},                 // both ends of C1
		{"\x9B" "2J", "?2J"},                       // bare 8-bit CSI
		{"\xE0\x9B" "x", "\xE0?x"},                 // C1 byte in a broken sequence
		{"\xC0\x9B", "\xC0?"},                      // overlong form
		{"caf\xC3\xA9 \xE2\x82\xAC \xE6\x97\xA5\xF0\x9F\x99\x82", "caf\xC3\xA9 \xE2\x82\xAC \xE6\x97\xA5\xF0\x9F\x99\x82"},
		{"\xC2\xA0nbsp", "\xC2\xA0nbsp"},           // U+00A0 is not a control
		{"latin1 \xE9", "latin1 \xE9"},             // stray byte above C1 kept
		{"tail\xC2", "tail\xC2"},                   // truncated sequence
		{"del\x7F", "del?"},
		{"a\xE2\x80\xAE" "txt.exe", "a?txt.exe"},     // U+202E right-to-left override
		{"\xD8\x9C\xE2\x80\x8E\xE2\x80\x8F\xE2\x80\xA8\xE2\x81\xA6\xE2\x81\xA9", "??????"},
		{"\xE2\x80\x8D\xE2\x80\xA7\xE2\x80\xAF\xE2\x81\xA5\xE2\x81\xAA", "\xE2\x80\x8D\xE2\x80\xA7\xE2\x80\xAF\xE2\x81\xA5\xE2\x81\xAA"},
		{"\xD8\x9B\xD8\xB9", "\xD8\x9B\xD8\xB9"},   // Arabic text kept
	}};
	for (std::size_t i = 0; i < cases.size(); ++i) {
		expectTrue(sanitizeForDisplay(cases[i].first) == cases[i].second,
			std::format("sanitizeForDisplay case {}", i));
	}
	// Every one- and two-byte input, and each followed by a continuation byte:
	// nothing a terminal would read as a control survives.
	unsigned leaks = 0;
	for (unsigned a = 0; a < 256; ++a) {
		for (unsigned b = 0; b < 256; ++b) {
			const std::string text{static_cast<char>(a), static_cast<char>(b), '\x9B'};
			leaks += showsTerminalControl(sanitizeForDisplay(text));
		}
	}
	expectTrue(leaks == 0, std::format("no terminal control survives sanitizing ({} leaks)", leaks));
	{
		(void)std::fflush(stderr);
		int pipe_fds[2]{-1, -1};
		const int saved_err = ::dup(STDERR_FILENO);
		if (::pipe(pipe_fds) != 0 || saved_err < 0 || ::dup2(pipe_fds[1], STDERR_FILENO) < 0) {
			throw std::runtime_error("Could not redirect stderr for writeSanitizedError test.");
		}
		(void)::close(pipe_fds[1]);
		writeSanitizedError("line one\n\xC2\x9B" "2J\r\nline three");
		(void)std::fflush(stderr);
		(void)::dup2(saved_err, STDERR_FILENO);
		(void)::close(saved_err);
		std::string captured;
		char buf[128];
		for (ssize_t n; (n = ::read(pipe_fds[0], buf, sizeof(buf))) > 0;) {
			captured.append(buf, static_cast<std::size_t>(n));
		}
		(void)::close(pipe_fds[0]);
		expectTrue(captured == "\nline one\n?2J?\nline three\n\n",
			"writeSanitizedError keeps line breaks only");
	}

	// Archive diagnostics that quote an entry name before the UTF-8 name check
	// (which itself refuses C1 code points) has run.
	const auto message_for = [](const vBytes& archive) {
		try {
			(void)analyzeArchive(archive, true);
		} catch (const std::exception& e) {
			return std::string(e.what());
		}
		return std::string("accepted");
	};
	const std::string unsafe_name = "../\xC2\x9B" "2Jevil.py"s;
	const std::string unsafe = message_for(makeWrappedSingleFileZip(unsafe_name, "x", {}));
	expectContains(unsafe, "../?2Jevil.py", "unsafe path diagnostic shows the C1 control neutralized");
	expectTrue(!showsTerminalControl(unsafe), "unsafe path diagnostic carries no terminal control");
	// A local name gets no UTF-8 check of its own, only the path checks.
	const std::string local_name = "../\xC2\x9D" "0;x\xC2\x9C.py"s;
	const std::string local = message_for(makeWrappedSingleFileZip("main.py", "x", { .local_name = local_name }));
	expectContains(local, "Unsafe local archive entry path detected: \"../?0;x?.py\"",
		"unsafe local path diagnostic shows the C1 controls neutralized");
	expectTrue(!showsTerminalControl(local), "unsafe local path diagnostic carries no terminal control");
}

void testTemplateDelimitersInArgumentsAreLiteral() {
	// The renderer scans only the template, so placeholder-looking input is
	// emitted as an ordinary quoted argument.
	const UserArguments arguments{"{{WINDOWS_ARGS}} {{x", "{{LINUX_ARGS}}"};
	const std::string script = script_builder_internal::buildScriptText(FileType::PYTHON, "main.py", arguments);
	expectContains(script, "'{{WINDOWS_ARGS}}' '{{x'", "Linux arguments keep literal braces");
	expectContains(script, "\"{{LINUX_ARGS}}\"", "Windows arguments keep literal braces");
}

void testLinuxExtractionRetainsVersionNumbers() {
	// -V keeps Info-ZIP from stripping ";<digits>" suffixes, so extracted names
	// match the validated central-directory names.
	const std::string script = script_builder_internal::buildScriptText(
		FileType::PYTHON, "main.py", UserArguments{});
	expectContains(script, "unzip -qoV", "Linux extraction passes -V to retain version numbers");
}

void testLinuxPowershellUsesFileFlag() {
	const std::string script = script_builder_internal::buildScriptText(
		FileType::POWERSHELL, "app.ps1", UserArguments{});
	expectContains(script, R"(pwsh -File "$ITEM")",
		"Linux PowerShell template invokes pwsh with -File");
	expectTrue(script.find(R"(pwsh "$ITEM")") == std::string::npos,
		"Linux PowerShell template does not invoke pwsh without -File");
}

void testPosixDoubleQuotedBackslashes() {
	using script_builder_internal::splitPosixArguments;
	const std::vector<std::pair<std::string_view, std::vector<std::string>>> cases = {
		{R"("C:\Users\nick")", {R"(C:\Users\nick)"}},
		{R"("\d+\.\w+\s")", {R"(\d+\.\w+\s)"}},
		{R"("a\ b" "it\'s")", {R"(a\ b)", R"(it\'s)"}},
		{R"("\#\;\&\(\)\{\}\!\%\/\-\_")", {R"(\#\;\&\(\)\{\}\!\%\/\-\_)"}},
		{R"("a\$b\`c\"d\\e")", {R"(a$b`c"d\e)"}},
		{R"("\\q" "\\\q" "\\\\q")", {R"(\q)", R"(\\q)", R"(\\q)"}},
		{R"("a\q"'b\z'c\ d)", {R"(a\qb\zc d)"}},
		{R"('C:\Users\nick' one\ two C:\Users\nick)", {R"(C:\Users\nick)", "one two", "C:Usersnick"}},
		{R"("" '' a""b "path\\")", {"", "", "ab", R"(path\)"}},
		{R"("$HOME" "`printf literal`" "*.txt")", {"$HOME", "`printf literal`", "*.txt"}}
	};
	for (const auto& [input, expected] : cases) {
		expectTrue(splitPosixArguments(input, "Linux arguments") == expected,
			std::format("POSIX argument split preserves expected bytes for {}", input));
	}

	for (const std::string_view input : {R"(unfinished\)", R"("unfinished\)", R"("unfinished\")", R"('unfinished)"}) {
		expectThrows([&] { (void)splitPosixArguments(input, "Linux arguments"); },
			"POSIX argument splitter rejects unfinished escapes or quotes");
	}
	for (const char control : {'\n', '\r', '\t'}) {
		UserArguments arguments;
		arguments.linux_args = std::string("\"a\\") + control + "b\"";
		expectThrows([&] {
			(void)script_builder_internal::buildScriptText(FileType::PYTHON, "main.py", arguments);
		}, "script rendering rejects control characters in quoted arguments");
	}
}

void testWindowsArgumentBackslashesAndQuotes() {
	const auto script = [](std::string_view arguments) {
		return script_builder_internal::buildScriptText(
			FileType::PYTHON, "main.py", UserArguments{ .linux_args = "", .windows_args = std::string(arguments) });
	};
	// Input as typed, and the quoted form CMD must receive. As in the Microsoft
	// C runtime, backslashes are literal unless a double quote follows them.
	const std::vector<std::pair<std::string_view, std::string_view>> cases = {
		{R"(C:\dir\file next)", R"( "C:\dir\file" "next")"},
		{R"(C:\dir\ next)", R"( "C:\dir\\" "next")"},
		{R"(\\host\share)", R"( "\\host\share")"},
		{R"("two words" three)", R"( "two words" "three")"},
		{R"(a\\"b c")", R"( "a\b c")"},
		{R"("C:\my dir\\" next)", R"( "C:\my dir\\" "next")"},
		{R"(a"" "" b)", R"( "a" "" "b")"},
	};
	for (const auto& [input, expected] : cases) {
		expectContains(script(input), expected, std::format("Windows argument split of {}", input));
	}

	const auto expectRefused = [&](std::string_view input, std::string_view reason) {
		try {
			(void)script(input);
			expectTrue(false, std::format("Windows arguments {} were accepted", input));
		}
		catch (const std::exception& e) {
			expectContains(e.what(), reason, std::format("Windows arguments {}", input));
		}
	};
	// \" and a doubled quote inside quotes both mean a literal quote, which the
	// CMD quoting refuses.
	for (const std::string_view input : {R"(a\"b)", R"(a\\\"b)", R"("a""b")"}) {
		expectRefused(input, "contains a literal double quote");
	}
	for (const std::string_view input : {R"("open)", R"(a "b\")", R"(a\\"b)"}) {
		expectRefused(input, "contain unmatched double quotes");
	}
}

void testExtractionTemplatesFitTheChunkLimit() {
	const std::array<std::pair<FileType, std::string_view>, 10> cases = {{
		{FileType::VIDEO_AUDIO, "movie.mp4"},
		{FileType::PDF, "document.pdf"},
		{FileType::PYTHON, "main.py"},
		{FileType::POWERSHELL, "script.ps1"},
		{FileType::BASH_SHELL, "script.sh"},
		{FileType::WINDOWS_EXECUTABLE, "program.exe"},
		{FileType::UNKNOWN_FILE_TYPE, "readme.txt"},
		{FileType::FOLDER, "docs/"},
		{FileType::LINUX_EXECUTABLE, "program"},
		{FileType::JAR, "program.jar"}
	}};
	const UserArguments arguments{"--flag 'two words'", "--flag \"two words\""};
	for (const auto& [type, filename] : cases) {
		try {
			const auto chunk = buildExtractionScript(type, std::string(filename), arguments);
			expectTrue(chunk.size() <= MAX_SCRIPT_SIZE + CHUNK_FIELDS_COMBINED_LENGTH,
				std::format("{} extraction chunk fits with representative arguments", filename));
		}
		catch (const std::exception& e) {
			expectTrue(false, std::format("{} extraction chunk could not be built: {}", filename, e.what()));
		}
	}
}

void testExtractionScriptLimitLeavesRoomForArguments() {
	// The script is stored in an iCCP chunk, which X-Twitter keeps only up to 10 KB.
	static_assert(MAX_SCRIPT_SIZE + CHUNK_FIELDS_COMBINED_LENGTH <= 10 * 1024,
		"extraction script must fit an iCCP chunk X-Twitter keeps");
	// The largest template (PowerShell) still takes a few hundred bytes of
	// arguments for each platform...
	const UserArguments roomy{std::string(200, 'l'), std::string(200, 'w')};
	try {
		const auto chunk = buildExtractionScript(FileType::POWERSHELL, "script.ps1", roomy);
		expectTrue(chunk.size() <= MAX_SCRIPT_SIZE + CHUNK_FIELDS_COMBINED_LENGTH,
			"PowerShell chunk with 200-byte arguments fits");
	}
	catch (const std::exception& e) {
		expectTrue(false, std::format("PowerShell script with 200-byte arguments refused: {}", e.what()));
	}
	// A length with high byte 0x0A used to exhaust the padding loop.
	try {
		(void)buildExtractionScript(FileType::PYTHON, "main.py", {std::string(800, 'x'), ""});
		expectTrue(false, "oversized Python script accepted");
	}
	catch (const std::runtime_error& e) {
		expectContains(e.what(), "Script Size Error", "size checked before padding");
	}
	// ...and the limit is still enforced.
	const UserArguments oversized{std::string(MAX_SCRIPT_SIZE, 'l'), ""};
	expectThrows([&] { (void)buildExtractionScript(FileType::POWERSHELL, "script.ps1", oversized); },
		"extraction script over MAX_SCRIPT_SIZE is refused");
}

void testHeaderProblemBytesCoverWindowsLineBreaks() {
	// CMD as well as bash skims the PNG header as script text: a bare CR (in
	// case CMD breaks the line there) and Ctrl-Z (which CMD reads as a line
	// feed) are refused alongside bash's line feed, and so is the % that would
	// pair with one in the Linux script and expand the REM between them away.
	for (const Byte value : {Byte{0x0A}, Byte{0x0D}, Byte{0x1A}, Byte{0x25}}) {
		expectTrue(isLinuxProblemMetacharacter(value),
			std::format("header byte 0x{:02X} is refused", value));
	}
	// The iCCP length byte that a shell may skim is padded past every
	// problem byte, whatever the script length.
	unsigned unsafe_lengths = 0;
	for (std::size_t argument_length = 1; argument_length <= 600; ++argument_length) {
		const UserArguments arguments{std::string(argument_length, 'a'), "fixed"};
		const auto chunk = buildExtractionScript(FileType::JAR, "program.jar", arguments);
		unsafe_lengths += isLinuxProblemMetacharacter(chunk[3]);
	}
	expectTrue(unsafe_lengths == 0,
		std::format("iCCP length byte avoids every problem byte ({} unsafe)", unsafe_lengths));
}

void testCommentByteInChunkLengthIsPadded() {
	// The iCCP data includes 16 bytes in addition to the extraction script.
	// Vary only the Linux argument to find a length whose low byte is '#'.
	for (std::size_t argument_length = 1; argument_length <= 256; ++argument_length) {
		const UserArguments arguments{std::string(argument_length, 'a'), "fixed"};
		const auto script = script_builder_internal::buildScriptText(
			FileType::JAR, "program.jar", arguments);
		const std::size_t unpadded_length = script.size() + 16;
		if ((unpadded_length & 0xFF) != 0x23) {
			continue;
		}

		const auto chunk = buildExtractionScript(FileType::JAR, "program.jar", arguments);
		const auto length = readBe32(chunk, 0);
		expectTrue(length == unpadded_length + 7,
			"iCCP length ending in '#' receives padding");
		expectTrue(chunk[3] == 0x2A,
			"padding replaces the comment byte with a safe length byte");
		expectTrue(length + CHUNK_FIELDS_COMBINED_LENGTH == chunk.size(),
			"padded iCCP length matches the chunk size");
		expectTrue(std::search(chunk.begin(), chunk.end(), script.begin(), script.end()) != chunk.end(),
			"length padding preserves the script text");
		expectTrue(readBe32(chunk, chunk.size() - 4)
			== ::crc32_z(0, chunk.data() + 4, chunk.size() - 8),
			"padded iCCP has a valid CRC");
		return;
	}
	expectTrue(false, "could not construct an iCCP length ending in '#'");
}

void testInfoBannerUsesSharedVersion() {
	const fs::path capture_path = fs::temp_directory_path()
		/ std::format("pdvzip-info-{}.txt", ::getpid());
	const int saved_stdout = ::dup(STDOUT_FILENO);
	if (saved_stdout < 0) {
		std::println(std::cerr, "FAIL: dup(STDOUT_FILENO) failed");
		++g_failures;
		return;
	}

	const int capture_fd = ::open(capture_path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (capture_fd < 0) {
		::close(saved_stdout);
		std::println(std::cerr, "FAIL: open() for info-banner capture failed");
		++g_failures;
		return;
	}

	std::fflush(stdout);
	if (::dup2(capture_fd, STDOUT_FILENO) < 0) {
		::close(capture_fd);
		::close(saved_stdout);
		std::println(std::cerr, "FAIL: dup2() for info-banner capture failed");
		++g_failures;
		return;
	}

	displayInfo();
	std::fflush(stdout);

	::dup2(saved_stdout, STDOUT_FILENO);
	::close(saved_stdout);

	if (::lseek(capture_fd, 0, SEEK_SET) < 0) {
		::close(capture_fd);
		fs::remove(capture_path);
		std::println(std::cerr, "FAIL: lseek() for info-banner capture failed");
		++g_failures;
		return;
	}

	std::string banner;
	char buf[4096];
	for (;;) {
		const ssize_t n = ::read(capture_fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (n == 0) {
			break;
		}
		banner.append(buf, static_cast<std::size_t>(n));
	}
	::close(capture_fd);
	fs::remove(capture_path);

	expectContains(banner, std::format("PDVZIP v{}", PDVZIP_VERSION),
		"info banner uses PDVZIP_VERSION");
	expectTrue(banner.find("v4.7") == std::string::npos,
		"info banner does not advertise the previous version");

	const std::size_t warning_pos = banner.find("Security warning:");
	const std::size_t exec_pos = banner.find("Opening a trusted file");
	expectTrue(warning_pos != std::string::npos,
		"info banner includes a security warning heading");
	expectTrue(warning_pos != std::string::npos && exec_pos != std::string::npos && warning_pos < exec_pos,
		"info banner shows the security warning before execution instructions");
	expectContains(banner, "pdvzip images can contain executable software.",
		"info banner warns that images can contain executable software");
	expectContains(banner, "access to your account and files with your current permissions.",
		"info banner warns about execution permissions");
	expectContains(banner, "trusted source",
		"info banner advises executing only files from trusted sources");
	expectContains(banner, "Extract and inspect unfamiliar archives without launching their contents",
		"info banner advises inspecting unfamiliar archives without launching them");
}

bool directoryHasPolyglotOutput(const fs::path& dir) {
	for (const auto& entry : fs::directory_iterator(dir)) {
		const auto name = entry.path().filename().string();
		if (name.starts_with("pzip_") || name.starts_with("pjar_")) {
			return true;
		}
	}
	return false;
}

void testOutputNameExhaustionPreservesExistingFiles() {
	const fs::path previous = fs::current_path();
	std::string directory_template = (fs::temp_directory_path()
		/ "pdvzip-name-exhaustion-XXXXXX").string();
	const char* created_directory = ::mkdtemp(directory_template.data());
	if (!created_directory) {
		throw std::runtime_error("Could not create output-name regression directory.");
	}

	struct Cleanup {
		fs::path previous;
		fs::path temporary;
		~Cleanup() {
			std::error_code ec;
			fs::current_path(previous, ec);
			fs::remove_all(temporary, ec);
		}
	} cleanup{previous, fs::path(created_directory)};

	for (const bool is_zip_file : {true, false}) {
		const std::string_view prefix = is_zip_file ? "pzip_" : "pjar_";
		const fs::path directory = cleanup.temporary / prefix;
		fs::create_directory(directory);
		fs::current_path(directory);

		// Occupy the complete name space so every random candidate collides.
		// Empty regular files avoid allocating a data block for every fixture.
		constexpr std::size_t EXPECTED_FILES = 90000;
		for (int number = 10000; number <= 99999; ++number) {
			std::ofstream existing(std::format("{}{}.png", prefix, number),
				std::ios::binary | std::ios::out | std::ios::noreplace);
			if (!existing) {
				throw std::runtime_error("Could not populate output-name regression directory.");
			}
			existing.close();
			if (!existing) {
				throw std::runtime_error("Could not finalize output-name regression fixture.");
			}
		}

		std::string error;
		try {
			const vBytes payload{Byte{0x41}};
			const std::array<std::span<const Byte>, 1> parts{payload};
			writePolyglotFile(parts, is_zip_file);
		}
		catch (const std::exception& e) {
			error = e.what();
		}
		expectTrue(error == "Write File Error: Unable to create a unique output file.",
			std::format("{} exhaustion reports creation failure", prefix));

		std::size_t remaining_files = 0;
		bool unchanged_files = true;
		for (const auto& entry : fs::directory_iterator(directory)) {
			++remaining_files;
			unchanged_files = unchanged_files && entry.is_regular_file() && entry.file_size() == 0;
		}
		expectTrue(remaining_files == EXPECTED_FILES,
			std::format("{} exhaustion preserves every pre-existing file", prefix));
		expectTrue(unchanged_files,
			std::format("{} exhaustion leaves existing file contents unchanged", prefix));

		fs::current_path(cleanup.temporary);
		fs::remove_all(directory);
	}
}

void testWriteFailureRemovesPartialFile() {
	const fs::path tmp = fs::temp_directory_path()
		/ std::format("pdvzip-write-test-{}", ::getpid());
	fs::create_directories(tmp);
	const fs::path previous = fs::current_path();
	fs::current_path(tmp);

	struct rlimit old_lim{};
	if (::getrlimit(RLIMIT_FSIZE, &old_lim) != 0) {
		fs::current_path(previous);
		fs::remove_all(tmp);
		std::println(std::cerr, "FAIL: getrlimit(RLIMIT_FSIZE) failed");
		++g_failures;
		return;
	}

	struct sigaction old_sa{};
	struct sigaction ign{};
	std::memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	if (::sigaction(SIGXFSZ, &ign, &old_sa) != 0) {
		fs::current_path(previous);
		fs::remove_all(tmp);
		std::println(std::cerr, "FAIL: sigaction(SIGXFSZ) failed");
		++g_failures;
		return;
	}

	struct rlimit tiny = old_lim;
	tiny.rlim_cur = 1;
	if (::setrlimit(RLIMIT_FSIZE, &tiny) != 0) {
		::sigaction(SIGXFSZ, &old_sa, nullptr);
		fs::current_path(previous);
		fs::remove_all(tmp);
		std::println(std::cerr, "FAIL: setrlimit(RLIMIT_FSIZE) failed");
		++g_failures;
		return;
	}

	bool threw = false;
	try {
		const vBytes payload(64 * 1024, Byte{0x41});
		const std::array<std::span<const Byte>, 1> parts{payload};
		writePolyglotFile(parts, true);
	}
	catch (const std::exception&) {
		threw = true;
	}

	const bool leftover = directoryHasPolyglotOutput(tmp);

	::setrlimit(RLIMIT_FSIZE, &old_lim);
	::sigaction(SIGXFSZ, &old_sa, nullptr);
	fs::current_path(previous);
	fs::remove_all(tmp);

	expectTrue(threw, "writePolyglotFile throws when the write cannot complete");
	expectTrue(!leftover, "writePolyglotFile removes the partial output file");
}

void testUnreferencedZipDataIsRejected() {
	const auto buildLocal = [](std::string_view name, std::string_view payload) {
		const uint32_t crc = static_cast<uint32_t>(::crc32(
			::crc32(0L, Z_NULL, 0),
			reinterpret_cast<const Bytef*>(payload.data()),
			static_cast<uInt>(payload.size())));
		vBytes local;
		appendLe32(local, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
		appendLe16(local, 20);
		appendLe16(local, 0);
		appendLe16(local, 0);
		appendLe16(local, 0);
		appendLe16(local, 0);
		appendLe32(local, crc);
		appendLe32(local, static_cast<uint32_t>(payload.size()));
		appendLe32(local, static_cast<uint32_t>(payload.size()));
		appendLe16(local, static_cast<uint16_t>(name.size()));
		appendLe16(local, 0);
		appendBytes(local, name);
		appendBytes(local, payload);
		return std::pair{std::move(local), crc};
	};
	const auto buildCentral = [](std::string_view name, std::size_t size, uint32_t crc, uint32_t local_offset) {
		vBytes central;
		appendLe32(central, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
		appendLe16(central, 0x0314);
		appendLe16(central, 20);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe32(central, crc);
		appendLe32(central, static_cast<uint32_t>(size));
		appendLe32(central, static_cast<uint32_t>(size));
		appendLe16(central, static_cast<uint16_t>(name.size()));
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe16(central, 0);
		appendLe32(central, static_cast<uint32_t>(0100644) << 16);
		appendLe32(central, local_offset);
		appendBytes(central, name);
		return central;
	};
	const auto wrapRaw = [](const vBytes& local, const vBytes& central, uint16_t count) {
		vBytes zip;
		zip.insert(zip.end(), local.begin(), local.end());
		zip.insert(zip.end(), central.begin(), central.end());
		appendLe32(zip, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
		appendLe16(zip, 0);
		appendLe16(zip, 0);
		appendLe16(zip, count);
		appendLe16(zip, count);
		appendLe32(zip, static_cast<uint32_t>(central.size()));
		appendLe32(zip, static_cast<uint32_t>(local.size()));
		appendLe16(zip, 0);

		vBytes wrapped(8 + zip.size() + 4, 0);
		wrapped[4] = 'I';
		wrapped[5] = 'D';
		wrapped[6] = 'A';
		wrapped[7] = 'T';
		std::copy(zip.begin(), zip.end(), wrapped.begin() + 8);
		writeBe32(wrapped, 0, zip.size());
		return wrapped;
	};

	const auto [hidden_local, hidden_crc] = buildLocal("../evil.txt", "hidden");
	(void)hidden_crc;
	const auto [real_local, real_crc] = buildLocal("main.py", "print(1)");
	const auto [second_local, second_crc] = buildLocal("data.txt", "ok");

	// Leading unreferenced local header at offset 0.
	vBytes leading = hidden_local;
	const uint32_t real_offset = static_cast<uint32_t>(leading.size());
	leading.insert(leading.end(), real_local.begin(), real_local.end());
	expectArchiveRejected(
		wrapRaw(leading, buildCentral("main.py", 8, real_crc, real_offset), 1),
		"unreferenced data outside local ZIP entries",
		"unreferenced local header at offset 0");

	// Gap between two referenced entries.
	vBytes gapped = real_local;
	appendBytes(gapped, "GAP!");
	const uint32_t second_offset = static_cast<uint32_t>(gapped.size());
	gapped.insert(gapped.end(), second_local.begin(), second_local.end());
	vBytes two_central = buildCentral("main.py", 8, real_crc, 0);
	const vBytes second_central = buildCentral("data.txt", 2, second_crc, second_offset);
	two_central.insert(two_central.end(), second_central.begin(), second_central.end());
	expectArchiveRejected(
		wrapRaw(gapped, two_central, 2),
		"unreferenced data outside local ZIP entries",
		"gap between local ZIP entries");

	// Trailing gap between last local entry and central directory.
	vBytes trailing = real_local;
	appendBytes(trailing, "TAIL");
	expectArchiveRejected(
		wrapRaw(trailing, buildCentral("main.py", 8, real_crc, 0), 1),
		"unreferenced data outside local ZIP entries",
		"trailing gap before central directory");

	// Local header variable fields crossing into central directory.
	vBytes crossed = real_local;
	crossed[28] = 32;
	crossed[29] = 0;
	expectArchiveRejected(
		wrapRaw(crossed, buildCentral("main.py", 8, real_crc, 0), 1),
		"Local file header extends into the central directory",
		"local header extra field extending past central_start");
}

void testScriptsAvoidBashismsAndCleanWindowsFolderPath() {
	const std::array<std::pair<FileType, std::string_view>, 11> cases = {{
		{FileType::VIDEO_AUDIO, "media.mp4"}, {FileType::PDF, "document.pdf"},
		{FileType::PYTHON, "script.py"}, {FileType::JAVASCRIPT, "app.js"},
		{FileType::POWERSHELL, "script.ps1"}, {FileType::BASH_SHELL, "script.sh"},
		{FileType::WINDOWS_EXECUTABLE, "program.exe"}, {FileType::UNKNOWN_FILE_TYPE, "data.bin"},
		{FileType::FOLDER, "docs/"}, {FileType::LINUX_EXECUTABLE, "program"},
		{FileType::JAR, "META-INF/MANIFEST.MF"},
	}};
	for (const auto& [file_type, filename] : cases) {
		const std::string script = script_builder_internal::buildScriptText(
			file_type, std::string(filename), UserArguments{});
		expectTrue(script.find("${0/#") == std::string::npos,
			std::format("{} template avoids bash substring replacement", filename));
		expectTrue(script.find("&>") == std::string::npos,
			std::format("{} template avoids bash &> redirection", filename));
	}
	const std::string folder_script = script_builder_internal::buildScriptText(
		FileType::FOLDER, "docs/", UserArguments{});
	expectContains(folder_script, R"(start "" ".\docs")",
		"Windows folder command strips trailing directory slash");
	expectTrue(folder_script.find(R"(".\docs\\")") == std::string::npos,
		"Windows folder command does not emit doubled trailing backslash");
}

void testUtf8SequenceLengthAndEmptyArgv0Fallback() {
	expectTrue(utf8SequenceLength("", 0) == 0, "utf8SequenceLength rejects empty string at index 0");
	expectTrue(utf8SequenceLength("abc", 3) == 0, "utf8SequenceLength rejects index == size");
	expectTrue(utf8SequenceLength("abc", 99) == 0, "utf8SequenceLength rejects index > size");

	for (const char* raw_prog : {"", "/"}) {
		char prog_buf[4]{};
		std::strncpy(prog_buf, raw_prog, sizeof(prog_buf) - 1);
		char* argv[] = { prog_buf, nullptr };
		try {
			(void)ProgramArgs::parse(1, argv);
			expectTrue(false, "invalid arg count must throw usage");
		}
		catch (const std::exception& e) {
			expectContains(e.what(), "Usage: pdvzip ",
				"empty argv[0] basename falls back to pdvzip");
		}
	}
}

void testEmbedChunksSelfContainedAndCanonicalIend() {
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	vBytes bad_image(0x21 + 12, Byte{0xAA});
	vBytes script(20, Byte{0x55});
	vBytes archive = makeWrappedSingleFileZip("main.py", "print(1)");

	try {
		(void)embedArchive(bad_image, script, archive);
		expectTrue(false, "non-canonical IEND was accepted by embedChunks");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "canonical IEND", "embedChunks rejects non-canonical IEND");
	}

	vBytes good_image(0x21 + 12, Byte{0xAA});
	std::copy(iend.begin(), iend.end(), good_image.end() - 12);
	std::fill(archive.begin(), archive.begin() + 8, Byte{0});
	const std::size_t expected_len = archive.size() - CHUNK_FIELDS_COMBINED_LENGTH;
	const PolyglotImage polyglot = embedArchive(good_image, script, archive);
	expectTrue(readBe32(polyglot.archive_chunk, 0) == expected_len,
		"embedChunks populates archive IDAT chunk length");
	expectTrue(polyglot.archive_chunk[4] == 'I' && polyglot.archive_chunk[5] == 'D'
		&& polyglot.archive_chunk[6] == 'A' && polyglot.archive_chunk[7] == 'T',
		"embedChunks populates archive IDAT chunk type");
}

void testOemCreatorsAreRewrittenForNonAsciiNames() {
	struct Case {
		std::string_view name;
		uint16_t made_by;
		uint16_t expected;
	};
	constexpr std::string_view NAME = "\xC3\xBB.py";
	constexpr Case cases[] = {
		// UnZip translates these names from an OEM code page despite the UTF-8 flag.
		{ NAME, 0x0000, 0x0B14 }, { NAME, 0x0014, 0x0B14 }, { NAME, 0x003F, 0x0B14 },
		{ NAME, 0x0614, 0x0B14 }, { NAME, 0x0B32, 0x0B14 },
		// These are read as UTF-8, and Unix entries need their host for permissions.
		{ NAME, 0x0314, 0x0314 }, { NAME, 0x033F, 0x033F }, { NAME, 0x0B3F, 0x0B3F }, { NAME, 0x1314, 0x1314 },
		// ASCII names are the same in every code page.
		{ "main.py", 0x0014, 0x0014 }, { "main.py", 0x0B32, 0x0B32 },
	};
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	vBytes image(0x21 + 12, Byte{0xAA});
	std::copy(iend.begin(), iend.end(), image.end() - 12);
	for (const Case& test : cases) {
		const vBytes archive = makeWrappedSingleFileZip(test.name, "x",
			{ .version_made_by = test.made_by, .flags = 0x0800 });
		const std::size_t central = 8 + 30 + test.name.size() + 1;
		const PolyglotImage polyglot = embedArchive(image, vBytes(20, Byte{0x55}), archive);
		const uint16_t actual = readLe16(polyglot.archive_chunk, central + ZIP_CENTRAL_VERSION_MADE_BY);
		expectTrue(actual == test.expected, std::format(
			"creator {:#06x} for \"{}\" becomes {:#06x} (got {:#06x})", test.made_by, test.name, test.expected, actual));
	}
}

void testStdinPromptCrlfAndEofHandling() {
	const auto runPrompt = [](const std::string& input) {
		int pipe_fds[2] = {-1, -1};
		if (::pipe(pipe_fds) != 0) {
			throw std::runtime_error("Could not create pipe for stdin prompt test.");
		}
		std::size_t written = 0;
		while (written < input.size()) {
			const ssize_t rc = ::write(pipe_fds[1], input.data() + written, input.size() - written);
			if (rc < 0 && errno == EINTR) continue;
			if (rc <= 0) {
				(void)::close(pipe_fds[0]);
				(void)::close(pipe_fds[1]);
				throw std::runtime_error("Could not populate pipe for stdin prompt test.");
			}
			written += static_cast<std::size_t>(rc);
		}
		(void)::close(pipe_fds[1]);

		const int saved = ::dup(STDIN_FILENO);
		if (::dup2(pipe_fds[0], STDIN_FILENO) < 0) {
			(void)::close(pipe_fds[0]);
			if (saved >= 0) (void)::close(saved);
			throw std::runtime_error("Could not redirect stdin for prompt test.");
		}
		(void)::close(pipe_fds[0]);
		std::clearerr(stdin);

		struct StdinRestore {
			int saved_fd;
			~StdinRestore() {
				// Drain any unread bytes left in stdio's stdin buffer before restoring fd 0.
				while (std::getchar() != EOF) {}
				std::clearerr(stdin);
				if (saved_fd >= 0) {
					(void)::dup2(saved_fd, STDIN_FILENO);
					(void)::close(saved_fd);
				}
			}
		} restore{saved};

		return promptForArguments(FileType::PYTHON);
	};

	const UserArguments crlf = runPrompt("--flag value\r\n--win arg\r\n");
	expectTrue(crlf.linux_args == "--flag value" && crlf.windows_args == "--win arg",
		"promptForArguments strips CRLF endings from both lines");

	const UserArguments boundary = runPrompt(std::string(1023, 'a') + "\r\n" + std::string(1024, 'b') + "\r\n");
	expectTrue(boundary.linux_args.size() == 1023 && boundary.windows_args.size() == 1024,
		"promptForArguments accepts 1023+CRLF and 1024+CRLF lines");

	const UserArguments single_eof = runPrompt("--only-linux");
	expectTrue(single_eof.linux_args == "--only-linux" && single_eof.windows_args.empty(),
		"promptForArguments handles EOF after first prompt cleanly");

	expectThrows([&] {
		(void)runPrompt(std::string(1025, 'x') + "\r\n");
	}, "promptForArguments rejects 1025-byte CRLF line");

	expectThrows([&] {
		(void)runPrompt(std::string(1024, 'x') + "\ry\n");
	}, "promptForArguments rejects 1024 bytes followed by CR and non-LF");

	expectThrows([&] {
		(void)runPrompt(std::string(1024, 'x') + "\r");
	}, "promptForArguments rejects 1024 bytes followed by bare CR at EOF");

	const UserArguments bare_cr_eof = runPrompt("foo\r");
	expectTrue(bare_cr_eof.linux_args == "foo\r",
		"promptForArguments preserves trailing bare CR at EOF for control-char validation");
	expectThrows([&] {
		(void)buildExtractionScript(FileType::PYTHON, "main.py", bare_cr_eof);
	}, "buildExtractionScript rejects trailing bare CR preserved at EOF");

	const UserArguments interior_cr = runPrompt("a\rb\r\n\r\n");
	expectTrue(interior_cr.linux_args == "a\rb",
		"promptForArguments preserves interior CR for downstream control-char validation");
	expectThrows([&] {
		(void)buildExtractionScript(FileType::PYTHON, "main.py", interior_cr);
	}, "buildExtractionScript rejects interior CR preserved from stdin");
}

void testUnreadableStdinIsAnError() {
	// Reading a directory fails with EISDIR, which libstdc++ shows as end-of-file.
	const int saved = ::dup(STDIN_FILENO);
	const int directory = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (directory < 0 || ::dup2(directory, STDIN_FILENO) < 0) {
		throw std::runtime_error("Could not redirect stdin to a directory.");
	}
	(void)::close(directory);
	std::clearerr(stdin);
	std::string message;
	try {
		(void)promptForArguments(FileType::PYTHON);
	}
	catch (const std::exception& e) {
		message = e.what();
	}
	if (saved >= 0) {
		(void)::dup2(saved, STDIN_FILENO);
		(void)::close(saved);
	} else {
		(void)::close(STDIN_FILENO);
	}
	std::clearerr(stdin);
	expectContains(message, "Failed to read Linux arguments", "a stdin read error is not taken for empty arguments");
}

void testPromptStdoutFailureAndClosedStdout() {
	// 1. /dev/full stdout must fail before reading stdin (stdin points to an unreadable directory).
	{
		(void)std::fflush(stdout);
		const int saved_out = ::dup(STDOUT_FILENO);
		const int saved_in = ::dup(STDIN_FILENO);
		const int full = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
		const int dir = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (saved_out < 0 || saved_in < 0 || full < 0 || dir < 0
			|| ::dup2(full, STDOUT_FILENO) < 0 || ::dup2(dir, STDIN_FILENO) < 0) {
			throw std::runtime_error("Could not redirect stdio for /dev/full prompt test.");
		}
		(void)::close(full);
		(void)::close(dir);
		std::clearerr(stdout);
		std::clearerr(stdin);
		std::string message;
		try {
			(void)promptForArguments(FileType::PYTHON);
		}
		catch (const std::exception& e) {
			message = e.what();
		}
		(void)::dup2(saved_out, STDOUT_FILENO);
		(void)::dup2(saved_in, STDIN_FILENO);
		(void)::close(saved_out);
		(void)::close(saved_in);
		std::clearerr(stdout);
		std::clearerr(stdin);
		expectContains(message, "Output Error: Could not write to standard output",
			"prompt reports /dev/full stdout failure before reading stdin");
		expectContains(message, std::generic_category().message(ENOSPC),
			"prompt /dev/full stdout failure names ENOSPC");
	}

	// 2. Broken stdout pipe must fail immediately before reading stdin.
	{
		(void)std::fflush(stdout);
		auto* const prev_sigpipe = std::signal(SIGPIPE, SIG_IGN);
		int pipe_fds[2]{-1, -1};
		if (::pipe(pipe_fds) != 0) throw std::runtime_error("Could not create broken pipe.");
		(void)::close(pipe_fds[0]);
		const int saved_out = ::dup(STDOUT_FILENO);
		const int saved_in = ::dup(STDIN_FILENO);
		const int dir = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (saved_out < 0 || saved_in < 0 || dir < 0
			|| ::dup2(pipe_fds[1], STDOUT_FILENO) < 0 || ::dup2(dir, STDIN_FILENO) < 0) {
			(void)::close(pipe_fds[1]);
			throw std::runtime_error("Could not redirect stdio for broken-pipe prompt test.");
		}
		(void)::close(pipe_fds[1]);
		(void)::close(dir);
		std::clearerr(stdout);
		std::clearerr(stdin);
		std::string message;
		try {
			(void)promptForArguments(FileType::PYTHON);
		}
		catch (const std::exception& e) {
			message = e.what();
		}
		(void)::dup2(saved_out, STDOUT_FILENO);
		(void)::dup2(saved_in, STDIN_FILENO);
		(void)::close(saved_out);
		(void)::close(saved_in);
		std::clearerr(stdout);
		std::clearerr(stdin);
		(void)std::signal(SIGPIPE, prev_sigpipe);
		expectContains(message, "Output Error: Could not write to standard output",
			"prompt reports broken stdout pipe before reading stdin");
		expectContains(message, std::generic_category().message(EPIPE),
			"prompt broken-pipe failure names EPIPE");
	}

	// 3. Deliberately closed stdout (EBADF) keeps working and reads arguments from stdin.
	{
		(void)std::fflush(stdout);
		int in_pipe[2]{-1, -1};
		if (::pipe(in_pipe) != 0) throw std::runtime_error("Could not create stdin pipe.");
		constexpr std::string_view input = "--linux\n--win\n";
		if (::write(in_pipe[1], input.data(), input.size()) != static_cast<ssize_t>(input.size())) {
			(void)::close(in_pipe[0]);
			(void)::close(in_pipe[1]);
			throw std::runtime_error("Could not write closed-stdout prompt test input.");
		}
		(void)::close(in_pipe[1]);

		const int saved_out = ::dup(STDOUT_FILENO);
		const int saved_in = ::dup(STDIN_FILENO);
		if (saved_out < 0 || saved_in < 0 || ::dup2(in_pipe[0], STDIN_FILENO) < 0) {
			(void)::close(in_pipe[0]);
			throw std::runtime_error("Could not redirect stdin for closed-stdout prompt test.");
		}
		(void)::close(in_pipe[0]);
		(void)::close(STDOUT_FILENO);
		std::clearerr(stdout);
		std::clearerr(stdin);

		UserArguments args;
		std::string error_message;
		try {
			args = promptForArguments(FileType::PYTHON);
		}
		catch (const std::exception& e) {
			error_message = e.what();
		}
		while (std::getchar() != EOF) {}
		std::clearerr(stdin);
		(void)::dup2(saved_out, STDOUT_FILENO);
		(void)::dup2(saved_in, STDIN_FILENO);
		(void)::close(saved_out);
		(void)::close(saved_in);
		std::clearerr(stdout);
		std::clearerr(stdin);
		expectTrue(error_message.empty() && args.linux_args == "--linux" && args.windows_args == "--win",
			"deliberately closed stdout still allows promptForArguments to read stdin");
	}
}

void testOpenedArchiveFileDeferredReadAndValidation() {
	std::string dir_template = (fs::temp_directory_path() / "pdvzip-opened-archive-XXXXXX").string();
	const char* created = ::mkdtemp(dir_template.data());
	if (!created) {
		throw std::runtime_error("Could not create temporary directory for OpenedArchiveFile test.");
	}
	struct TempCleanup {
		fs::path dir;
		~TempCleanup() {
			std::error_code ec;
			fs::remove_all(dir, ec);
		}
	} cleanup{fs::path(created)};

	const auto writeRaw = [](const fs::path& p, std::span<const Byte> bytes) {
		std::ofstream out(p, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		if (!out) {
			throw std::runtime_error("Failed writing test archive fixture.");
		}
	};

	const fs::path tiny_path = cleanup.dir / "tiny.zip";
	writeRaw(tiny_path, vBytes(10, Byte{0}));
	try {
		(void)OpenedArchiveFile::open(tiny_path);
		expectTrue(false, "OpenedArchiveFile::open must reject archive below minimum size");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "Invalid file size",
			"OpenedArchiveFile::open rejects too-small archive before read");
	}

	const fs::path bad_sig_path = cleanup.dir / "bad_sig.zip";
	writeRaw(bad_sig_path, vBytes(40, Byte{0}));
	OpenedArchiveFile bad_sig = OpenedArchiveFile::open(bad_sig_path);
	expectTrue(bad_sig.fileSize() == 40,
		"OpenedArchiveFile::open reports exact file size without checking signature yet");
	try {
		(void)std::move(bad_sig).readWrapped();
		expectTrue(false, "OpenedArchiveFile::readWrapped must reject invalid ZIP signature");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "Signature check failure",
			"OpenedArchiveFile::readWrapped rejects invalid ZIP signature");
	}

	const vBytes wrapped_fixture = makeWrappedSingleFileZip("main.py", "print(1)");
	const std::span<const Byte> raw_zip = std::span<const Byte>(wrapped_fixture).subspan(
		8, wrapped_fixture.size() - CHUNK_FIELDS_COMBINED_LENGTH);
	const fs::path valid_path = cleanup.dir / "valid.zip";
	writeRaw(valid_path, raw_zip);

	vBytes expected_wrapped(8, 0); // embedChunks fills in the IDAT header and CRC.
	expected_wrapped.insert(expected_wrapped.end(), raw_zip.begin(), raw_zip.end());
	expected_wrapped.insert(expected_wrapped.end(), 4, 0);

	OpenedArchiveFile opened = OpenedArchiveFile::open(valid_path);
	expectTrue(opened.fileSize() == raw_zip.size(), "OpenedArchiveFile::fileSize matches raw archive size");
	// Unlink the path after opening to confirm readWrapped reads the already-open inode.
	fs::remove(valid_path);
	const ByteBuffer from_opened = std::move(opened).readWrapped();
	expectTrue(std::ranges::equal(std::span<const Byte>(from_opened), expected_wrapped),
		"OpenedArchiveFile::readWrapped preserves wrapped bytes on unlinked open inode");

	// Reusing a moved-from handle must fail cleanly rather than reading fd -1.
	try {
		(void)std::move(opened).readWrapped();
		expectTrue(false, "moved-from OpenedArchiveFile must throw on second readWrapped");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "closed archive handle",
			"moved-from OpenedArchiveFile throws closed-handle error");
	}
}

void testDoubleBandIndexedResizeTarget() {
	// 2815 = 0x0AFF: both width and height sit at the top of the 0x0A high-byte
	// unsafe band, requiring delta >= 256 on both axes (total_delta >= 512).
	constexpr uint32_t WIDTH = 2815;
	constexpr uint32_t HEIGHT = 2815;
	const auto makeChunk = [](std::string_view type, std::span<const Byte> data) {
		vBytes out(4);
		writeBe32(out, 0, data.size());
		out.insert(out.end(), type.begin(), type.end());
		out.insert(out.end(), data.begin(), data.end());
		const uint32_t crc = crc32Update(0, std::span<const Byte>(out).subspan(4));
		out.resize(out.size() + 4);
		writeBe32(out, out.size() - 4, crc);
		return out;
	};

	vBytes ihdr_data(13, Byte{0});
	writeBe32(ihdr_data, 0, WIDTH);
	writeBe32(ihdr_data, 4, HEIGHT);
	ihdr_data[8] = 1;            // 1-bit
	ihdr_data[9] = INDEXED_PLTE; // indexed palette

	const vBytes plte_data{0, 0, 0, 255, 255, 255};
	const std::size_t row_bytes = 1 + (WIDTH + 7) / 8;
	vBytes scanlines(row_bytes * HEIGHT, Byte{0x55});
	for (uint32_t y = 0; y < HEIGHT; ++y) {
		scanlines[static_cast<std::size_t>(y) * row_bytes] = 0; // filter None
	}
	uLongf compressed_len = compressBound(static_cast<uLong>(scanlines.size()));
	vBytes compressed(compressed_len);
	expectTrue(compress2(compressed.data(), &compressed_len, scanlines.data(),
		static_cast<uLong>(scanlines.size()), Z_BEST_SPEED) == Z_OK,
		"compress2 built 2815x2815 1-bit PNG fixture");
	compressed.resize(compressed_len);

	vBytes png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
	for (const vBytes& chunk : {
		makeChunk("IHDR", ihdr_data),
		makeChunk("PLTE", plte_data),
		makeChunk("IDAT", compressed),
		makeChunk("IEND", {})}) {
		png.insert(png.end(), chunk.begin(), chunk.end());
	}

	optimizeImage(png);
	const uint32_t out_w = readBe32(png, 16);
	const uint32_t out_h = readBe32(png, 20);
	expectTrue(out_w >= 2555 && out_w <= 2559 && out_h >= 2555 && out_h <= 2559,
		"2815x2815 double-band indexed cover resizes just below the 0x0A band on both axes");
	expectTrue(png[24] == 1 && png[25] == INDEXED_PLTE,
		"2815x2815 double-band resize preserves 1-bit indexed format");
	bool safe_ihdr = true;
	for (std::size_t idx : {16uz, 17uz, 18uz, 19uz, 20uz, 21uz, 22uz, 23uz, 29uz, 30uz, 31uz, 32uz}) {
		safe_ihdr = safe_ihdr && !isLinuxProblemMetacharacter(png[idx]);
	}
	expectTrue(safe_ihdr, "2815x2815 resized PNG IHDR has no Linux problem bytes");
	expectTrue(readBe32(png, 29) == crc32Update(0, std::span<const Byte>(png).subspan(12, 17)),
		"2815x2815 resized PNG IHDR CRC is valid");
}

void testPermissiveUnixPermissionsAreAccepted() {
	struct Case {
		std::string_view name;
		std::string_view payload;
		uint32_t mode;
	};
	constexpr std::array<Case, 11> accepted{{
		{"main.py", "print(1)", 0100777U},
		{"main.py", "print(1)", 0100666U},
		{"docs/", "", 0040777U},
		{"main.py", "print(1)", 0000777U},
		{"runner", "#!/bin/sh\n", 0104755U},
		{"runner", "#!/bin/sh\n", 0102755U},
		{"runner", "#!/bin/sh\n", 0100755U},
		{"main.py", "print(1)", 0100664U},
		{"docs/", "", 0040755U},
		{"main.py", "print(1)", 0000644U},
		{"main.py", "print(1)", 0U},
	}};
	for (const Case& c : accepted) {
		const ZipFixtureOptions options{
			.external_attributes = c.mode << 16,
		};
		expectArchivePathsAccepted(
			makeWrappedSingleFileZip(c.name, c.payload, options),
			std::format("accept entry {} with UNIX mode 0{:o}", c.name, c.mode));
	}

	expectArchiveRejected(
		makeWrappedSingleFileZip("link", "target", ZipFixtureOptions{
			.external_attributes = 0120777U << 16,
		}),
		"Symlink archive entry",
		"reject symlink entry with UNIX mode 0120777");
	expectArchiveRejected(
		makeWrappedSingleFileZip("fifo", "", ZipFixtureOptions{
			.external_attributes = 0010666U << 16,
		}),
		"Special archive entry",
		"reject FIFO entry with UNIX mode 0010666");
}

void testSecurityHardenedScriptTemplates() {
	const std::array<std::pair<FileType, std::string_view>, 11> cases{{
		{FileType::VIDEO_AUDIO, "media.mp4"}, {FileType::PDF, "document.pdf"},
		{FileType::PYTHON, "script.py"}, {FileType::JAVASCRIPT, "app.js"},
		{FileType::POWERSHELL, "script.ps1"}, {FileType::BASH_SHELL, "script.sh"},
		{FileType::WINDOWS_EXECUTABLE, "program.exe"}, {FileType::UNKNOWN_FILE_TYPE, "data.bin"},
		{FileType::FOLDER, "folder"}, {FileType::LINUX_EXECUTABLE, "program"},
		{FileType::JAR, "program.jar"},
	}};
	for (const auto& [file_type, filename] : cases) {
		const std::string script = script_builder_internal::buildScriptText(
			file_type, std::string(filename), UserArguments{});
		if (file_type != FileType::JAR) {
			expectContains(script, R"(mkdir -m 700 -- "$PATH_DIR")",
				std::format("{} creates private 0700 extraction directory", filename));
			expectContains(script, R"([ -e "$S" ])",
				std::format("{} quotes $S in Linux /proc/self/fd/3 probe", filename));
			expectContains(script, R"(UNZIP= UNZIPOPT= unzip -qoV -d "$PATH_DIR" -- "$S")",
				std::format("{} clears UNZIP/UNZIPOPT before invoking unzip", filename));
			const std::size_t move_pos = script.find(R"(move /-Y "%~f0" "%PDVZIP_RESTORE_TARGET%")");
			const std::size_t goto_pos = script.find("(goto) 2>nul&");
			expectTrue(move_pos != std::string::npos && goto_pos != std::string::npos && move_pos < goto_pos,
				std::format("{} runs Windows move while DisableDelayedExpansion is active", filename));
		} else {
			const std::size_t ren_pos = script.find(R"(ren "%~f0" "%~n0.png")");
			const std::size_t goto_pos = script.find("(goto) 2>nul&");
			expectTrue(ren_pos != std::string::npos && goto_pos != std::string::npos && ren_pos < goto_pos,
				"JAR runs Windows ren while DisableDelayedExpansion is active");
		}
	}
}

void testSecurityReviewFindings() {
	// 1. Strict ZIP extra-field allowlist rejects PKWARE Unix (0x000d), WinNT ACL (0x4453),
	//    OpenVMS (0x000c), WinZip AES (0x9901), Unicode Comment (0x6375), and unknown IDs.
	for (const uint16_t id : {uint16_t{0x000d}, uint16_t{0x4453}, uint16_t{0x000c},
		uint16_t{0x000f}, uint16_t{0x9901}, uint16_t{0x6375}, uint16_t{0x1234}}) {
		const vBytes extra = makeZipExtraField(id, vBytes{1, 2, 3, 4});
		for (const bool in_local : {false, true}) {
			ZipFixtureOptions options;
			(in_local ? options.local_extra : options.central_extra) = extra;
			const std::string_view expected = id == 0x000d
				? "File-type override extra field"
				: "Unsupported ZIP extra field";
			expectArchiveRejected(makeWrappedSingleFileZip("entry.txt", "hello", options),
				expected,
				std::format("reject disallowed extra 0x{:04x} in {}", id, in_local ? "local" : "central"));
		}
	}
	for (const uint16_t allowed : {uint16_t{0x000a}, uint16_t{0x5455}, uint16_t{0x5855},
		uint16_t{0x7855}, uint16_t{0x7875}, uint16_t{0xcafe}}) {
		ZipFixtureOptions options;
		options.local_extra = makeZipExtraField(allowed, vBytes{1, 2, 3, 4});
		options.central_extra = options.local_extra;
		try {
			validateArchiveEntryPaths(makeWrappedSingleFileZip("entry.txt", "hello", options));
		} catch (const std::exception& e) {
			expectTrue(false, std::format("allowlisted extra 0x{:04x} rejected: {}", allowed, e.what()));
		}
	}

	// 2. Windows 8.3 short-name aliases are rejected to prevent silent NTFS overwrites.
	for (const std::string_view alias : {
		"PROGRA~1"sv, "APPLIC~1.PY"sv, "FO12AB~1.TXT"sv, "dir/A~12.EXE"sv, "file~1 .txt"sv, "a~0.txt"sv
	}) {
		expectArchiveRejected(makeWrappedSingleFileZip(alias, "x"),
			"Unsafe archive entry path",
			std::format("reject Windows 8.3 short-name alias {}", alias));
	}
	for (const std::string_view safe : {
		"~backup.txt"sv, "file.txt~"sv, "my_long_file~1.txt"sv, "file~1.html"sv, "a%~z.py"sv, "a~1.b.c"sv
	}) {
		try {
			validateArchiveEntryPaths(makeWrappedSingleFileZip(safe, "x"));
		} catch (const std::exception& e) {
			expectTrue(false, std::format("non-8.3 lookalike {} rejected: {}", safe, e.what()));
		}
	}

	// 3. Unicode bidi overrides and line/paragraph separators are rejected in archive paths.
	for (const std::string_view spoofed : {
		"cod\xE2\x80\xAE" "gepj.exe"sv,  // U+202E RLO
		"a\xD8\x9C" "b.txt"sv,           // U+061C ALM
		"a\xE2\x80\x8E" "b.txt"sv,       // U+200E LRM
		"a\xE2\x80\x8F" "b.txt"sv,       // U+200F RLM
		"a\xE2\x80\xA8" "b.txt"sv,       // U+2028 Line Separator
		"a\xE2\x81\xA6" "b.txt"sv        // U+2066 LRI
	}) {
		expectArchiveRejected(makeWrappedSingleFileZip(spoofed, "x", ZipFixtureOptions{ .flags = 0x0800 }),
			"unsupported control characters",
			"reject Unicode directional/line-separator control in archive entry");
	}

	// 4. STORED entry with bit 3 data descriptor and zeroed local header sizes is rejected.
	{
		vBytes zip = makeWrappedSingleFileZip("stored.txt", "hello", ZipFixtureOptions{ .flags = 0x0008 });
		// Zero local CRC, compressed size, uncompressed size (at wrapped offset 8 + 14..25)
		// and append a matching 16-byte data descriptor right after "hello".
		const uint32_t payload_crc = readLe32(zip, 8 + 14);
		const uint32_t payload_size = readLe32(zip, 8 + 18);
		writeLe32(zip, 8 + 14, 0);
		writeLe32(zip, 8 + 18, 0);
		writeLe32(zip, 8 + 22, 0);
		vBytes desc;
		appendLe32(desc, ZIP_DATA_DESCRIPTOR_SIGNATURE);
		appendLe32(desc, payload_crc);
		appendLe32(desc, payload_size);
		appendLe32(desc, payload_size);
		const std::size_t cd_pos = 8 + 30 + std::string_view("stored.txt").size() + payload_size;
		zip.insert(zip.begin() + static_cast<std::ptrdiff_t>(cd_pos), desc.begin(), desc.end());
		// Adjust EOCD central directory offset by +16.
		const std::size_t eocd_pos = zip.size() - 4 - 22;
		writeLe32(zip, eocd_pos + 16, readLe32(zip, eocd_pos + 16) + 16);
		expectArchiveRejected(zip, "Streamed Stored entry 1 has placeholder CRC or sizes",
			"reject STORED entry with bit 3 and zeroed local header fields");
	}
}

void testDataDescriptors() {
	// "hello" as one stored DEFLATE block, as a streaming ZIP writer leaves it:
	// zero CRC and sizes in the local header, the real ones after the payload.
	constexpr std::string_view DEFLATED("\x01\x05\x00\xFA\xFFhello", 10);
	const uint32_t crc = static_cast<uint32_t>(::crc32(0, reinterpret_cast<const Bytef*>("hello"), 5));
	const auto descriptor = [&](bool signature, uint32_t crc32, uint32_t compressed, uint32_t uncompressed) {
		vBytes bytes;
		if (signature) appendLe32(bytes, ZIP_DATA_DESCRIPTOR_SIGNATURE);
		for (const uint32_t field : {crc32, compressed, uncompressed}) appendLe32(bytes, field);
		return bytes;
	};
	const auto archive = [&](const vBytes& bytes) {
		const ZipFixtureOptions options{ .flags = 0x0008, .deflated = DEFLATED, .data_descriptor = bytes };
		const std::array<ZipFixtureEntry, 2> entries{{
			{ .name = "main.py", .payload = "hello", .options = options }, { .name = "next.txt" }
		}};
		return makeWrappedZip(entries);
	};

	for (const bool signature : {true, false}) {
		try {
			(void)analyzeArchive(archive(descriptor(signature, crc, 10, 5)), true);
		}
		catch (const std::exception& e) {
			expectTrue(false, std::format("data descriptor with signature={} rejected: {}", signature, e.what()));
		}
		constexpr std::string_view INCONSISTENT = "Data descriptor for entry 1 is missing or inconsistent";
		expectArchiveRejected(archive(descriptor(signature, crc ^ 1, 10, 5)), INCONSISTENT, "descriptor with a wrong CRC");
		expectArchiveRejected(archive(descriptor(signature, crc, 11, 5)), INCONSISTENT, "descriptor with a wrong compressed size");
		expectArchiveRejected(archive(descriptor(signature, crc, 10, 6)), INCONSISTENT, "descriptor with a wrong size");
	}
	expectArchiveRejected(archive({}), "Data descriptor for entry 1 is missing or inconsistent", "missing descriptor");
}

void testZipCommentCompatibilityLimit() {
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	vBytes image(0x21 + 12, Byte{0xAA});
	std::copy(iend.begin(), iend.end(), image.end() - 12);
	const vBytes script(20, Byte{0x55});
	const ZipFixtureEntry entry{ .name = "main.py", .payload = "print(1)" };

	// Exact libarchive boundary: 16,345 bytes + 16 trailing PNG bytes = 16,361,
	// placing EOCD at 16,383 bytes from EOF (within libarchive's 16 KiB window).
	const vBytes boundary_ok = makeWrappedZip(std::span(&entry, 1), std::string(16345, 'c'));
	try {
		(void)analyzeArchive(boundary_ok, true);
		const PolyglotImage polyglot = embedArchive(image, script, boundary_ok);
		expectTrue(polyglot.parts().size() == 5, "16,345-byte ZIP comment embeds cleanly");
	}
	catch (const std::exception& e) {
		expectTrue(false, std::format("16,345-byte ZIP comment rejected: {}", e.what()));
	}

	// One byte past the libarchive limit: rejected in both analysis and assembly.
	const vBytes boundary_bad = makeWrappedZip(std::span(&entry, 1), std::string(16346, 'c'));
	expectArchiveRejected(boundary_bad, "16345-byte limit", "analyzeArchive rejects 16,346-byte ZIP comment");
	try {
		(void)embedArchive(image, script, boundary_bad);
		expectTrue(false, "embedChunks accepted 16,346-byte ZIP comment");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "16345-byte limit", "embedChunks rejects 16,346-byte ZIP comment");
	}

	// Numerical uint16 overflow check remains active independently.
	const vBytes overflow_comment = makeWrappedZip(std::span(&entry, 1), std::string(UINT16_MAX - 15, 'c'));
	expectArchiveRejected(overflow_comment, "-byte limit required for extractor", "analyzeArchive rejects overflowing ZIP comment");
	try {
		(void)embedArchive(image, script, overflow_comment);
		expectTrue(false, "embedChunks accepted overflowing ZIP comment");
	}
	catch (const std::exception& e) {
		expectContains(e.what(), "-byte limit required for extractor", "embedChunks rejects overflowing ZIP comment");
	}
}

void testZipExtractionVersionValidation() {
	for (const uint16_t version : {uint16_t{10}, uint16_t{20}, uint16_t{0x0314}}) {
		try {
			(void)analyzeArchive(makeWrappedSingleFileZip("main.py", "print(1)",
				{ .version_needed = version }), true);
		}
		catch (const std::exception& e) {
			expectTrue(false, std::format("supported ZIP version 0x{:04x} rejected: {}", version, e.what()));
		}
	}

	for (const uint16_t version : {uint16_t{21}, uint16_t{30}, uint16_t{45}, uint16_t{46},
	                               uint16_t{50}, uint16_t{63}, uint16_t{0x0332}}) {
		expectArchiveRejected(
			makeWrappedSingleFileZip("main.py", "print(1)", { .version_needed = version }),
			"Unsupported ZIP version needed to extract",
			std::format("reject unsupported ZIP extraction version 0x{:04x}", version));
	}

	// Mismatched local and central extraction versions must be rejected.
	expectArchiveRejected(
		makeWrappedSingleFileZip("main.py", "print(1)",
			{ .version_needed = 20, .local_version_needed = 10 }),
		"Local and central ZIP extraction versions differ",
		"reject local version 1.0 vs central version 2.0");
	expectArchiveRejected(
		makeWrappedSingleFileZip("main.py", "print(1)",
			{ .version_needed = 10, .local_version_needed = 20 }),
		"Local and central ZIP extraction versions differ",
		"reject local version 2.0 vs central version 1.0");
	expectArchiveRejected(
		makeWrappedSingleFileZip("main.py", "print(1)",
			{ .version_needed = 20, .local_version_needed = 50 }),
		"Local and central ZIP extraction versions differ",
		"reject local version 5.0 vs central version 2.0");
}

void testPathComponentAndEntryLengthLimits() {
	constexpr uint16_t UTF8_FLAG = 0x0800;
	const auto repeatUtf8 = [](std::string_view unit, std::size_t count) {
		std::string out;
		out.reserve(unit.size() * count);
		for (std::size_t i = 0; i < count; ++i) out.append(unit);
		return out;
	};
	const auto withMain = [](std::string_view second_name, uint16_t flags = 0, uint32_t attrs = static_cast<uint32_t>(0100644) << 16) {
		const std::array<ZipFixtureEntry, 2> entries{{
			{ .name = "main.py", .payload = "print(1)" },
			{ .name = second_name, .payload = second_name.ends_with('/') ? "" : "x",
			  .options = { .flags = flags, .external_attributes = attrs } },
		}};
		return makeWrappedZip(entries);
	};

	// ASCII component boundary: 255 bytes accepted, 256 bytes rejected.
	expectArchivePathsAccepted(withMain(std::string(255, 'a')), "255-byte ASCII component");
	expectArchivePathsRejected(withMain(std::string(256, 'a')), "Unsafe archive entry path", "256-byte ASCII component");
	expectArchivePathsAccepted(withMain(std::string(255, 'd') + "/", 0, static_cast<uint32_t>(0040755) << 16),
		"255-byte ASCII directory component");
	expectArchivePathsRejected(withMain(std::string(256, 'd') + "/", 0, static_cast<uint32_t>(0040755) << 16),
		"Unsafe archive entry path", "256-byte ASCII directory component");

	// Multibyte UTF-8 component boundaries (2-, 3-, and 4-byte UTF-8 sequences).
	expectArchivePathsAccepted(withMain(repeatUtf8("\xC3\xA9", 127) + "a", UTF8_FLAG),
		"255-byte 2-byte UTF-8 component");
	expectArchivePathsRejected(withMain(repeatUtf8("\xC3\xA9", 128), UTF8_FLAG),
		"Unsafe archive entry path", "256-byte 2-byte UTF-8 component");
	expectArchivePathsAccepted(withMain(repeatUtf8("\xE6\xBC\xA2", 85), UTF8_FLAG),
		"255-byte 3-byte UTF-8 component");
	expectArchivePathsRejected(withMain(repeatUtf8("\xE6\xBC\xA2", 85) + "a", UTF8_FLAG),
		"Unsafe archive entry path", "256-byte 3-byte UTF-8 component");
	expectArchivePathsRejected(withMain(repeatUtf8("\xE6\xBC\xA2", 86), UTF8_FLAG),
		"Unsafe archive entry path", "258-byte 3-byte UTF-8 component");
	expectArchivePathsAccepted(withMain(repeatUtf8("\xF0\x9F\x98\x80", 63) + "abc", UTF8_FLAG),
		"255-byte 4-byte UTF-8 component");
	expectArchivePathsRejected(withMain(repeatUtf8("\xF0\x9F\x98\x80", 64), UTF8_FLAG),
		"Unsafe archive entry path", "256-byte 4-byte UTF-8 component");

	// Full relative path boundary: 3840 bytes accepted, 3841 bytes rejected.
	std::string nested;
	while (nested.size() + 201 < 3840) {
		nested.append(200, 'p');
		nested.push_back('/');
	}
	nested.append(3840 - nested.size(), 'f');
	expectTrue(nested.size() == 3840, "nested fixture has exact 3840-byte length");
	expectArchivePathsAccepted(withMain(nested), "3840-byte nested path");
	expectArchivePathsAccepted(withMain(nested + "/", 0, static_cast<uint32_t>(0040755) << 16),
		"3840-byte nested directory path");
	expectArchivePathsRejected(withMain(nested + "x"), "Unsafe archive entry path", "3841-byte nested path");
}

void testWindowsArgumentsRequireAscii() {
	for (const std::string_view non_ascii : {"caf\xC3\xA9"sv, "\xE6\xBC\xA2"sv, "\xE2\x82\xAC"sv}) {
		UserArguments win_args{ .linux_args = "", .windows_args = std::string(non_ascii) };
		try {
			(void)script_builder_internal::buildScriptText(FileType::PYTHON, "main.py", win_args);
			expectTrue(false, "non-ASCII Windows argument was accepted");
		}
		catch (const std::exception& e) {
			expectContains(e.what(), "ASCII characters only", "non-ASCII Windows argument rejected");
		}
	}

	// Non-ASCII Windows filename argument is also rejected at script-build time.
	expectThrows([&] {
		(void)script_builder_internal::buildScriptText(FileType::PYTHON, "caf\xC3\xA9.py", UserArguments{});
	}, "non-ASCII filename rejected for Windows script");

	// Linux-only UTF-8 arguments remain supported on Linux.
	const UserArguments linux_utf8{ .linux_args = "caf\xC3\xA9 \xE6\xBC\xA2", .windows_args = "" };
	const std::string script = script_builder_internal::buildScriptText(FileType::PYTHON, "main.py", linux_utf8);
	expectContains(script, "'caf\xC3\xA9' '\xE6\xBC\xA2'", "Linux arguments preserve UTF-8 literals");
}

void testPolyglotImagePartsEnforcesInvariant() {
	PolyglotImage empty{};
	expectThrows([&] { (void)empty.parts(); }, "default-constructed PolyglotImage::parts() throws");

	PolyglotImage short_img{ .image = vBytes(11, Byte{0}), .script_chunk = vBytes(20, Byte{0}), .archive_chunk = {} };
	expectThrows([&] { (void)short_img.parts(); }, "short PolyglotImage::parts() throws");

	PolyglotImage bad_iend{ .image = vBytes(0x21 + 12, Byte{0}), .script_chunk = vBytes(20, Byte{0}), .archive_chunk = {} };
	expectThrows([&] { (void)bad_iend.parts(); }, "non-canonical IEND PolyglotImage::parts() throws");

	vBytes image(0x21 + 12, Byte{0xAA});
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	std::copy(iend.begin(), iend.end(), image.end() - 12);
	PolyglotImage short_script{ .image = image, .script_chunk = vBytes(11, Byte{0}), .archive_chunk = {} };
	expectThrows([&] { (void)short_script.parts(); }, "truncated script PolyglotImage::parts() throws");

	PolyglotImage built = embedArchive(image, vBytes(20, Byte{0x55}), makeWrappedSingleFileZip("main.py", "print(1)"));
	PolyglotImage moved = std::move(built);
	expectTrue(moved.parts().size() == 5, "moved-to PolyglotImage::parts() succeeds");
	expectThrows([&] { (void)built.parts(); }, "moved-from PolyglotImage::parts() throws");
}

void testParallelCrcAndStoredSplicing() {
	// Exercise crc32Parallel above its 8 MiB threshold and compare against single-threaded crc32Update.
	ByteBuffer large(9 * 1024 * 1024 + 137);
	for (std::size_t i = 0; i < large.size(); ++i) {
		large[i] = static_cast<Byte>((i * 31u + (i >> 8)) & 0xFFu);
	}
	expectTrue(crc32Parallel(large) == crc32Update(0, large),
		"crc32Parallel matches single-threaded crc32Update across 9+ MiB");

	// Exercise stored-payload CRC splicing in embedChunks against unspliced embedChunks.
	std::string stored_payload(1024 * 1024 + 17, 'S');
	for (std::size_t i = 0; i < stored_payload.size(); ++i) {
		stored_payload[i] = static_cast<char>('A' + (i % 26));
	}
	// Build a valid archive with a >1 MiB stored entry.
	const std::array<ZipFixtureEntry, 2> stored_entries{{
		ZipFixtureEntry{ .name = "video.mp4", .payload = stored_payload },
		ZipFixtureEntry{ .name = "notes.txt", .payload = "extra" }
	}};
	const vBytes wrapped = makeWrappedZip(stored_entries);
	const ArchiveMetadata meta = analyzeArchive(wrapped, true);
	expectTrue(meta.verified_stored_spans.size() == 1,
		"analyzeArchive records verified stored spans >= 1 MiB");

	vBytes image(0x21 + 12, Byte{0xAA});
	const vBytes iend{0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
	std::copy(iend.begin(), iend.end(), image.end() - 12);
	const vBytes script(20, Byte{0x55});

	const PolyglotImage unspliced = embedChunks(image, script, toByteBuffer(wrapped));
	const PolyglotImage spliced = embedChunks(image, script, toByteBuffer(wrapped), meta.verified_stored_spans);
	expectTrue(std::ranges::equal(unspliced.archive_chunk, spliced.archive_chunk),
		"stored-payload CRC splicing matches full archive CRC byte-for-byte");
}

void testScriptCleanupAndExitStatusTemplates() {
	const std::string py = script_builder_internal::buildScriptText(FileType::PYTHON, "main.py", UserArguments{});
	expectContains(py, R"(rmdir -- "$PATH_DIR" 2>/dev/null||printf)", "Linux extraction removes empty dir on failure");
	expectContains(py, "partial files remain", "Linux extraction prints recovery diagnostic on partial failure");
	expectContains(py, "\"%S%\\tar.exe\" -xf \"%~dpnx0\"\r\nif \"%ERRORLEVEL%\"==\"0\" goto :PDVZIP_EXTRACTED\r\n",
		"Windows extraction uses System32\\tar.exe and accepts only tar status 0");
	expectContains(py, "\"%S%\\where.exe\" $PATH:python3.exe >nul 2>&1\r\nif not \"%ERRORLEVEL%\"==\"0\" (",
		"Windows Python runtime probe uses System32\\where.exe and .exe");
	expectContains(py, "cd ..\r\nrmdir \".\\%DIR%\" 2>nul\r\n", "Windows extraction leaves and removes empty dir on failure");
	expectContains(py, "exit /b %STATUS%\r\n:PDVZIP_EXTRACTED\r\n", "Windows extraction preserves tar exit code");

	const std::string js = script_builder_internal::buildScriptText(FileType::JAVASCRIPT, "app.js", UserArguments{});
	expectContains(js, "\"%S%\\where.exe\" $PATH:node.exe >nul 2>&1\r\nif not \"%ERRORLEVEL%\"==\"0\" (",
		"Windows Node runtime probe uses System32\\where.exe and .exe");

	const std::string ps1 = script_builder_internal::buildScriptText(FileType::POWERSHELL, "app.ps1", UserArguments{});
	expectContains(ps1, "\"%S%\\where.exe\" $PATH:pwsh.exe >nul 2>&1&&set \"APP=pwsh.exe\"\r\n",
		"Windows pwsh runtime probe accepts only exit code 0");
	expectContains(ps1, "if not defined APP (\"%S%\\where.exe\" $PATH:powershell.exe >nul 2>&1&&set \"APP=powershell.exe\")\r\n",
		"Windows powershell runtime probe accepts only exit code 0");

	const std::string jar = script_builder_internal::buildScriptText(FileType::JAR, "META-INF/MANIFEST.MF", UserArguments{});
	expectContains(jar, R"(case $0 in [-@]*)J=./$0;;*)J=$0;;esac;java -jar "$J" )",
		"Linux JAR launcher prefixes ./ on leading - or @ filenames");
	expectContains(jar, "\"%S%\\where.exe\" $PATH:java.exe >nul 2>&1\r\nif not \"%ERRORLEVEL%\"==\"0\" (",
		"Windows Java runtime probe uses System32\\where.exe and .exe");

	const std::string win_exe = script_builder_internal::buildScriptText(
		FileType::WINDOWS_EXECUTABLE, "app.exe", UserArguments{});
	expectContains(win_exe, "clear 2>/dev/null;exit 0;", "extraction-only handler exits 0 regardless of clear");

	const std::string pdf = script_builder_internal::buildScriptText(FileType::PDF, "doc.pdf", UserArguments{});
	expectTrue(pdf.find("firefox \"$ITEM\" >/dev/null 2>&1;clear") == std::string::npos,
		"PDF fallback does not overwrite firefox exit status with clear");
	expectContains(pdf, "no supported PDF viewer", "PDF handler reports missing viewers");

	const std::string media = script_builder_internal::buildScriptText(FileType::VIDEO_AUDIO, "a.mp4", UserArguments{});
	expectContains(media, "no supported media player", "media handler reports missing players");

	const std::string folder = script_builder_internal::buildScriptText(FileType::FOLDER, "docs/", UserArguments{});
	expectTrue(folder.find("xdg-open \"$ITEM\" >/dev/null 2>&1;clear") == std::string::npos,
		"folder handler does not overwrite xdg-open exit status with clear");
	expectContains(folder, "required launcher xdg-open was not found", "folder handler reports missing xdg-open");
}

} // namespace

int main() {
	try {
		expectTrue(toHex(0, 0) == "0" && toHex(0, 3) == "000", "zero hexadecimal formatting");
		expectTrue(concatText(1, "a", 2, "b", 3, "c", 4) == "1a2b3c4", "all text arguments retained");
		testArchiveFileTypesCannotHideBehindCreatorHost();
		testArchiveFileTypeOverrideExtrasAreRejected();
		testOrdinaryArchiveMetadataRemainsSupported();
		testArchiveClassificationUsesTheBasename();
		testWindowsDeviceNamesAreRejected();
		testOverlappingEntriesRejectedBeforeDecompression();
		testInfoZipVersionSuffixNamesAreRejected();
		testDosDirectoryAttributeMustMatchPath();
		testDosVolumeLabelAttributeIsRejected();
		testSupportedZipFlags();
		testDeflatedEntriesShareOneInflater();
		testTruncatedDeflateIsNamed();
		testSmallEntryBatches();
		testEntriesVerifiedInParallel();
		testArchiveOrderAndRefusalGaps();
		testParallelVerificationWithoutThreads();
		testLargeEntryErrors();
		testOverlongCodeTableIsRejected();
		testPercentIsNeutralInLinuxScript();
		testCrc32UpdateMatchesZlib();
		testPayloadCrcMismatchIsRejected();
		testLocalNameCheckedOnlyWhenItDiffers();
		testHiddenEndOfCentralDirectoryIsRejected();
		testLegacyFilenameEncodingsAreRejected();
		testUnicodeCaseConflictsAreRejected();
		testEmbeddedArchiveOffsetsAndCrc();
		testRebasedOffsetsCannotFormSignatures();
		testDataDescriptors();
		testZipCommentCompatibilityLimit();
		testZipExtractionVersionValidation();
		testPathComponentAndEntryLengthLimits();
		testWindowsArgumentsRequireAscii();
		testPolyglotImagePartsEnforcesInvariant();
		testParallelCrcAndStoredSplicing();
		testScriptCleanupAndExitStatusTemplates();
		testTemplateDelimitersInArgumentsAreLiteral();
		testDiagnosticsNeutralizeC1Controls();
		testWindowsScriptsDisableCurrentDirectoryLookup();
		testLinuxExtractionRetainsVersionNumbers();
		testLinuxPowershellUsesFileFlag();
		testPosixDoubleQuotedBackslashes();
		testWindowsArgumentBackslashesAndQuotes();
		testExtractionTemplatesFitTheChunkLimit();
		testExtractionScriptLimitLeavesRoomForArguments();
		testHeaderProblemBytesCoverWindowsLineBreaks();
		testCommentByteInChunkLengthIsPadded();
		testInfoBannerUsesSharedVersion();
		testOutputNameExhaustionPreservesExistingFiles();
		testWriteFailureRemovesPartialFile();
		testUnreferencedZipDataIsRejected();
		testScriptsAvoidBashismsAndCleanWindowsFolderPath();
		testUtf8SequenceLengthAndEmptyArgv0Fallback();
		testEmbedChunksSelfContainedAndCanonicalIend();
		testOemCreatorsAreRewrittenForNonAsciiNames();
		testStdinPromptCrlfAndEofHandling();
		testUnreadableStdinIsAnError();
		testPromptStdoutFailureAndClosedStdout();
		testOpenedArchiveFileDeferredReadAndValidation();
		testDoubleBandIndexedResizeTarget();
		testPermissiveUnixPermissionsAreAccepted();
		testSecurityHardenedScriptTemplates();
		testSecurityReviewFindings();
	}
	catch (const std::exception& e) {
		std::println(std::cerr, "Unhandled exception: {}", e.what());
		return 1;
	}

	if (g_failures != 0) {
		std::println(std::cerr, "\n{} test failure(s).", g_failures);
		return 1;
	}

	std::println("All review-fix tests passed.");
	return 0;
}

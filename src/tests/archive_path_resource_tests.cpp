// Resource-limit regressions for archive path validation (review issue 7).
// From the source directory:
/*
g++ -std=c++23 -O1 -I. tests/archive_path_resource_tests.cpp \
  archive_analysis.cpp binary_utils.cpp crc32.cpp -pthread -ldeflate -lz -o /tmp/pdvzip-path-resource-tests
*/

#include "archive_internal.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <zlib.h>

namespace allocation_tracking {

// Only count allocations made by the validator, after constructing the ZIP.
// Live bytes include old and new vector buffers during reallocation. An epoch
// avoids counting later frees of allocations retained by library initialization.
struct alignas(std::max_align_t) Header {
	std::size_t size;
	std::size_t epoch;
};

bool enabled = false;
std::size_t epoch = 0;
std::size_t live = 0;
std::size_t peak = 0;
std::size_t largest = 0;
std::atomic<std::size_t> fail_exact_size{0};
std::atomic<std::size_t> fail_remaining{0};

void begin() {
	++epoch;
	live = peak = largest = 0;
	enabled = true;
}

void* allocate(std::size_t size) {
	const std::size_t target = fail_exact_size.load(std::memory_order_relaxed);
	if (target != 0 && size == target) {
		std::size_t rem = fail_remaining.load(std::memory_order_relaxed);
		while (rem != 0) {
			if (fail_remaining.compare_exchange_weak(rem, rem - 1, std::memory_order_relaxed)) {
				throw std::bad_alloc();
			}
		}
	}
	if (size > std::numeric_limits<std::size_t>::max() - sizeof(Header)) {
		throw std::bad_alloc();
	}
	auto* header = static_cast<Header*>(std::malloc(sizeof(Header) + size));
	if (!header) throw std::bad_alloc();
	header->size = size;
	header->epoch = enabled ? epoch : 0;
	if (enabled) {
		live += size;
		peak = std::max(peak, live);
		largest = std::max(largest, size);
	}
	return header + 1;
}

void deallocate(void* pointer) noexcept {
	if (!pointer) return;
	auto* header = static_cast<Header*>(pointer) - 1;
	if (header->epoch != 0 && header->epoch == epoch) live -= header->size;
	std::free(header);
}

} // namespace allocation_tracking

void* operator new(std::size_t size) { return allocation_tracking::allocate(size); }
void* operator new[](std::size_t size) { return allocation_tracking::allocate(size); }
void operator delete(void* pointer) noexcept { allocation_tracking::deallocate(pointer); }
void operator delete[](void* pointer) noexcept { allocation_tracking::deallocate(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { allocation_tracking::deallocate(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { allocation_tracking::deallocate(pointer); }

#ifdef PDVZIP_WRAP_ZLIB
extern "C" int __real_inflateInit2_(z_streamp strm, int windowBits, const char* version, int stream_size);
extern "C" int __real_inflate(z_streamp strm, int flush);

namespace zlib_fault {
std::atomic<bool> fail_init_mem{false};
std::atomic<bool> fail_inflate_mem{false};
} // namespace zlib_fault

extern "C" int __wrap_inflateInit2_(z_streamp strm, int windowBits, const char* version, int stream_size) {
	if (zlib_fault::fail_init_mem.exchange(false, std::memory_order_relaxed)) {
		return Z_MEM_ERROR;
	}
	return __real_inflateInit2_(strm, windowBits, version, stream_size);
}

extern "C" int __wrap_inflate(z_streamp strm, int flush) {
	if (zlib_fault::fail_inflate_mem.exchange(false, std::memory_order_relaxed)) {
		return Z_MEM_ERROR;
	}
	return __real_inflate(strm, flush);
}
#endif

namespace {

constexpr std::size_t MIB = 1024 * 1024;
constexpr std::size_t PATH_LIMIT = MIB;
constexpr std::string_view LIMIT_ERROR =
	"Archive Security Error: Total archive path length exceeds the 1 MiB safety limit.";

void require(bool condition, std::string_view message) {
	if (!condition) throw std::runtime_error(std::string(message));
}

void append16(vBytes& output, unsigned value) {
	output.push_back(static_cast<Byte>(value));
	output.push_back(static_cast<Byte>(value >> 8));
}

void append32(vBytes& output, std::size_t value) {
	for (unsigned shift = 0; shift < 32; shift += 8) {
		output.push_back(static_cast<Byte>(value >> shift));
	}
}

vBytes wrappedZip(const std::vector<std::string>& names) {
	require(!names.empty() && names.size() < UINT16_MAX, "invalid fixture entry count");
	vBytes output(8, 0);
	std::vector<std::size_t> offsets;
	for (const auto& name : names) {
		require(!name.empty() && name.size() <= UINT16_MAX, "invalid fixture filename length");
		offsets.push_back(output.size() - 8);
		append32(output, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
		append16(output, 20);
		append16(output, 0); // flags
		append16(output, 0); // stored, empty payload
		append32(output, 0); // timestamp
		append32(output, 0); // CRC of empty payload
		append32(output, 0); // compressed size
		append32(output, 0); // uncompressed size
		append16(output, static_cast<unsigned>(name.size()));
		append16(output, 0); // extras
		output.insert(output.end(), name.begin(), name.end());
	}
	const std::size_t central_start = output.size();
	for (std::size_t i = 0; i < names.size(); ++i) {
		const auto& name = names[i];
		append32(output, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
		append16(output, 0x0314); // Unix creator
		append16(output, 20);
		append16(output, 0); // flags
		append16(output, 0); // stored
		append32(output, 0); // timestamp
		append32(output, 0); // CRC
		append32(output, 0); // compressed size
		append32(output, 0); // uncompressed size
		append16(output, static_cast<unsigned>(name.size()));
		append16(output, 0); // extras
		append16(output, 0); // comment
		append16(output, 0); // disk
		append16(output, 0); // internal attributes
		append32(output, static_cast<std::size_t>(name.ends_with('/') ? 0040755U : 0100644U) << 16);
		append32(output, offsets[i]);
		output.insert(output.end(), name.begin(), name.end());
	}
	const std::size_t central_size = output.size() - central_start;
	append32(output, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
	append16(output, 0);
	append16(output, 0);
	append16(output, static_cast<unsigned>(names.size()));
	append16(output, static_cast<unsigned>(names.size()));
	append32(output, central_size);
	append32(output, central_start - 8);
	append16(output, 0);
	output.resize(output.size() + 4, 0);
	return output;
}

std::string longPath(std::size_t index, std::size_t length) {
	std::string path = "p" + std::to_string(index) + "/";
	require(path.size() < length, "fixture path too short");
	while (length - path.size() > 240) {
		path.append(239, 'a');
		path += '/';
	}
	path.append(length - path.size(), 'a');
	return path;
}

std::vector<std::string> distinctPaths(std::size_t count, std::size_t length) {
	std::vector<std::string> names;
	names.reserve(count);
	for (std::size_t i = 0; i < count; ++i) names.push_back(longPath(i, length));
	return names;
}

struct Result {
	bool accepted = false;
	std::string error;
	std::size_t peak = 0;
	std::size_t largest = 0;
};

Result validate(const vBytes& archive) {
	Result result;
	allocation_tracking::begin();
	try {
		validateArchiveEntryPaths(archive);
		result.accepted = true;
	} catch (const std::exception& error) {
		allocation_tracking::enabled = false;
		result.error = error.what();
	} catch (...) {
		allocation_tracking::enabled = false;
		throw;
	}
	allocation_tracking::enabled = false;
	result.peak = allocation_tracking::peak;
	result.largest = allocation_tracking::largest;
	return result;
}

void requireBounded(const Result& result) {
	// Up to 65,534 entries, each with a payload record, a span and a path key,
	// plus 1 MiB of path text.
	require(result.largest <= 8 * MIB, "single validation allocation is not bounded");
	require(result.peak <= 24 * MIB, "live validation allocations are not bounded");
}

void testLongDistinctPaths() {
	const auto archive = wrappedZip(distinctPaths(512, 2200));
	const auto result = validate(archive);
	std::cout << "Long-path fixture: " << archive.size() << " archive bytes; "
		<< result.peak << " peak live validation bytes; "
		<< result.largest << " largest allocation.\n";
	require(!result.accepted && result.error == LIMIT_ERROR,
		"oversized distinct paths did not report the path safety limit");
	requireBounded(result);
}

void testBoundary(bool directory, bool over_limit) {
	auto names = distinctPaths(PATH_LIMIT / 1024, 1024);
	if (over_limit) names.back() += 'b';
	if (directory) for (auto& name : names) name += '/';
	const auto result = validate(wrappedZip(names));
	require(over_limit ? (!result.accepted && result.error == LIMIT_ERROR) : result.accepted,
		"normalized path-byte boundary was not enforced exactly");
	requireBounded(result);
}

void testSharedPrefixBudget() {
	const std::string prefix = longPath(0, 3000) + '/';
	std::vector<std::string> names;
	for (unsigned i = 0; i < 512; ++i) names.push_back(prefix + "file" + std::to_string(i));
	const auto result = validate(wrappedZip(names));
	require(!result.accepted && result.error == LIMIT_ERROR,
		"shared prefixes bypassed the aggregate path budget");
	// 1 MiB of path text and its per-entry bookkeeping.
	require(result.peak < 2 * MIB, "shared prefixes used far more memory than their text");
}

void testMaximumLengthPath() {
	constexpr std::size_t MAX_ENTRY_PATH = 3840;
	std::string path;
	path.reserve(MAX_ENTRY_PATH);
	while (path.size() + 2 < MAX_ENTRY_PATH) path += "a/";
	path.append(MAX_ENTRY_PATH - path.size(), 'a');
	const auto accepted = validate(wrappedZip({path}));
	require(accepted.accepted, "single maximum-length nested path (3840 bytes) was rejected");
	requireBounded(accepted);

	std::string over = path + "/b";
	const auto rejected = validate(wrappedZip({over}));
	require(!rejected.accepted && rejected.error.find("Unsafe archive entry path") != std::string::npos,
		"entry path exceeding 3840 bytes was not rejected");
}

void testMaximumEntryCount() {
	std::vector<std::string> names;
	names.reserve(UINT16_MAX - 1);
	for (unsigned i = 0; i < UINT16_MAX - 1; ++i) names.push_back("file" + std::to_string(i));
	const auto result = validate(wrappedZip(names));
	require(result.accepted, "many ordinary short filenames were rejected");
	requireBounded(result);
}

void testConflictsStillRejected() {
	for (const auto& names : {
		std::vector<std::string>{"Dir/File.txt", "dir/file.TXT"},
		std::vector<std::string>{"node", "node/child"},
		// These would sort between the two if the separator did not sort first.
		std::vector<std::string>{"node", "node-x", "node.txt", "node/child"},
		std::vector<std::string>{"node/child", "node"}}) {
		const auto result = validate(wrappedZip(names));
		require(!result.accepted && result.error.starts_with("Archive Security Error:")
			&& result.error != LIMIT_ERROR, "path conflict was not rejected correctly");
	}
	const auto result = validate(wrappedZip({"node/child", "node/"}));
	require(result.accepted, "explicit directory following its child was rejected");
}

vBytes rawDeflate(std::span<const Byte> plain) {
	z_stream s{};
	require(::deflateInit2(&s, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK,
		"deflateInit2 failed");
	struct End { z_stream& st; ~End() { (void)::deflateEnd(&st); } } const guard{s};
	vBytes out(::deflateBound(&s, static_cast<uLong>(plain.size())) + 16);
	s.next_in = const_cast<Bytef*>(plain.data());
	s.avail_in = static_cast<uInt>(plain.size());
	s.next_out = out.data();
	s.avail_out = static_cast<uInt>(out.size());
	require(::deflate(&s, Z_FINISH) == Z_STREAM_END, "deflate failed");
	out.resize(s.total_out);
	return out;
}

vBytes wrappedDeflatedZip(const std::vector<std::pair<std::string, vBytes>>& entries) {
	vBytes output(8, 0);
	struct Meta { std::string name; std::size_t offset; std::uint32_t crc, csz, usz; };
	std::vector<Meta> metas;
	metas.reserve(entries.size());
	for (const auto& [name, plain] : entries) {
		const vBytes comp = rawDeflate(plain);
		const std::uint32_t crc = crc32Update(0, plain);
		const std::size_t off = output.size() - 8;
		append32(output, ZIP_LOCAL_FILE_HEADER_SIGNATURE);
		append16(output, 20);
		append16(output, 0);
		append16(output, 8); // DEFLATE
		append32(output, 0);
		append32(output, crc);
		append32(output, comp.size());
		append32(output, plain.size());
		append16(output, static_cast<unsigned>(name.size()));
		append16(output, 0);
		output.insert(output.end(), name.begin(), name.end());
		output.insert(output.end(), comp.begin(), comp.end());
		metas.push_back({name, off, crc, static_cast<std::uint32_t>(comp.size()),
			static_cast<std::uint32_t>(plain.size())});
	}
	const std::size_t central_start = output.size();
	for (const Meta& m : metas) {
		append32(output, ZIP_CENTRAL_DIRECTORY_SIGNATURE);
		append16(output, 0x0314);
		append16(output, 20);
		append16(output, 0);
		append16(output, 8);
		append32(output, 0);
		append32(output, m.crc);
		append32(output, m.csz);
		append32(output, m.usz);
		append16(output, static_cast<unsigned>(m.name.size()));
		append16(output, 0);
		append16(output, 0);
		append16(output, 0);
		append16(output, 0);
		append32(output, static_cast<std::size_t>(0100644U) << 16);
		append32(output, m.offset);
		output.insert(output.end(), m.name.begin(), m.name.end());
	}
	const std::size_t central_size = output.size() - central_start;
	append32(output, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE);
	append16(output, 0);
	append16(output, 0);
	append16(output, static_cast<unsigned>(metas.size()));
	append16(output, static_cast<unsigned>(metas.size()));
	append32(output, central_size);
	append32(output, central_start - 8);
	append16(output, 0);
	output.resize(output.size() + 4, 0);
	return output;
}

void testDeflateInflaterAllocFailureIsNotCorruption() {
	// Put small entries before a >1 MiB entry so parallel verification sorts the large entry first
	// and reuses the worker's PayloadInflater on earlier-numbered entries if it fails.
	std::vector<std::pair<std::string, vBytes>> entries;
	for (unsigned i = 0; i < 16; ++i) {
		entries.emplace_back("e" + std::to_string(i + 1) + ".txt", vBytes(32 * 1024, static_cast<Byte>('a' + i)));
	}
	entries.emplace_back("z_large.txt", vBytes(1536 * 1024, Byte{'z'}));
	const vBytes archive = wrappedDeflatedZip(entries);

	// Baseline succeeds without injected failures.
	(void)analyzeArchive(archive, true);

	struct ResetFault {
		~ResetFault() {
			allocation_tracking::fail_exact_size.store(0, std::memory_order_relaxed);
			allocation_tracking::fail_remaining.store(0, std::memory_order_relaxed);
		}
	};

	// Single-shot and persistent 256 KiB output_buffer_ allocation failures must throw std::bad_alloc,
	// never a false "Corrupt DEFLATE stream" error.
	for (const std::size_t count : {std::size_t{1}, std::size_t{1}, std::size_t{1}, std::size_t{64}}) {
		ResetFault reset;
		allocation_tracking::fail_exact_size.store(256 * 1024, std::memory_order_relaxed);
		allocation_tracking::fail_remaining.store(count, std::memory_order_relaxed);
		bool caught_bad_alloc = false;
		std::string unexpected_error;
		try {
			(void)analyzeArchive(archive, true);
		} catch (const std::bad_alloc&) {
			caught_bad_alloc = true;
		} catch (const std::exception& e) {
			unexpected_error = e.what();
		}
		require(caught_bad_alloc && unexpected_error.empty(),
			"256 KiB inflater allocation failure reported non-OOM error: " + unexpected_error);
	}

#ifdef PDVZIP_WRAP_ZLIB
	struct ResetZlibFault {
		~ResetZlibFault() {
			zlib_fault::fail_init_mem.store(false, std::memory_order_relaxed);
			zlib_fault::fail_inflate_mem.store(false, std::memory_order_relaxed);
		}
	};
	for (const bool fail_init : {true, false}) {
		ResetZlibFault reset;
		if (fail_init) zlib_fault::fail_init_mem.store(true, std::memory_order_relaxed);
		else zlib_fault::fail_inflate_mem.store(true, std::memory_order_relaxed);
		bool caught_bad_alloc = false;
		std::string unexpected_error;
		try {
			(void)analyzeArchive(archive, true);
		} catch (const std::bad_alloc&) {
			caught_bad_alloc = true;
		} catch (const std::exception& e) {
			unexpected_error = e.what();
		}
		require(caught_bad_alloc && unexpected_error.empty(),
			"zlib Z_MEM_ERROR reported non-OOM error: " + unexpected_error);
	}
#endif

	// Valid archive still verifies cleanly afterward.
	(void)analyzeArchive(archive, true);
}

} // namespace

int main() {
	unsigned failures = 0;
	const auto run = [&failures](std::string_view label, const auto& test) {
		try {
			test();
			std::cout << "PASS: " << label << '\n';
		} catch (const std::exception& error) {
			++failures;
			std::cerr << "FAIL: " << label << ": " << error.what() << '\n';
		}
	};
	run("long distinct path limit", testLongDistinctPaths);
	run("exact file path budget", [] { testBoundary(false, false); });
	run("file path budget plus one", [] { testBoundary(false, true); });
	run("exact directory path budget", [] { testBoundary(true, false); });
	run("directory path budget plus one", [] { testBoundary(true, true); });
	run("shared prefix path budget", testSharedPrefixBudget);
	run("maximum-length nested path", testMaximumLengthPath);
	run("65,534 short filenames", testMaximumEntryCount);
	run("path conflict detection", testConflictsStillRejected);
	run("DEFLATE inflater allocation failure", testDeflateInflaterAllocFailureIsNotCorruption);
	return failures ? 1 : 0;
}

// Input descriptor regression tests. FIFO reads run in alarm-bounded child
// processes so a blocking open fails the test without hanging the suite.
/*
g++ -std=c++23 -O0 -g -I. tests/input_file_tests.cpp file_io.cpp \
  binary_utils.cpp -o /tmp/pdvzip-input-file-tests
*/

#include "pdvzip.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

int failures{};

void expect(bool condition, std::string_view label) {
	if (!condition) {
		std::println(stderr, "FAIL: {}", label);
		++failures;
	}
}

class TemporaryDirectory {
public:
	TemporaryDirectory() {
		std::string pattern = (fs::temp_directory_path() / "pdvzip-input-XXXXXX").string();
		const char* directory = ::mkdtemp(pattern.data());
		if (!directory) {
			throw std::runtime_error("Cannot create test directory");
		}
		path = directory;
	}

	~TemporaryDirectory() {
		std::error_code ec;
		fs::remove_all(path, ec);
	}

	fs::path path;
};

enum class InputKind { cover_image, archive_file };

struct InputCase {
	std::string_view filename;
	InputKind kind;
};

constexpr std::array INPUT_CASES{
	InputCase{"cover.png", InputKind::cover_image},
	InputCase{"archive.zip", InputKind::archive_file},
	InputCase{"archive.jar", InputKind::archive_file}
};

void writeBytes(const fs::path& path, const vBytes& bytes) {
	std::ofstream output(path, std::ios::binary);
	output.write(reinterpret_cast<const char*>(bytes.data()),
		static_cast<std::streamsize>(bytes.size()));
	output.close();
	if (!output) {
		throw std::runtime_error("Cannot write test fixture");
	}
}

vBytes readInput(const fs::path& path, InputKind kind) {
	if (kind == InputKind::cover_image) {
		return readCoverImage(path);
	}
	const ByteBuffer wrapped = OpenedArchiveFile::open(path).readWrapped();
	return vBytes(wrapped.begin(), wrapped.end());
}

bool rejects(const fs::path& path, InputKind kind, std::string_view message) {
	try {
		(void)readInput(path, kind);
	}
	catch (const std::runtime_error& error) {
		return std::string_view(error.what()).find(message) != std::string_view::npos;
	}
	return false;
}

std::size_t descriptorCount() {
	std::size_t count = 0;
	for ([[maybe_unused]] const auto& entry : fs::directory_iterator("/proc/self/fd")) {
		++count;
	}
	return count;
}

enum class FifoState { without_writer, with_writer, symlink };

void testFifoInput(const TemporaryDirectory& directory, const InputCase& input, FifoState state) {
	const std::string scenario = state == FifoState::without_writer ? "without-writer"
		: state == FifoState::with_writer ? "with-writer" : "symlink";
	const fs::path path = directory.path / ("fifo-" + scenario + "-" + std::string(input.filename));
	if (::mkfifo(path.c_str(), 0600) != 0) {
		throw std::runtime_error("Cannot create FIFO fixture");
	}
	fs::path read_path = path;
	if (state == FifoState::symlink) {
		read_path = directory.path / ("link-" + std::string(input.filename));
		fs::create_symlink(path, read_path);
	}
	// Keep a writer present without sending bytes. Validation must reject the
	// descriptor before attempting a read, even when a blocking open can finish.
	const int peer = state == FifoState::with_writer
		? ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC) : -1;
	if (state == FifoState::with_writer && peer < 0) {
		throw std::runtime_error("Cannot open FIFO peer");
	}
	const pid_t child = ::fork();
	if (child != 0 && peer >= 0) {
		::close(peer);
	}
	if (child < 0) {
		throw std::runtime_error("Cannot fork FIFO test");
	}
	if (child == 0) {
		// Without a writer, the original blocking open hangs until SIGALRM.
		// The peer descriptor, when present, stays open in this child.
		::signal(SIGALRM, SIG_DFL);
		::alarm(2);
		try {
			const std::size_t before = descriptorCount();
			const std::string_view message = state == FifoState::symlink
				? "Failed to open file" : "not a regular file";
			for (unsigned repeat = 0; repeat < 32; ++repeat) {
				if (!rejects(read_path, input.kind, message)) {
					::_exit(1);
				}
			}
			::_exit(descriptorCount() == before ? 0 : 2);
		}
		catch (...) {
			::_exit(3);
		}
	}
	int status = 0;
	pid_t result;
	do {
		result = ::waitpid(child, &status, 0);
	} while (result < 0 && errno == EINTR);
	if (result < 0) {
		throw std::runtime_error("Cannot wait for FIFO test");
	}
	expect(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		std::string(input.filename) + ": FIFO " + scenario + " is rejected promptly without leaking descriptors");
}

void testRegularInput(const TemporaryDirectory& directory, const InputCase& input) {
	const fs::path path = directory.path / input.filename;
	vBytes bytes(input.kind == InputKind::cover_image ? 1027 : 65539);
	for (std::size_t index = 0; index < bytes.size(); ++index) {
		bytes[index] = static_cast<Byte>((index * 31) & 0xff);
	}
	if (input.kind == InputKind::archive_file) {
		constexpr std::array<Byte, 4> signature{0x50, 0x4b, 0x03, 0x04};
		std::copy(signature.begin(), signature.end(), bytes.begin());
	}
	else {
		constexpr std::array<Byte, 8> signature{0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};
		std::copy(signature.begin(), signature.end(), bytes.begin());
	}
	writeBytes(path, bytes);
	vBytes expected = bytes;
	if (input.kind == InputKind::archive_file) {
		expected.assign(8, 0); // embedChunks fills in the IDAT header and CRC.
		expected.insert(expected.end(), bytes.begin(), bytes.end());
		expected.insert(expected.end(), 4, 0);
	}
	expect(readInput(path, input.kind) == expected,
		std::string(input.filename) + ": regular file preserves binary bytes and archive wrapping");

	const fs::path symlink = directory.path / ("symlink-" + std::string(input.filename));
	fs::create_symlink(path, symlink);
	expect(rejects(symlink, input.kind, "Failed to open file"),
		std::string(input.filename) + ": symlink to a regular file is rejected");

	const fs::path folder = directory.path / ("directory-" + std::string(input.filename));
	fs::create_directory(folder);
	expect(rejects(folder, input.kind, "not a regular file"),
		std::string(input.filename) + ": directory is rejected");
	expect(rejects(path / "", input.kind, "does not name a file"),
		std::string(input.filename) + ": trailing slash is reported as such");
}

void testConcurrentFileGrowthRejected(const TemporaryDirectory& directory) {
	const fs::path path = directory.path / "growing.zip";
	vBytes bytes(64, Byte{0x2A});
	bytes[0] = 0x50;
	bytes[1] = 0x4B;
	bytes[2] = 0x03;
	bytes[3] = 0x04;
	writeBytes(path, bytes);

	OpenedArchiveFile opened = OpenedArchiveFile::open(path);
	{
		std::ofstream append(path, std::ios::binary | std::ios::app);
		const std::array<char, 16> tail{};
		append.write(tail.data(), static_cast<std::streamsize>(tail.size()));
		append.close();
		if (!append) {
			throw std::runtime_error("Cannot append bytes to growth fixture");
		}
	}

	bool rejected_growth = false;
	try {
		(void)std::move(opened).readWrapped();
	}
	catch (const std::runtime_error& error) {
		rejected_growth = std::string_view(error.what()).find("grew while being read") != std::string_view::npos;
	}
	expect(rejected_growth, "archive that grew between open() and readWrapped() is rejected");
}

void testCoverImageMinimumSize(const TemporaryDirectory& directory) {
	const fs::path small_path = directory.path / "too_small.png";
	writeBytes(small_path, vBytes(66, Byte{0}));
	expect(rejects(small_path, InputKind::cover_image, "Cover image too small"),
		"66-byte PNG is rejected below the 67-byte floor");

	const fs::path floor_path = directory.path / "floor67.png";
	const vBytes floor_bytes(67, Byte{0});
	writeBytes(floor_path, floor_bytes);
	expect(readCoverImage(floor_path) == floor_bytes,
		"67-byte PNG passes the cover-image input size floor");

	const fs::path compact_path = directory.path / "compact86.png";
	const vBytes compact_bytes(86, Byte{0});
	writeBytes(compact_path, compact_bytes);
	expect(readCoverImage(compact_path) == compact_bytes,
		"86-byte compact 68x68 PNG is accepted by readCoverImage");
}

void testLargeParallelArchiveRead(const TemporaryDirectory& directory) {
	// Exceed the 16 MiB parallel-pread threshold and verify exact byte fidelity
	// as well as concurrent file-growth rejection.
	constexpr std::size_t SIZE = 17 * 1024 * 1024 + 521;
	vBytes bytes(SIZE);
	bytes[0] = 0x50;
	bytes[1] = 0x4B;
	bytes[2] = 0x03;
	bytes[3] = 0x04;
	for (std::size_t i = 4; i < SIZE; ++i) {
		bytes[i] = static_cast<Byte>((i * 131u + (i >> 12)) & 0xFFu);
	}
	const fs::path path = directory.path / "large.zip";
	writeBytes(path, bytes);

	const ByteBuffer wrapped = OpenedArchiveFile::open(path).readWrapped();
	expect(wrapped.size() == SIZE + CHUNK_FIELDS_COMBINED_LENGTH
		&& std::ranges::equal(std::span<const Byte>(wrapped).subspan(ZIP_WRAP_PREFIX_SIZE, SIZE), bytes),
		"parallel pread preserves every byte of a >16 MiB archive");

	OpenedArchiveFile growing = OpenedArchiveFile::open(path);
	{
		std::ofstream append(path, std::ios::binary | std::ios::app);
		const char extra = 'Z';
		append.write(&extra, 1);
		append.close();
	}
	bool rejected_growth = false;
	try {
		(void)std::move(growing).readWrapped();
	} catch (const std::runtime_error& error) {
		rejected_growth = std::string_view(error.what()).find("grew while being read") != std::string_view::npos;
	}
	expect(rejected_growth, "parallel pread rejects a >16 MiB archive that grew after open()");
}

} // namespace

int main() {
	try {
		TemporaryDirectory directory;
		for (const InputCase& input : INPUT_CASES) {
			for (const auto state : {FifoState::without_writer, FifoState::with_writer, FifoState::symlink}) {
				testFifoInput(directory, input, state);
			}
			testRegularInput(directory, input);
		}
		for (const auto kind : {InputKind::cover_image, InputKind::archive_file}) {
			expect(rejects("/dev/null", kind, "not a regular file"),
				"character device is rejected before extension or size validation");
		}
		testConcurrentFileGrowthRejected(directory);
		testCoverImageMinimumSize(directory);
		testLargeParallelArchiveRead(directory);
	}
	catch (const std::exception& error) {
		std::println(stderr, "FAIL: unexpected test error: {}", error.what());
		return 1;
	}
	if (failures) {
		std::println(stderr, "{} input-file regression(s) failed", failures);
		return 1;
	}
	std::println("All input-file regression tests passed.");
}

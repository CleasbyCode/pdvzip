// Output descriptor regression tests. Linux / GNU linker wrappers inject
// filesystem races and I/O failures without adding production test hooks.
//
/*
g++ -std=c++23 -O0 -g -I. tests/output_descriptor_tests.cpp file_io.cpp \
  binary_utils.cpp \
  -Wl,--wrap=open,--wrap=write,--wrap=fchmod,--wrap=fsync,--wrap=close,--wrap=linkat,--wrap=renameat2,--wrap=link \
  -o /tmp/pdvzip-output-descriptor-tests
*/

#include "pdvzip.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

extern "C" int __real_open(const char*, int, ...);
extern "C" ssize_t __real_write(int, const void*, std::size_t);
extern "C" int __real_fchmod(int, mode_t);
extern "C" int __real_fsync(int);
extern "C" int __real_close(int);
extern "C" int __real_linkat(int, const char*, int, const char*, int);
extern "C" int __real_renameat2(int, const char*, int, const char*, unsigned int);
extern "C" int __real_link(const char*, const char*);

namespace allocation_fail {
bool active = false;

[[gnu::noinline]] void* allocate(std::size_t size) {
	if (active) throw std::bad_alloc();
	void* p = std::malloc(size != 0 ? size : 1);
	if (!p) throw std::bad_alloc();
	return p;
}

[[gnu::noinline]] void deallocate(void* p) noexcept {
	std::free(p);
}
} // namespace allocation_fail

void* operator new(std::size_t size) { return allocation_fail::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fail::allocate(size); }
void operator delete(void* p) noexcept { allocation_fail::deallocate(p); }
void operator delete[](void* p) noexcept { allocation_fail::deallocate(p); }
void operator delete(void* p, std::size_t) noexcept { allocation_fail::deallocate(p); }
void operator delete[](void* p, std::size_t) noexcept { allocation_fail::deallocate(p); }

namespace {

// How the output is staged before it is published.
enum class Staging {
	anonymous,        // O_TMPFILE, published with linkat
	named,            // hidden temporary (EOPNOTSUPP), published with renameat2(RENAME_NOREPLACE)
	named_enosys,     // hidden temporary (ENOSYS), published with renameat2(RENAME_NOREPLACE)
	named_einval,     // hidden temporary (EINVAL), published with renameat2(RENAME_NOREPLACE)
	named_link_only   // hidden temporary on a filesystem without RENAME_NOREPLACE
};

enum class Injection {
	none,
	short_write_and_eintr,
	write_error,
	zero_write,
	fchmod_eintr,
	fchmod_error,
	fsync_eintr,
	fsync_error,
	close_error,
	close_eintr,
	publish_error,
	name_taken_at_publish,
	replace_staged_before_publish,
	dir_fsync_eintr,
	dir_fsync_error,
	dir_fsync_einval,
	dir_fsync_eopnotsupp,
	dir_open_error,
	dir_open_eacces,
	oom_after_dir_sync,
	dir_fsync_error_and_oom
};

struct Interception {
	Staging staging{Staging::anonymous};
	Injection injection{Injection::none};
	bool active{};
	bool injected{};
	int output_fd{-1};
	int dir_fd{-1};
	unsigned write_calls{};
	unsigned sync_calls{};
	unsigned dir_sync_calls{};
	unsigned close_calls{};
	unsigned publish_calls{};
	bool visible_before_publish{};
	bool saw_output_fd{};
	fs::path staged_path;
	fs::path sentinel_path;
	fs::path planted_path;
};

Interception interception;
int failures{};

void expect(bool condition, std::string_view label) {
	if (!condition) {
		std::println(stderr, "FAIL: {}", label);
		++failures;
	}
}

std::string_view stagingName(Staging staging) {
	switch (staging) {
	case Staging::anonymous: return "O_TMPFILE";
	case Staging::named: return "named temporary";
	case Staging::named_enosys: return "named temporary (ENOSYS)";
	case Staging::named_einval: return "named temporary (EINVAL)";
	case Staging::named_link_only: return "named temporary, link fallback";
	}
	return "?";
}

class TemporaryDirectory {
public:
	TemporaryDirectory() : previous_(fs::current_path()) {
		std::string pattern = (fs::temp_directory_path() / "pdvzip-descriptor-XXXXXX").string();
		const char* directory = ::mkdtemp(pattern.data());
		if (!directory) {
			throw std::runtime_error("Cannot create test directory");
		}
		path_ = directory;
		fs::current_path(path_);
	}

	~TemporaryDirectory() {
		allocation_fail::active = false;
		interception.active = false;
		std::error_code ec;
		fs::current_path(previous_, ec);
		fs::remove_all(path_, ec);
	}

private:
	fs::path previous_;
	fs::path path_;
};

class ScopedUmask {
public:
	explicit ScopedUmask(mode_t mask = 0077) : previous_(::umask(mask)) {}
	~ScopedUmask() { ::umask(previous_); }
private:
	mode_t previous_;
};

vBytes readBytes(const fs::path& path) {
	std::ifstream stream(path, std::ios::binary);
	if (!stream) {
		throw std::runtime_error("Cannot read test output");
	}
	return vBytes(std::istreambuf_iterator<char>(stream), {});
}

mode_t permissions(const fs::path& path) {
	struct stat status{};
	if (::stat(path.c_str(), &status) != 0) {
		throw std::runtime_error("Cannot stat test output");
	}
	return status.st_mode & 07777;
}

// Regular pzip_/pjar_ files in the working directory (planted symlinks excluded).
std::vector<fs::path> outputPaths() {
	std::vector<fs::path> paths;
	for (const auto& entry : fs::directory_iterator(fs::current_path())) {
		const std::string name = entry.path().filename().string();
		if ((name.starts_with("pzip_") || name.starts_with("pjar_")) && !entry.is_symlink()) {
			paths.push_back(entry.path());
		}
	}
	return paths;
}

bool hasStagingLeftover() {
	return std::ranges::any_of(fs::directory_iterator(fs::current_path()), [](const auto& entry) {
		return entry.path().filename().string().starts_with(".pdvzip_tmp_");
	});
}

// Includes zero and high bytes, and spans many injected short writes.
vBytes payload() {
	vBytes bytes(1027);
	for (std::size_t i = 0; i < bytes.size(); ++i) {
		bytes[i] = static_cast<Byte>((i * 31) & 0xff);
	}
	return bytes;
}

void begin(Staging staging, Injection injection) {
	interception = {};
	interception.staging = staging;
	interception.injection = injection;
	interception.active = true;
}

void writeSinglePolyglot(std::span<const Byte> image, bool is_zip_file) {
	const std::array<std::span<const Byte>, 1> parts{image};
	writePolyglotFile(parts, is_zip_file);
}

void testSuccessfulOutput(Staging staging, bool is_zip, Injection injection) {
	TemporaryDirectory directory;
	ScopedUmask mask;
	begin(staging, injection);
	const vBytes bytes = payload();
	try {
		writeSinglePolyglot(bytes, is_zip);
	}
	catch (const std::exception& error) {
		expect(false, std::format("[{}] successful output threw: {}", stagingName(staging), error.what()));
	}
	interception.active = false;
	const auto paths = outputPaths();
	expect(paths.size() == 1, "successful write creates exactly one output");
	if (paths.size() == 1) {
		expect(paths[0].filename().string().starts_with(is_zip ? "pzip_" : "pjar_"),
			"output uses the requested ZIP/JAR prefix");
		expect(readBytes(paths[0]) == bytes, "all output bytes survive interrupted and short writes");
		expect(permissions(paths[0]) == (injection == Injection::fchmod_error ? 0600 : 0700),
			"output permissions respect umask 0077 and warning-only chmod failure");
	}
	if (injection != Injection::none) {
		expect(interception.injected, "requested success-path fault was exercised");
	}
	expect(interception.saw_output_fd, "staged output descriptor was observed");
	expect(!interception.visible_before_publish, "no output name exists before publication");
	expect(!hasStagingLeftover(), "no hidden staging file is left behind");
	expect(interception.sync_calls >= 1, "successful output was fsynced");
	expect(interception.dir_sync_calls >= 1, "successful output synced its parent directory");
	if (injection == Injection::short_write_and_eintr) {
		expect(interception.write_calls > 5, "short writes were completed through repeated writes");
	}
}

void testFailure(Staging staging, Injection injection) {
	TemporaryDirectory directory;
	begin(staging, injection);
	bool threw{};
	std::string message;
	try {
		writeSinglePolyglot(payload(), true);
	}
	catch (const std::runtime_error& error) {
		threw = true;
		message = error.what();
	}
	interception.active = false;
	expect(interception.injected, std::format("[{}] requested output failure was exercised", stagingName(staging)));
	expect(threw, "output failure is reported to the caller");
	if (injection != Injection::zero_write) { // which sets no errno
		const int injected_errno = injection == Injection::close_eintr ? EINTR : EIO;
		expect(message.contains(std::generic_category().message(injected_errno)),
			std::format("[{}] output failure names the system error: {}", stagingName(staging), message));
	}
	expect(outputPaths().empty(), "failed output is removed");
	expect(!hasStagingLeftover(), "failed output leaves no hidden staging file");
	if (injection == Injection::close_error || injection == Injection::close_eintr) {
		expect(interception.close_calls == 1, "failed close is never retried on a released descriptor");
	}
}

// Another process takes the chosen name -- here with a symlink to a private
// file -- between the name being picked and the file being published. The
// publish must not follow or replace it, and must move on to another name.
void testNameTakenAtPublish(Staging staging) {
	TemporaryDirectory directory;
	ScopedUmask mask(0022);
	begin(staging, Injection::name_taken_at_publish);
	interception.sentinel_path = fs::current_path() / "private.txt";
	const vBytes private_bytes{'p', 'r', 'i', 'v', 'a', 't', 'e'};
	{
		std::ofstream sentinel(interception.sentinel_path, std::ios::binary);
		sentinel.write(reinterpret_cast<const char*>(private_bytes.data()), private_bytes.size());
	}
	if (::chmod(interception.sentinel_path.c_str(), 0600) != 0) {
		throw std::runtime_error("Cannot protect test sentinel");
	}
	const vBytes bytes = payload();
	bool threw{};
	try {
		writeSinglePolyglot(bytes, true);
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	interception.active = false;
	expect(!threw, std::format("[{}] a taken name is retried, not fatal", stagingName(staging)));
	expect(interception.injected, "output name was taken during publication");
	expect(interception.publish_calls >= 2, "publication moved on to another name");
	expect(fs::is_symlink(interception.planted_path), "the entry that took the name is not replaced");
	expect(permissions(interception.sentinel_path) == 0600, "planted symlink cannot change private target permissions");
	expect(readBytes(interception.sentinel_path) == private_bytes, "private target bytes are unchanged");
	const auto paths = outputPaths();
	expect(paths.size() == 1, "exactly one output is published under a free name");
	if (paths.size() == 1) {
		expect(readBytes(paths[0]) == bytes, "published output retains all requested bytes");
		expect(permissions(paths[0]) == 0755, "published output is executable");
	}
	expect(!hasStagingLeftover(), "no hidden staging file is left behind");
}

void testMultiPartOutput(Staging staging, Injection injection) {
	TemporaryDirectory directory;
	ScopedUmask mask;
	begin(staging, injection);
	const vBytes bytes = payload();
	const std::span<const Byte> full(bytes);
	// Include an empty span between non-empty slices to verify that empty
	// parts and partial writes are handled across part boundaries.
	const std::array<std::span<const Byte>, 4> parts{{
		full.subspan(0, 19),
		{},
		full.subspan(19, 513),
		full.subspan(532)
	}};

	const bool expect_failure =
		injection == Injection::write_error || injection == Injection::zero_write;
	bool threw{};
	try {
		writePolyglotFile(parts, true);
	}
	catch (const std::runtime_error&) {
		threw = true;
	}
	interception.active = false;

	expect(interception.write_calls >= 1,
		std::format("[{}] multi-part output wrote its parts", stagingName(staging)));
	expect(!interception.visible_before_publish,
		"multi-part output is not visible before publication");
	expect(!hasStagingLeftover(), "multi-part output leaves no hidden staging file");

	if (expect_failure) {
		expect(interception.injected,
			std::format("[{}] requested multi-part write failure was exercised", stagingName(staging)));
		expect(threw, "multi-part write failure is reported to the caller");
		expect(outputPaths().empty(), "failed multi-part output leaves no published file");
		return;
	}

	expect(!threw, std::format("[{}] multi-part write output succeeded", stagingName(staging)));
	const auto paths = outputPaths();
	expect(paths.size() == 1, "multi-part write creates exactly one output");
	if (paths.size() == 1) {
		expect(readBytes(paths[0]) == bytes, "multi-part write preserves all bytes in order");
		expect(permissions(paths[0]) == 0700, "multi-part write output respects umask 0077");
	}
	if (injection == Injection::short_write_and_eintr) {
		expect(interception.injected, "multi-part write EINTR fault was exercised");
		expect(interception.write_calls > 5,
			"multi-part short write calls completed through repeated calls");
	}
}

// The output name is random: if stdout cannot take it, the error must carry it.
void testStdoutFailure(bool closed) {
	TemporaryDirectory directory;
	(void)std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	if (saved < 0) {
		throw std::runtime_error("Cannot save stdout");
	}
	if (closed) {
		(void)::close(STDOUT_FILENO);
	} else {
		const int full = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
		if (full < 0 || ::dup2(full, STDOUT_FILENO) < 0) {
			throw std::runtime_error("Cannot redirect stdout");
		}
		(void)::close(full);
	}
	std::string message;
	try {
		writeSinglePolyglot(payload(), true);
	}
	catch (const std::runtime_error& error) {
		message = error.what();
	}
	(void)::dup2(saved, STDOUT_FILENO);
	(void)::close(saved);
	std::clearerr(stdout);

	const auto paths = outputPaths();
	expect(paths.size() == 1, "a stdout failure keeps the finished output");
	if (closed) {
		expect(message.empty(), "a deliberately closed stdout is not an error");
	} else if (paths.size() == 1) {
		expect(message.contains(paths[0].filename().string())
			&& message.contains(std::generic_category().message(ENOSPC)),
			"a stdout failure reports the output name and the system error");
	}
}

void testStdoutBufferedOverflowFailure() {
	(void)std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	if (saved < 0) {
		throw std::runtime_error("Cannot save stdout");
	}
	const int full = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
	if (full < 0 || ::dup2(full, STDOUT_FILENO) < 0) {
		(void)::close(saved);
		if (full >= 0) {
			(void)::close(full);
		}
		throw std::runtime_error("Cannot redirect stdout");
	}
	(void)::close(full);

	// Exceed stdio buffering so fwrite() itself hits ENOSPC before flushStdout().
	writeStdout(std::string(16384, 'x'));
	const std::error_code stdout_error = flushStdout();

	(void)::dup2(saved, STDOUT_FILENO);
	(void)::close(saved);
	std::clearerr(stdout);

	expect(stdout_error == std::make_error_code(std::errc::no_space_on_device),
		"an earlier stdout write failure preserves its errno across flushStdout");
}

void testUmaskMasking() {
	const std::array<std::pair<mode_t, mode_t>, 5> cases = {{
		{0000, 0755},
		{0002, 0755},
		{0022, 0755},
		{0027, 0750},
		{0077, 0700},
	}};
	for (const auto& [mask_value, expected_mode] : cases) {
		TemporaryDirectory directory;
		ScopedUmask mask(mask_value);
		begin(Staging::anonymous, Injection::none);
		writeSinglePolyglot(payload(), true);
		interception.active = false;
		const auto paths = outputPaths();
		expect(paths.size() == 1, std::format("umask {:04o} creates one output", mask_value));
		if (paths.size() == 1) {
			expect(permissions(paths[0]) == expected_mode,
				std::format("umask {:04o} yields mode {:04o}", mask_value, expected_mode));
		}
	}
}

void testStagedReplacementRejected(Staging staging) {
	TemporaryDirectory directory;
	ScopedUmask mask(0022);
	begin(staging, Injection::replace_staged_before_publish);
	std::string error_message;
	try {
		writeSinglePolyglot(payload(), true);
	}
	catch (const std::runtime_error& error) {
		error_message = error.what();
	}
	interception.active = false;
	expect(interception.injected,
		std::format("[{}] staged replacement fault was injected", stagingName(staging)));
	expect(error_message.find("Staged temporary output file was replaced") != std::string::npos,
		std::format("[{}] replaced staged file is refused before publication", stagingName(staging)));
	expect(outputPaths().empty(),
		std::format("[{}] replaced staged file is never published", stagingName(staging)));
	const vBytes attacker{'a', 't', 't', 'a', 'c', 'k', 'e', 'r'};
	expect(fs::exists(interception.staged_path) && readBytes(interception.staged_path) == attacker,
		std::format("[{}] destructor does not unlink an attacker-replaced path", stagingName(staging)));
	std::error_code ec;
	fs::remove(interception.staged_path, ec);
}

class CaptureFd {
public:
	CaptureFd(int target_fd, std::FILE* stream, const char* file_name)
		: target_fd_(target_fd), stream_(stream), path_(fs::current_path() / file_name) {
		(void)std::fflush(stream_);
		saved_fd_ = ::dup(target_fd_);
		const int cap_fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if (saved_fd_ < 0 || cap_fd < 0 || ::dup2(cap_fd, target_fd_) < 0) {
			if (cap_fd >= 0) (void)::close(cap_fd);
			if (saved_fd_ >= 0) (void)::close(saved_fd_);
			throw std::runtime_error("Cannot redirect descriptor for capture");
		}
		(void)::close(cap_fd);
		std::clearerr(stream_);
	}

	std::string finish() {
		if (saved_fd_ >= 0) {
			(void)std::fflush(stream_);
			(void)::dup2(saved_fd_, target_fd_);
			(void)::close(saved_fd_);
			saved_fd_ = -1;
			std::clearerr(stream_);
		}
		std::ifstream in(path_, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), {});
	}

	~CaptureFd() {
		if (saved_fd_ >= 0) {
			(void)std::fflush(stream_);
			(void)::dup2(saved_fd_, target_fd_);
			(void)::close(saved_fd_);
			std::clearerr(stream_);
		}
	}

private:
	int target_fd_;
	std::FILE* stream_;
	int saved_fd_{-1};
	fs::path path_;
};

void testDirectorySyncHandling() {
	// 1. Interrupted directory fsync is retried and succeeds.
	{
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		begin(Staging::anonymous, Injection::dir_fsync_eintr);
		const vBytes bytes = payload();
		std::string err_msg;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::exception& e) {
			err_msg = e.what();
		}
		interception.active = false;
		const std::string out_text = cap_out.finish();
		const auto paths = outputPaths();
		expect(err_msg.empty(), "interrupted directory fsync retries and succeeds");
		expect(interception.injected && interception.dir_sync_calls >= 2,
			"interrupted directory fsync was retried");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"retried directory fsync keeps the complete output");
		if (paths.size() == 1) {
			expect(out_text.contains(paths[0].filename().string()) && out_text.contains("Complete!"),
				"retried directory fsync reports completion");
		}
	}

	// 2. Genuine directory fsync / open failures retain the output, suppress Complete!, and report the filename.
	for (Injection inj : {Injection::dir_fsync_error, Injection::dir_open_error}) {
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		begin(Staging::anonymous, inj);
		const vBytes bytes = payload();
		std::string err_msg;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::runtime_error& e) {
			err_msg = e.what();
		}
		interception.active = false;
		const std::string out_text = cap_out.finish();
		const auto paths = outputPaths();
		expect(interception.injected, "genuine directory sync failure was injected");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"directory sync failure retains the completed output file");
		expect(!out_text.contains("Complete!"),
			"directory sync failure does not print Complete!");
		if (paths.size() == 1) {
			expect(err_msg.contains(paths[0].filename().string())
				&& err_msg.contains(std::generic_category().message(EIO)),
				"directory sync failure reports the published filename and system error");
		}
	}

	// 3. Unsupported directory sync warns on stderr, retains output, and still succeeds.
	for (Injection inj : {Injection::dir_fsync_einval, Injection::dir_fsync_eopnotsupp, Injection::dir_open_eacces}) {
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		CaptureFd cap_err(STDERR_FILENO, stderr, ".cap_err");
		begin(Staging::anonymous, inj);
		const vBytes bytes = payload();
		std::string err_msg;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::exception& e) {
			err_msg = e.what();
		}
		interception.active = false;
		const std::string out_text = cap_out.finish();
		const std::string err_text = cap_err.finish();
		const auto paths = outputPaths();
		expect(interception.injected, "unsupported directory sync was injected");
		expect(err_msg.empty(), "unsupported directory sync warns instead of failing");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"unsupported directory sync keeps the completed output file");
		if (paths.size() == 1) {
			const std::string name = paths[0].filename().string();
			expect(out_text.contains(name) && out_text.contains("Complete!"),
				"unsupported directory sync reports completion on stdout");
			expect(err_text.contains("Warning: Could not sync output directory") && err_text.contains(name),
				"unsupported directory sync warns with the published filename on stderr");
		}
	}
}

void testPostPublishAllocationFailures() {
	// 1. OOM immediately after directory sync still reports the published filename and succeeds.
	{
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		begin(Staging::anonymous, Injection::oom_after_dir_sync);
		const vBytes bytes = payload();
		bool threw = false;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (...) {
			allocation_fail::active = false;
			threw = true;
		}
		allocation_fail::active = false;
		interception.active = false;
		const std::string out_text = cap_out.finish();
		const auto paths = outputPaths();
		expect(interception.injected, "post-directory-sync OOM guard was armed");
		expect(!threw, "post-publication success reporting needs no heap allocations");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"post-publication OOM keeps the completed output");
		if (paths.size() == 1) {
			const std::string name = paths[0].filename().string();
			expect(out_text.contains(name) && out_text.contains("Complete!"),
				"post-publication OOM still reports the published filename and completion");
		}
	}

	// 2. OOM combined with /dev/full stdout failure still reports the published filename to stderr.
	{
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_err(STDERR_FILENO, stderr, ".cap_err");
		(void)std::fflush(stdout);
		const int saved_out = ::dup(STDOUT_FILENO);
		const int full = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
		if (saved_out < 0 || full < 0 || ::dup2(full, STDOUT_FILENO) < 0) {
			throw std::runtime_error("Cannot redirect stdout to /dev/full for OOM test");
		}
		(void)::close(full);
		std::clearerr(stdout);

		begin(Staging::anonymous, Injection::oom_after_dir_sync);
		const vBytes bytes = payload();
		bool caught_bad_alloc = false;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::bad_alloc&) {
			allocation_fail::active = false;
			caught_bad_alloc = true;
		}
		catch (...) {
			allocation_fail::active = false;
		}
		allocation_fail::active = false;
		interception.active = false;
		(void)::dup2(saved_out, STDOUT_FILENO);
		(void)::close(saved_out);
		std::clearerr(stdout);
		const std::string err_text = cap_err.finish();
		const auto paths = outputPaths();
		expect(caught_bad_alloc, "OOM while reporting stdout failure propagates bad_alloc");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"OOM + stdout failure retains the published output");
		if (paths.size() == 1) {
			expect(err_text.contains(paths[0].filename().string()),
				"OOM fallback reports the published filename to stderr on stdout failure");
		}
	}

	// 3. OOM combined with directory fsync EIO still reports the published filename to stderr.
	{
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		CaptureFd cap_err(STDERR_FILENO, stderr, ".cap_err");
		begin(Staging::anonymous, Injection::dir_fsync_error_and_oom);
		const vBytes bytes = payload();
		bool caught_bad_alloc = false;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::bad_alloc&) {
			allocation_fail::active = false;
			caught_bad_alloc = true;
		}
		catch (...) {
			allocation_fail::active = false;
		}
		allocation_fail::active = false;
		interception.active = false;
		const std::string out_text = cap_out.finish();
		const std::string err_text = cap_err.finish();
		const auto paths = outputPaths();
		expect(caught_bad_alloc, "OOM while reporting directory sync failure propagates bad_alloc");
		expect(!out_text.contains("Complete!"), "OOM + directory sync failure does not print Complete!");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"OOM + directory sync failure retains the published output");
		if (paths.size() == 1) {
			expect(err_text.contains(paths[0].filename().string()),
				"OOM fallback reports the published filename to stderr on directory sync failure");
		}
	}

	// 4. Top-level error reporter (writeSanitizedError) works without heap allocations under OOM.
	{
		TemporaryDirectory directory;
		ScopedUmask mask;
		CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
		CaptureFd cap_err(STDERR_FILENO, stderr, ".cap_err");
		begin(Staging::anonymous, Injection::dir_fsync_error);
		const vBytes bytes = payload();
		bool caught_runtime_error = false;
		try {
			writeSinglePolyglot(bytes, true);
		}
		catch (const std::exception& e) {
			caught_runtime_error = true;
			allocation_fail::active = true;
			writeSanitizedError(e.what());
			allocation_fail::active = false;
		}
		allocation_fail::active = false;
		interception.active = false;
		(void)cap_out.finish();
		const std::string err_text = cap_err.finish();
		const auto paths = outputPaths();
		expect(caught_runtime_error, "directory sync failure threw std::exception");
		expect(paths.size() == 1 && readBytes(paths[0]) == bytes,
			"top-level OOM error reporting retains the published output");
		if (paths.size() == 1) {
			expect(err_text.contains(paths[0].filename().string())
				&& err_text.contains(std::generic_category().message(EIO)),
				"writeSanitizedError reports published filename and system error with zero heap allocations");
		}

		// Also verify multi-chunk flushing and control/bidi sanitization under OOM.
		const std::string sample = std::string(300, 'a') + "\x1b[31m\n\xC2\x9B\xE2\x80\xAE" "pzip_12345.png";
		const std::string expected = "\n" + std::string(300, 'a') + "?[31m\n??pzip_12345.png\n\n";
		CaptureFd cap_san(STDERR_FILENO, stderr, ".cap_san");
		allocation_fail::active = true;
		writeSanitizedError(sample);
		allocation_fail::active = false;
		expect(cap_san.finish() == expected,
			"writeSanitizedError sanitizes controls across buffer chunks under OOM");
	}
}

void testLargeOutputExactSize() {
	// Exercise the >= 1 MiB fallocate() path at the exact boundary and above it.
	for (const std::size_t size : {std::size_t{1024 * 1024}, std::size_t{1024 * 1024 + 37}}) {
		vBytes large(size);
		for (std::size_t i = 0; i < size; ++i) {
			large[i] = static_cast<Byte>((i * 131u + (i >> 8)) & 0xFFu);
		}
		for (const Staging staging : {Staging::anonymous, Staging::named}) {
			TemporaryDirectory directory;
			ScopedUmask mask;
			CaptureFd cap_out(STDOUT_FILENO, stdout, ".cap_out");
			begin(staging, Injection::none);
			writeSinglePolyglot(large, true);
			interception.active = false;
			(void)cap_out.finish();
			const auto paths = outputPaths();
			expect(paths.size() == 1,
				std::format("[{}] {}-byte output creates one file", stagingName(staging), size));
			if (paths.size() == 1) {
				expect(fs::file_size(paths[0]) == size,
					std::format("[{}] {}-byte output has exact file size", stagingName(staging), size));
				expect(readBytes(paths[0]) == large,
					std::format("[{}] {}-byte output preserves exact bytes", stagingName(staging), size));
			}
		}
	}
}

bool isOutputDescriptor(int fd) {
	return interception.active && fd > STDERR_FILENO && fd == interception.output_fd;
}

bool isDirDescriptor(int fd) {
	return interception.active && fd > STDERR_FILENO && fd == interception.dir_fd;
}

// Shared by the three publish primitives: plant a symlink at the target name
// first, or fail outright, when the test asks for it.
bool interceptPublish(const char* name, int& result) {
	if (!interception.active) {
		return false;
	}
	++interception.publish_calls;
	if (interception.injection == Injection::name_taken_at_publish && !interception.injected) {
		interception.planted_path = fs::current_path() / name;
		fs::create_symlink(interception.sentinel_path, interception.planted_path);
		interception.injected = true;
	}
	if (interception.injection == Injection::publish_error && !interception.injected) {
		interception.injected = true;
		errno = EIO;
		result = -1;
		return true;
	}
	return false;
}

} // namespace

extern "C" int __wrap_open(const char* path, int flags, ...) {
	mode_t mode = 0;
	if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
		va_list args;
		va_start(args, flags);
		mode = static_cast<mode_t>(va_arg(args, int));
		va_end(args);
	}
	const bool is_tmpfile = (flags & O_TMPFILE) == O_TMPFILE;
	const bool is_dir_open = !is_tmpfile && path != nullptr && std::string_view(path) == "."
		&& (flags & O_DIRECTORY) != 0;
	if (interception.active && is_dir_open && !interception.injected
		&& (interception.injection == Injection::dir_open_error
			|| interception.injection == Injection::dir_open_eacces)) {
		interception.injected = true;
		errno = interception.injection == Injection::dir_open_error ? EIO : EACCES;
		return -1;
	}
	if (interception.active && is_tmpfile && interception.staging != Staging::anonymous) {
		if (interception.staging == Staging::named_enosys) {
			errno = ENOSYS;
		} else if (interception.staging == Staging::named_einval) {
			errno = EINVAL;
		} else {
			errno = EOPNOTSUPP; // this "filesystem" has no O_TMPFILE
		}
		return -1;
	}
	const int fd = __real_open(path, flags, mode);
	if (interception.active && fd >= 0 && is_dir_open) {
		interception.dir_fd = fd;
	}
	if (interception.active && fd >= 0
		&& (is_tmpfile || std::string_view(path).starts_with(".pdvzip_tmp_"))) {
		interception.output_fd = fd;
		interception.saw_output_fd = true;
		if (!is_tmpfile) {
			interception.staged_path = fs::current_path() / path;
		}
	}
	return fd;
}

extern "C" ssize_t __wrap_write(int fd, const void* data, std::size_t size) {
	if (!isOutputDescriptor(fd)) {
		return __real_write(fd, data, size);
	}
	++interception.write_calls;
	if (!outputPaths().empty()) {
		interception.visible_before_publish = true;
	}

	const std::size_t capped = std::min<std::size_t>(size, 7);
	if (interception.injection == Injection::short_write_and_eintr) {
		if (!interception.injected) {
			interception.injected = true;
			errno = EINTR;
			return -1;
		}
		return __real_write(fd, data, capped);
	}
	if (interception.injection == Injection::write_error || interception.injection == Injection::zero_write) {
		if (interception.write_calls == 1) {
			return __real_write(fd, data, capped);
		}
		interception.injected = true;
		errno = EIO;
		return interception.injection == Injection::zero_write ? 0 : -1;
	}
	return __real_write(fd, data, size);
}

extern "C" int __wrap_fchmod(int fd, mode_t mode) {
	if (isOutputDescriptor(fd) && !interception.injected
		&& (interception.injection == Injection::fchmod_eintr || interception.injection == Injection::fchmod_error)) {
		interception.injected = true;
		errno = interception.injection == Injection::fchmod_eintr ? EINTR : EACCES;
		return -1;
	}
	return __real_fchmod(fd, mode);
}

extern "C" int __wrap_fsync(int fd) {
	if (isDirDescriptor(fd)) {
		++interception.dir_sync_calls;
		if (!interception.injected) {
			if (interception.injection == Injection::dir_fsync_eintr) {
				interception.injected = true;
				errno = EINTR;
				return -1;
			}
			if (interception.injection == Injection::dir_fsync_error
				|| interception.injection == Injection::dir_fsync_error_and_oom) {
				interception.injected = true;
				if (interception.injection == Injection::dir_fsync_error_and_oom) {
					allocation_fail::active = true;
				}
				errno = EIO;
				return -1;
			}
			if (interception.injection == Injection::dir_fsync_einval) {
				interception.injected = true;
				errno = EINVAL;
				return -1;
			}
			if (interception.injection == Injection::dir_fsync_eopnotsupp) {
				interception.injected = true;
				errno = EOPNOTSUPP;
				return -1;
			}
		}
		const int rc = __real_fsync(fd);
		if (rc == 0 && !interception.injected
			&& interception.injection == Injection::oom_after_dir_sync) {
			interception.injected = true;
			allocation_fail::active = true;
		}
		return rc;
	}
	if (!isOutputDescriptor(fd)) {
		return __real_fsync(fd);
	}
	++interception.sync_calls;
	if (!outputPaths().empty()) {
		interception.visible_before_publish = true;
	}
	if (!interception.injected && (interception.injection == Injection::fsync_eintr
		|| interception.injection == Injection::fsync_error)) {
		interception.injected = true;
		errno = interception.injection == Injection::fsync_eintr ? EINTR : EIO;
		return -1;
	}
	const int rc = __real_fsync(fd);
	if (rc == 0 && !interception.injected
		&& interception.injection == Injection::replace_staged_before_publish
		&& !interception.staged_path.empty()) {
		interception.injected = true;
		std::error_code ec;
		fs::remove(interception.staged_path, ec);
		std::ofstream replacement(interception.staged_path, std::ios::binary | std::ios::trunc);
		replacement.write("attacker", 8);
		replacement.close();
	}
	return rc;
}

extern "C" int __wrap_close(int fd) {
	if (isDirDescriptor(fd)) {
		interception.dir_fd = -1;
	}
	if (isOutputDescriptor(fd)) {
		++interception.close_calls;
		// The number may be reused (e.g. by the directory fsync) once closed.
		interception.output_fd = -1;
		if (!interception.injected && (interception.injection == Injection::close_error
			|| interception.injection == Injection::close_eintr)) {
			interception.injected = true;
			// Linux releases the descriptor even when close reports these errors.
			(void)__real_close(fd);
			errno = interception.injection == Injection::close_eintr ? EINTR : EIO;
			return -1;
		}
	}
	return __real_close(fd);
}

extern "C" int __wrap_linkat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, int flags) {
	int result = 0;
	if (interceptPublish(newpath, result)) {
		return result;
	}
	return __real_linkat(olddirfd, oldpath, newdirfd, newpath, flags);
}

extern "C" int __wrap_renameat2(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, unsigned int flags) {
	if (interception.active && interception.staging == Staging::named_link_only) {
		errno = EINVAL; // RENAME_NOREPLACE unsupported here
		return -1;
	}
	int result = 0;
	if (interceptPublish(newpath, result)) {
		return result;
	}
	return __real_renameat2(olddirfd, oldpath, newdirfd, newpath, flags);
}

extern "C" int __wrap_link(const char* oldpath, const char* newpath) {
	int result = 0;
	if (interceptPublish(newpath, result)) {
		return result;
	}
	return __real_link(oldpath, newpath);
}

int main(int argc, char** argv) {
	try {
		if (argc == 2 && std::string_view(argv[1]) == "--race-only") {
			for (Staging staging : {Staging::anonymous, Staging::named, Staging::named_enosys,
				Staging::named_einval, Staging::named_link_only}) {
				testNameTakenAtPublish(staging);
			}
			testUmaskMasking();
			testStagedReplacementRejected(Staging::named);
			testStagedReplacementRejected(Staging::named_link_only);
		}
		else {
			for (Staging staging : {Staging::anonymous, Staging::named, Staging::named_enosys,
				Staging::named_einval, Staging::named_link_only}) {
				for (bool is_zip : {true, false}) {
					testSuccessfulOutput(staging, is_zip, Injection::none);
				}
				for (Injection injection : {Injection::short_write_and_eintr, Injection::fchmod_eintr,
					Injection::fchmod_error, Injection::fsync_eintr}) {
					testSuccessfulOutput(staging, true, injection);
				}
				for (Injection injection : {Injection::write_error, Injection::zero_write,
					Injection::fsync_error, Injection::close_error, Injection::close_eintr,
					Injection::publish_error}) {
					testFailure(staging, injection);
				}
				for (Injection injection : {Injection::none, Injection::short_write_and_eintr,
					Injection::write_error, Injection::zero_write}) {
					testMultiPartOutput(staging, injection);
				}
				testNameTakenAtPublish(staging);
			}
			testStdoutFailure(false);
			testStdoutFailure(true);
			testStdoutBufferedOverflowFailure();
			testDirectorySyncHandling();
			testPostPublishAllocationFailures();
			testUmaskMasking();
			testLargeOutputExactSize();
			testStagedReplacementRejected(Staging::named);
			testStagedReplacementRejected(Staging::named_link_only);
		}
	}
	catch (const std::exception& error) {
		interception.active = false;
		expect(false, std::string("test fixture failed: ") + error.what());
	}
	std::println("Output descriptor regression tests: {} failure(s).", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

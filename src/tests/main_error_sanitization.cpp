// Regression test for main.cpp's top-level error sanitization and OOM handling.
#include "pdvzip.h"

#include <cstdio>
#include <cstdlib>
#include <new>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>

namespace allocation_fail {
bool active = false;

[[gnu::noinline]] void* allocate(std::size_t size) {
	if (active) throw std::bad_alloc();
	void* p = std::malloc(size != 0 ? size : 1);
	if (!p) throw std::bad_alloc();
	return p;
}

[[gnu::noinline]] void deallocate(void* p) noexcept { std::free(p); }
} // namespace allocation_fail

void* operator new(std::size_t size) { return allocation_fail::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fail::allocate(size); }
void operator delete(void* p) noexcept { allocation_fail::deallocate(p); }
void operator delete[](void* p) noexcept { allocation_fail::deallocate(p); }
void operator delete(void* p, std::size_t) noexcept { allocation_fail::deallocate(p); }
void operator delete[](void* p, std::size_t) noexcept { allocation_fail::deallocate(p); }

namespace {

enum class ThrowMode { control_error, control_error_then_oom, bad_alloc };
ThrowMode g_mode = ThrowMode::control_error;

} // namespace

ProgramArgs ProgramArgs::parse(int, char**) {
	if (g_mode == ThrowMode::bad_alloc) throw std::bad_alloc();
	if (g_mode == ThrowMode::control_error_then_oom) {
		std::runtime_error err("Write File Error: Created pzip_12345.png, but failed: \x1b[31mEIO");
		allocation_fail::active = true;
		throw err;
	}
	throw std::runtime_error("line one\x1b[31m\n\xC2\x9B" "2J\r\xE2\x80\xAE" "end");
}

void displayInfo() {}
UserArguments promptForArguments(FileType) { return {}; }
bool hasFileExtension(std::string_view, std::initializer_list<std::string_view>) { return true; }
vBytes readCoverImage(const std::string&) { return {}; }
OpenedArchiveFile::OpenedArchiveFile(int fd, std::string path, std::size_t file_size) noexcept
	: fd_(fd), path_(std::move(path)), file_size_(file_size) {}
OpenedArchiveFile::~OpenedArchiveFile() = default;
OpenedArchiveFile OpenedArchiveFile::open(const std::string&) { return OpenedArchiveFile(-1, {}, 0); }
ByteBuffer OpenedArchiveFile::readWrapped() && { return {}; }
std::size_t optimizeImage(vBytes&, CoverWarnings*) { return 0; }
std::string trailingDataNote(std::size_t) { return {}; }
ArchiveMetadata analyzeArchive(std::span<const Byte>, bool) { return {}; }
vBytes buildExtractionScript(FileType, const std::string&, const UserArguments&) { return {}; }
std::array<std::span<const Byte>, 5> PolyglotImage::parts() const { return {}; }
PolyglotImage embedChunks(vBytes, vBytes, ByteBuffer, std::span<const VerifiedStoredSpan>) { return {}; }
void writePolyglotFile(std::span<const std::span<const Byte>>, bool) {}

#define main pdvzip_cli_main
#include "main.cpp"
#undef main

int main() {
	int failures = 0;
	const auto runCase = [&](ThrowMode mode, std::string_view expected, std::string_view label) {
		g_mode = mode;
		(void)std::fflush(stderr);
		int pipe_fds[2]{-1, -1};
		const int saved_err = ::dup(STDERR_FILENO);
		if (::pipe(pipe_fds) != 0 || saved_err < 0 || ::dup2(pipe_fds[1], STDERR_FILENO) < 0) {
			throw std::runtime_error("Could not redirect stderr.");
		}
		(void)::close(pipe_fds[1]);

		char prog[] = "pdvzip";
		char* argv[] = {prog, nullptr};
		const int rc = pdvzip_cli_main(1, argv);
		allocation_fail::active = false;

		(void)std::fflush(stderr);
		(void)::dup2(saved_err, STDERR_FILENO);
		(void)::close(saved_err);
		std::string captured;
		char buf[256];
		for (ssize_t n; (n = ::read(pipe_fds[0], buf, sizeof(buf))) > 0;) {
			captured.append(buf, static_cast<std::size_t>(n));
		}
		(void)::close(pipe_fds[0]);

		if (rc != 1 || captured != expected) {
			std::println(stderr, "FAIL: {} (rc={}, got [{}], expected [{}])", label, rc, captured, expected);
			++failures;
		}
	};

	runCase(ThrowMode::control_error, "\nline one?[31m\n?2J??end\n\n",
		"main.cpp cleans C0, C1, CR, and bidi controls from error messages");
	runCase(ThrowMode::control_error_then_oom,
		"\nWrite File Error: Created pzip_12345.png, but failed: ?[31mEIO\n\n",
		"main.cpp cleans and reports post-publication errors without heap allocations under OOM");
	runCase(ThrowMode::bad_alloc, "\nError: Out of memory.\n\n",
		"main.cpp reports bad_alloc cleanly");

	std::println("Main error sanitization tests: {} failure(s).", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

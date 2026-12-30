#include "pdvzip.h"
#include "scoped_thread.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <system_error>
#include <utility>

bool hasFileExtension(std::string_view path, std::initializer_list<std::string_view> exts) {
	const std::string_view ext = pathExtension(path);
	return std::ranges::any_of(exts, [ext](std::string_view e) { return equalsIgnoreAsciiCase(ext, e); });
}

namespace {

constexpr const char* OUTPUT_CREATE_ERROR = "Write File Error: Unable to create output file";

[[nodiscard]] std::string errnoText(int err) { return std::error_code(err, std::generic_category()).message(); }

[[noreturn]] void throwErrnoError(std::string_view message, int err) {
	failText(message, ": ", errnoText(err));
}

template <std::size_t N>
class StackText {
public:
	void append(std::string_view s) noexcept {
		const std::size_t n = std::min(s.size(), N - len_);
		if (n != 0) {
			std::memcpy(buf_.data() + len_, s.data(), n);
			len_ += n;
		}
	}
	template <typename T>
	void appendInt(T v) noexcept {
		const auto res = std::to_chars(buf_.data() + len_, buf_.data() + N, v);
		if (res.ec == std::errc{}) len_ = static_cast<std::size_t>(res.ptr - buf_.data());
	}
	[[nodiscard]] std::string_view view() const noexcept { return {buf_.data(), len_}; }

private:
	std::array<char, N> buf_{};
	std::size_t len_{0};
};

void writePermWarning(std::string_view filename) noexcept {
	StackText<192> warn;
	warn.append("\nWarning: Could not set executable permissions for ");
	warn.append(filename);
	warn.append(".\nYou may need to do this manually with: chmod u+rx \"");
	warn.append(filename);
	warn.append("\"\n");
	writeStderr(warn.view());
}

void writeDirSyncWarning(std::string_view filename, int err) noexcept {
	StackText<256> warn;
	warn.append("\nWarning: Could not sync output directory for ");
	warn.append(filename);
	warn.append(" (");
	try {
		warn.append(errnoText(err));
	} catch (...) {
		warn.append("errno ");
		warn.appendInt(err);
	}
	warn.append(").\n");
	writeStderr(warn.view());
}

[[noreturn]] void failAfterPublish(
	std::string_view prefix, std::string_view filename, std::string_view detail, int err) {
	try {
		failText(prefix, filename, detail, errnoText(err));
	} catch (const std::bad_alloc&) {
		StackText<256> fallback;
		fallback.append("\n");
		fallback.append(prefix);
		fallback.append(filename);
		fallback.append(detail);
		fallback.append("errno ");
		fallback.appendInt(err);
		fallback.append("\n");
		writeStderr(fallback.view());
		throw;
	}
}

template <typename Fn>
auto retryEintr(Fn&& fn) noexcept {
	decltype(fn()) rc;
	do { rc = fn(); } while (rc < 0 && errno == EINTR);
	return rc;
}

struct ScopedFd {
	int fd{-1};
	explicit ScopedFd(int f) noexcept : fd(f) {}
	~ScopedFd() { if (fd >= 0) ::close(fd); }
	ScopedFd(const ScopedFd&) = delete;
	ScopedFd& operator=(const ScopedFd&) = delete;
	ScopedFd(ScopedFd&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
	[[nodiscard]] int get() const noexcept { return fd; }
	[[nodiscard]] int release() noexcept { return std::exchange(fd, -1); }
};

[[nodiscard]] ScopedFd openFileForReadOrThrow(const std::string& path) {
	int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	ScopedFd handle(retryEintr([&] { return ::open(path.c_str(), flags); }));
	if (handle.get() < 0) {
		failText("Failed to open file: ", sanitizeForDisplay(path), " (", errnoText(errno), ")");
	}
	return handle;
}

[[nodiscard]] std::size_t fdFileSizeChecked(int fd, std::string_view path) {
	struct stat st{};
	if (::fstat(fd, &st) != 0) failText("Error: Failed to stat \"", sanitizeForDisplay(path), "\": ", errnoText(errno));
	if (!S_ISREG(st.st_mode)) failText("Error: File \"", sanitizeForDisplay(path), "\" not found or not a regular file.");
	if (st.st_size < 0) failText("Error: Negative file size reported for \"", sanitizeForDisplay(path), "\".");
	const auto raw = static_cast<std::uintmax_t>(st.st_size);
	if (raw > std::numeric_limits<std::size_t>::max()) fail("Error: File is too large to process on this platform.");
	const auto file_size = static_cast<std::size_t>(raw);
	if (!file_size) fail("Error: File is empty.");
	return file_size;
}

void validateInputFilename(std::string_view path) {
	const std::string_view name = pathBasename(path);
	if (name.empty()) failText("Invalid Input Error: Path does not name a file: \"", sanitizeForDisplay(path), "\".");
	if (std::ranges::any_of(name, [](unsigned char c) static noexcept { return isAsciiControl(c); })) {
		fail("Invalid Input Error: Filename contains unsupported control characters.");
	}
}

ssize_t readAt(int fd, std::string_view path, Byte* data, std::size_t size, std::size_t offset) {
	const ssize_t rc = retryEintr([&] { return ::pread(fd, data, size, static_cast<off_t>(offset)); });
	if (rc < 0) failText("Failed to read file: ", sanitizeForDisplay(path), " (", errnoText(errno), ")");
	return rc;
}

void readRawSliceWithPread(int fd, std::string_view path, std::span<Byte> dst, std::size_t file_offset) {
	std::size_t total = 0;
	while (total < dst.size()) {
		const std::size_t chunk = std::min<std::size_t>(
			dst.size() - total, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
		const ssize_t rc = readAt(fd, path, dst.data() + total, chunk, file_offset + total);
		if (rc == 0) fail("Failed to read full file: partial read");
		total += static_cast<std::size_t>(rc);
	}
}

void checkNoTrailingBytes(int fd, std::string_view path, std::size_t expected_size) {
	Byte extra{};
	if (readAt(fd, path, &extra, 1, expected_size) > 0) {
		failText("Failed to read full file: \"", sanitizeForDisplay(path), "\" grew while being read.");
	}
}

void readRawIntoSpanParallel(int fd, std::string_view path, std::span<Byte> dst) {
	constexpr std::size_t PARALLEL_READ_THRESHOLD = 16 * 1024 * 1024;
	if (dst.size() < PARALLEL_READ_THRESHOLD) {
		readRawSliceWithPread(fd, path, dst, 0);
	} else {
		std::mutex mtx;
		std::exception_ptr failure;
		forEachSlice(dst.size(), [&](std::size_t, std::size_t off, std::size_t len) {
			try {
				readRawSliceWithPread(fd, path, dst.subspan(off, len), off);
			} catch (...) {
				const std::scoped_lock lock(mtx);
				if (!failure) failure = std::current_exception();
			}
		});
		if (failure) std::rethrow_exception(failure);
	}
	checkNoTrailingBytes(fd, path, dst.size());
}

[[nodiscard]] std::uint32_t randomOutputNumber() {
	constexpr std::uint64_t RANGE = 90000;
	constexpr std::uint64_t LIMIT = (std::numeric_limits<std::uint64_t>::max() / RANGE) * RANGE;
	for (;;) {
		const std::uint64_t v = randomUint64();
		if (v < LIMIT) return static_cast<std::uint32_t>(10000 + (v % RANGE));
	}
}

[[nodiscard]] mode_t currentProcessUmask() noexcept {
	const mode_t mask = ::umask(0077);
	(void)::umask(mask);
	return mask;
}

[[nodiscard]] bool sameRegularInode(const char* path, const struct stat& expected) noexcept {
	struct stat st{};
	return ::lstat(path, &st) == 0 && S_ISREG(st.st_mode)
		&& st.st_dev == expected.st_dev && st.st_ino == expected.st_ino;
}

class StagedOutput {
public:
	StagedOutput() {
		fd_ = retryEintr([] { return ::open(".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600); });
		if (fd_ >= 0) return;
		if (errno != EOPNOTSUPP && errno != EISDIR && errno != ENOSYS && errno != EINVAL) {
			throwErrnoError(OUTPUT_CREATE_ERROR, errno);
		}
		for (std::size_t i = 0; i < 1024; ++i) {
			std::string cand = concatText(".pdvzip_tmp_", toHex(randomUint64(), 16));
			fd_ = retryEintr([&] {
				return ::open(cand.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
			});
			if (fd_ >= 0) {
				staged_path_ = std::move(cand);
				if (::fstat(fd_, &staged_stat_) != 0) {
					const int err = errno;
					::close(std::exchange(fd_, -1));
					(void)::unlink(staged_path_.c_str());
					staged_path_.clear();
					throwErrnoError(OUTPUT_CREATE_ERROR, err);
				}
				return;
			}
			if (errno != EEXIST) throwErrnoError(OUTPUT_CREATE_ERROR, errno);
		}
		fail("Write File Error: Unable to create a unique temporary output file.");
	}

	~StagedOutput() {
		if (fd_ >= 0) ::close(fd_);
		if (!staged_path_.empty() && sameRegularInode(staged_path_.c_str(), staged_stat_)) {
			(void)::unlink(staged_path_.c_str());
		}
	}

	StagedOutput(const StagedOutput&) = delete;
	StagedOutput& operator=(const StagedOutput&) = delete;
	[[nodiscard]] int fd() const noexcept { return fd_; }

	[[nodiscard]] bool publish(const std::string& name) {
		int rc;
		if (staged_path_.empty()) {
			const std::string proc = concatText("/proc/self/fd/", fd_);
			rc = ::linkat(AT_FDCWD, proc.c_str(), AT_FDCWD, name.c_str(), AT_SYMLINK_FOLLOW);
			if (rc != 0 && errno == ENOENT) rc = ::linkat(fd_, "", AT_FDCWD, name.c_str(), AT_EMPTY_PATH);
		} else {
			if (!sameRegularInode(staged_path_.c_str(), staged_stat_)) {
				fail("Write File Error: Staged temporary output file was replaced before publication.");
			}
			rc = ::renameat2(AT_FDCWD, staged_path_.c_str(), AT_FDCWD, name.c_str(), RENAME_NOREPLACE);
			if (rc == 0) {
				staged_path_.clear();
			} else if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) {
				rc = ::link(staged_path_.c_str(), name.c_str());
				if (rc == 0 && sameRegularInode(staged_path_.c_str(), staged_stat_)
					&& ::unlink(staged_path_.c_str()) == 0) {
					staged_path_.clear();
				}
			}
		}
		if (rc == 0) return true;
		if (errno == EEXIST) return false;
		throwErrnoError("Write File Error: Failed to publish output file", errno);
	}

	[[nodiscard]] int close() noexcept {
		const int closing = std::exchange(fd_, -1);
		return closing >= 0 ? ::close(closing) : 0;
	}

private:
	int fd_{-1};
	std::string staged_path_{};
	struct stat staged_stat_{};
};

void writeAllParts(int fd, std::span<const std::span<const Byte>> parts) {
	for (std::span<const Byte> part : parts) {
		while (!part.empty()) {
			const std::size_t chunk = std::min<std::size_t>(
				part.size(), static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
			const ssize_t n = retryEintr([&] { return ::write(fd, part.data(), chunk); });
			if (n <= 0) throwErrnoError("Write File Error: Failed while writing output file", n < 0 ? errno : EIO);
			part = part.subspan(static_cast<std::size_t>(n));
		}
	}
}

} // anonymous namespace

OpenedArchiveFile::OpenedArchiveFile(int fd, std::string path, std::size_t file_size) noexcept
	: fd_(fd), path_(std::move(path)), file_size_(file_size) {}

OpenedArchiveFile::~OpenedArchiveFile() { if (fd_ >= 0) ::close(fd_); }

OpenedArchiveFile OpenedArchiveFile::open(const std::string& path) {
	validateInputFilename(path);
	ScopedFd handle = openFileForReadOrThrow(path);
	const std::size_t file_size = fdFileSizeChecked(handle.get(), path);
	if (!hasFileExtension(path, {".zip", ".jar"})) {
		fail("Archive File Error: Invalid file extension. Only expecting \".zip\" or \".jar\".");
	}
	if (file_size < 30) fail("Archive File Error: Invalid file size.");
	if (file_size > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
		fail("Archive File Error: File exceeds maximum size limit.");
	}
	std::string owned_path(path);
	return OpenedArchiveFile(handle.release(), std::move(owned_path), file_size);
}

ByteBuffer OpenedArchiveFile::readWrapped() && {
	const ScopedFd handle(std::exchange(fd_, -1));
	if (handle.get() < 0) fail("Internal Error: Attempted to read from a closed archive handle.");
	const std::size_t buf_size = checkedAdd(
		file_size_, CHUNK_FIELDS_COMBINED_LENGTH, "Archive File Error: Wrapped archive size overflow.");
	ByteBuffer buffer(buf_size);
#ifdef MADV_HUGEPAGE
	if (buf_size >= 4 * 1024 * 1024) {
		if (const long ps = ::sysconf(_SC_PAGESIZE); ps > 0) {
			const auto page = static_cast<std::uintptr_t>(ps);
			const auto rem = reinterpret_cast<std::uintptr_t>(buffer.data()) % page;
			const std::size_t off = rem == 0 ? 0 : static_cast<std::size_t>(page - rem);
			if (off < buf_size) (void)::madvise(buffer.data() + off, buf_size - off, MADV_HUGEPAGE);
		}
	}
#endif
	if (file_size_ >= 1024 * 1024 && file_size_ <= static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
		(void)::posix_fadvise(handle.get(), 0, static_cast<off_t>(file_size_), POSIX_FADV_SEQUENTIAL);
	}
	std::fill_n(buffer.data(), ZIP_WRAP_PREFIX_SIZE, Byte{0});
	std::fill_n(buffer.data() + buf_size - ZIP_WRAP_TRAILER_SIZE, ZIP_WRAP_TRAILER_SIZE, Byte{0});

	readRawIntoSpanParallel(handle.get(), path_, std::span<Byte>(buffer).subspan(ZIP_WRAP_PREFIX_SIZE, file_size_));
	if (!hasLe32Signature(buffer, 8, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
		fail("Archive File Error: Signature check failure. Not a valid archive file.");
	}
	return buffer;
}

vBytes readCoverImage(const std::string& path) {
	validateInputFilename(path);
	const ScopedFd handle = openFileForReadOrThrow(path);
	const std::size_t file_size = fdFileSizeChecked(handle.get(), path);
	if (!hasFileExtension(path, {".png"})) {
		fail("Image File Error: Invalid image extension. Only expecting \".png\".");
	}
	if (file_size < 67) fail("Image File Error: Cover image too small. Not a valid PNG.");
	if (file_size > 4 * 1024 * 1024) fail("Image File Error: Cover image exceeds the 4MB size limit.");

	vBytes vec(file_size);
	readRawSliceWithPread(handle.get(), path, vec, 0);
	checkNoTrailingBytes(handle.get(), path, vec.size());
	return vec;
}

void writePolyglotFile(std::span<const std::span<const Byte>> parts, bool is_zip_file) {
	std::size_t output_size = 0;
	for (const auto part : parts) {
		output_size = checkedAdd(output_size, part.size(), "Write File Error: Output exceeds maximum writable size.");
	}
	if (output_size > static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
		fail("Write File Error: Output exceeds maximum writable size.");
	}

	StagedOutput output;
	if (output_size >= 1024 * 1024) (void)::fallocate(output.fd(), 0, 0, static_cast<off_t>(output_size));
	writeAllParts(output.fd(), parts);

	const mode_t perms = static_cast<mode_t>(0700U | (0055U & ~static_cast<unsigned>(currentProcessUmask())));
	const int perm_rc = retryEintr([&] { return ::fchmod(output.fd(), perms); });
	const std::error_code perm_err(perm_rc < 0 ? errno : 0, std::generic_category());

	if (retryEintr([&] { return ::fsync(output.fd()); }) < 0) {
		throwErrnoError("Write File Error: Failed while syncing output file", errno);
	}

	const std::string_view prefix = is_zip_file ? "pzip_" : "pjar_";
	std::string filename;
	for (std::size_t i = 0; i < 256 && filename.empty(); ++i) {
		std::string cand = concatText(prefix, randomOutputNumber(), ".png");
		if (output.publish(cand)) filename = std::move(cand);
	}
	if (filename.empty()) fail("Write File Error: Unable to create a unique output file.");

	struct stat published{};
	const bool have_id = ::fstat(output.fd(), &published) == 0;
	if (output.close() != 0) {
		const int err = errno;
		if (have_id && sameRegularInode(filename.c_str(), published)) (void)::unlink(filename.c_str());
		throwErrnoError("Write File Error: Failed while finalizing output file", err);
	}
	int dir_sync_errno = 0;
	bool dir_sync_unsupported = false;
	if (const ScopedFd dir_fd(retryEintr([] { return ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); }));
		dir_fd.get() >= 0) {
		if (retryEintr([&] { return ::fsync(dir_fd.get()); }) < 0) {
			dir_sync_errno = errno;
			dir_sync_unsupported =
				dir_sync_errno == EINVAL || dir_sync_errno == EROFS || dir_sync_errno == EOPNOTSUPP;
		}
	} else {
		dir_sync_errno = errno;
		dir_sync_unsupported = dir_sync_errno == EACCES || dir_sync_errno == EPERM;
	}

	if (dir_sync_errno != 0 && !dir_sync_unsupported) {
		if (perm_err) writePermWarning(filename);
		failAfterPublish(
			"Write File Error: Created ", filename, ", but failed to sync output directory: ", dir_sync_errno);
	}

	StackText<160> msg;
	msg.append("\nCreated ");
	msg.append(is_zip_file ? "PNG-ZIP" : "PNG-JAR");
	msg.append(" polyglot image file: ");
	msg.append(filename);
	msg.append(" (");
	msg.appendInt(output_size);
	msg.append(" bytes).\n\nComplete!\n\n");
	writeStdout(msg.view());

	if (dir_sync_errno != 0) writeDirSyncWarning(filename, dir_sync_errno);
	if (perm_err) writePermWarning(filename);
	if (const auto err = flushStdout()) {
		failAfterPublish(
			"Output Error: Created ", filename, ", but could not write to standard output: ", err.value());
	}
}

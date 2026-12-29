#include "pdvzip.h"
#include "scoped_thread.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

bool hasFileExtension(std::string_view path, std::initializer_list<std::string_view> exts) {
	const std::string_view extension = pathExtension(path);
	return std::ranges::any_of(exts, [extension](std::string_view ext) {
		return equalsIgnoreAsciiCase(extension, ext);
	});
}

namespace {

struct ScopedFd {
	int fd{-1};

	explicit ScopedFd(int file_descriptor) noexcept : fd(file_descriptor) {}
	~ScopedFd() {
		if (fd >= 0) {
			::close(fd);
		}
	}

	ScopedFd(const ScopedFd&) = delete;
	ScopedFd& operator=(const ScopedFd&) = delete;

	ScopedFd(ScopedFd&& other) noexcept : fd(other.fd) {
		other.fd = -1;
	}

	[[nodiscard]] int get() const noexcept { return fd; }
	[[nodiscard]] int release() noexcept { return std::exchange(fd, -1); }
};

[[nodiscard]] ScopedFd openFileForReadOrThrow(const std::string& path) {
	// Let fstat reject FIFOs without waiting for a writer. On Linux,
	// O_NONBLOCK leaves regular-file reads unchanged.
	int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	int raw_fd;
	do {
		raw_fd = ::open(path.c_str(), flags);
	} while (raw_fd < 0 && errno == EINTR);
	ScopedFd handle(raw_fd);
	if (handle.get() < 0) {
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText(
			"Failed to open file: ", sanitizeForDisplay(path), " (", ec.message(), ")"));
	}
	return handle;
}

[[nodiscard]] std::size_t fdFileSizeChecked(int fd, std::string_view path) {
	struct stat st{};
	if (::fstat(fd, &st) != 0) {
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText(
			"Error: Failed to stat \"", sanitizeForDisplay(path), "\": ", ec.message()));
	}
	if (!S_ISREG(st.st_mode)) {
		throw std::runtime_error(concatText(
			"Error: File \"", sanitizeForDisplay(path), "\" not found or not a regular file."));
	}
	if (st.st_size < 0) {
		throw std::runtime_error(concatText(
			"Error: Negative file size reported for \"", sanitizeForDisplay(path), "\"."));
	}

	const auto raw_file_size = static_cast<std::uintmax_t>(st.st_size);
	if (raw_file_size > std::numeric_limits<std::size_t>::max()) {
		throw std::runtime_error("Error: File is too large to process on this platform.");
	}
	const std::size_t file_size = static_cast<std::size_t>(raw_file_size);
	if (!file_size) {
		throw std::runtime_error("Error: File is empty.");
	}
	return file_size;
}

void validateInputFilename(std::string_view path) {
	const std::string_view filename = pathBasename(path);
	if (filename.empty()) {
		throw std::runtime_error(concatText(
			"Invalid Input Error: Path does not name a file: \"", sanitizeForDisplay(path), "\"."));
	}
	if (std::ranges::any_of(filename, [](unsigned char c) static {
		return isAsciiControl(c);
	})) {
		throw std::runtime_error("Invalid Input Error: Filename contains unsupported control characters.");
	}
}

void validateCoverImageConstraints(std::string_view path, std::size_t file_size) {
	// Theoretical 1x1 PNG minimum; full structural, chunk, and dimension checks
	// run in optimizeImage().
	constexpr std::size_t MIN_PNG_SIZE         = 67;
	constexpr std::size_t MAX_COVER_IMAGE_SIZE = 4 * 1024 * 1024;

	if (!hasFileExtension(path, {".png"})) {
		throw std::runtime_error("Image File Error: Invalid image extension. Only expecting \".png\".");
	}
	if (file_size < MIN_PNG_SIZE) {
		throw std::runtime_error("Image File Error: Cover image too small. Not a valid PNG.");
	}
	if (file_size > MAX_COVER_IMAGE_SIZE) {
		throw std::runtime_error("Image File Error: Cover image exceeds the 4MB size limit.");
	}
}

void validateArchiveConstraints(std::string_view path, std::size_t file_size) {
	// PNG chunk lengths are 31-bit per the PNG specification. Keep the ZIP
	// payload within the range this program can emit as the final IDAT chunk.
	constexpr std::size_t MAX_ARCHIVE_SIZE = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());

	if (!hasFileExtension(path, {".zip", ".jar"})) {
		throw std::runtime_error("Archive File Error: Invalid file extension. Only expecting \".zip\" or \".jar\".");
	}
	if (file_size < 30) {
		throw std::runtime_error("Archive File Error: Invalid file size.");
	}
	if (file_size > MAX_ARCHIVE_SIZE) {
		throw std::runtime_error("Archive File Error: File exceeds maximum size limit.");
	}
}

ssize_t readAt(int fd, std::string_view path, Byte* data, std::size_t size, std::size_t offset) {
	for (;;) {
		const ssize_t rc = ::pread(fd, data, size, static_cast<off_t>(offset));
		if (rc >= 0) return rc;
		if (errno == EINTR) continue;
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText(
			"Failed to read file: ", sanitizeForDisplay(path), " (", ec.message(), ")"));
	}
}

void readRawSliceWithPread(int fd, std::string_view path, std::span<Byte> destination, std::size_t file_offset) {
	std::size_t total_read = 0;
	while (total_read < destination.size()) {
		const std::size_t remaining = destination.size() - total_read;
		const std::size_t chunk = std::min<std::size_t>(
			remaining,
			static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
		const ssize_t rc = readAt(fd, path, destination.data() + total_read, chunk, file_offset + total_read);
		if (rc == 0) {
			throw std::runtime_error("Failed to read full file: partial read");
		}
		total_read += static_cast<std::size_t>(rc);
	}
}

// Verify the open regular-file inode did not grow beyond the fstat size.
void checkNoTrailingBytes(int fd, std::string_view path, std::size_t expected_size) {
	Byte extra{};
	if (readAt(fd, path, &extra, 1, expected_size) > 0) {
		throw std::runtime_error(concatText(
			"Failed to read full file: \"", sanitizeForDisplay(path), "\" grew while being read."));
	}
}

void readRawIntoSpan(int fd, std::string_view path, std::span<Byte> destination) {
	readRawSliceWithPread(fd, path, destination, 0);
	checkNoTrailingBytes(fd, path, destination.size());
}

void readRawIntoSpanParallel(int fd, std::string_view path, std::span<Byte> destination) {
	constexpr std::size_t PARALLEL_READ_THRESHOLD = 16 * 1024 * 1024;
	if (destination.size() < PARALLEL_READ_THRESHOLD) {
		readRawIntoSpan(fd, path, destination);
		return;
	}

	std::mutex failure_mutex;
	std::exception_ptr failure;
	forEachSlice(destination.size(), [&](std::size_t, std::size_t offset, std::size_t length) {
		try {
			readRawSliceWithPread(fd, path, destination.subspan(offset, length), offset);
		} catch (...) {
			const std::scoped_lock lock(failure_mutex);
			if (!failure) {
				failure = std::current_exception();
			}
		}
	});
	if (failure) {
		std::rethrow_exception(failure);
	}

	checkNoTrailingBytes(fd, path, destination.size());
}

void validateWrappedArchiveSignature(std::span<const Byte> data) {
	if (!hasLe32Signature(data, 8, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
		throw std::runtime_error("Archive File Error: Signature check failure. Not a valid archive file.");
	}
}

} // anonymous namespace

OpenedArchiveFile::OpenedArchiveFile(int fd, std::string path, std::size_t file_size) noexcept
	: fd_(fd), path_(std::move(path)), file_size_(file_size) {}

OpenedArchiveFile::~OpenedArchiveFile() {
	if (fd_ >= 0) {
		::close(fd_);
	}
}

OpenedArchiveFile OpenedArchiveFile::open(const std::string& path) {
	validateInputFilename(path);

	// Open the file first, then validate via fstat on the resulting fd so the
	// later read uses the exact same inode without a TOCTOU window.
	ScopedFd handle = openFileForReadOrThrow(path);
	const std::size_t file_size = fdFileSizeChecked(handle.get(), path);
	validateArchiveConstraints(path, file_size);
	// Finish the potentially throwing copy while the descriptor is still owned.
	std::string owned_path(path);
	return OpenedArchiveFile(handle.release(), std::move(owned_path), file_size);
}

ByteBuffer OpenedArchiveFile::readWrapped() && {
	const ScopedFd handle(std::exchange(fd_, -1));
	if (handle.get() < 0) {
		throw std::runtime_error("Internal Error: Attempted to read from a closed archive handle.");
	}

	const std::size_t buffer_size = checkedAdd(
		file_size_,
		CHUNK_FIELDS_COMBINED_LENGTH,
		"Archive File Error: Wrapped archive size overflow.");
	// Allocate without upfront zero-fill: the kernel fills the archive bytes.
	// embedChunks writes the IDAT header and CRC around them; until then they
	// are zero.
	ByteBuffer buffer(buffer_size);
#ifdef MADV_HUGEPAGE
	if (buffer_size >= 4 * 1024 * 1024) {
		const long page_size_raw = ::sysconf(_SC_PAGESIZE);
		if (page_size_raw > 0) {
			const auto page_size = static_cast<std::uintptr_t>(page_size_raw);
			const auto base = reinterpret_cast<std::uintptr_t>(buffer.data());
			const auto rem = base % page_size;
			const std::size_t align_offset = rem == 0 ? 0 : static_cast<std::size_t>(page_size - rem);
			if (align_offset < buffer_size) {
				(void)::madvise(buffer.data() + align_offset, buffer_size - align_offset, MADV_HUGEPAGE);
			}
		}
	}
#endif
	if (file_size_ >= 1024 * 1024
		&& file_size_ <= static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
		(void)::posix_fadvise(handle.get(), 0, static_cast<off_t>(file_size_), POSIX_FADV_SEQUENTIAL);
	}
	std::fill_n(buffer.data(), ZIP_WRAP_PREFIX_SIZE, Byte{0});
	std::fill_n(buffer.data() + buffer_size - ZIP_WRAP_TRAILER_SIZE, ZIP_WRAP_TRAILER_SIZE, Byte{0});

	readRawIntoSpanParallel(handle.get(), path_, std::span<Byte>(buffer).subspan(ZIP_WRAP_PREFIX_SIZE, file_size_));
	validateWrappedArchiveSignature(buffer);
	return buffer;
}

vBytes readCoverImage(const std::string& path) {
	validateInputFilename(path);

	// Open the file first, then validate via fstat on the resulting fd. This
	// avoids a TOCTOU race where a stat-then-open pair could observe a
	// different file than the one ultimately read.
	const ScopedFd handle = openFileForReadOrThrow(path);
	const std::size_t file_size = fdFileSizeChecked(handle.get(), path);
	validateCoverImageConstraints(path, file_size);

	vBytes vec(file_size);
	readRawIntoSpan(handle.get(), path, vec);
	return vec;
}

namespace {

constexpr const char* OUTPUT_CREATE_ERROR = "Write File Error: Unable to create output file";

[[noreturn]] void throwErrnoError(std::string_view message, int error_number) {
	const std::error_code ec(error_number, std::generic_category());
	throw std::runtime_error(concatText(message, ": ", ec.message()));
}

[[nodiscard]] std::uint32_t randomOutputNumber() {
	constexpr std::uint64_t RANGE = 90000;
	constexpr std::uint64_t LIMIT = (std::numeric_limits<std::uint64_t>::max() / RANGE) * RANGE;
	for (;;) {
		const std::uint64_t value = randomUint64();
		if (value < LIMIT) {
			return static_cast<std::uint32_t>(10000 + (value % RANGE));
		}
	}
}

// umask() can only read the mask by setting it. That is safe here: the archive
// verification threads have been joined, and nothing is created in between.
[[nodiscard]] mode_t currentProcessUmask() noexcept {
	const mode_t mask = ::umask(0077);
	(void)::umask(mask);
	return mask;
}

[[nodiscard]] constexpr mode_t outputModeForUmask(mode_t mask) noexcept {
	return static_cast<mode_t>(0700U | (0055U & ~static_cast<unsigned>(mask)));
}

// The finished image is staged where no other process can see it under its
// final name, then given that name in one step that never replaces an existing
// entry. Where the filesystem supports O_TMPFILE the staged file has no name at
// all. An interrupted or killed run leaves nothing behind. Otherwise it uses a
// hidden ".pdvzip_tmp_<hex>" name, removed on every path that unwinds; there,
// Ctrl-C, SIGKILL, a crash or power loss mid-write can leave that hidden 0600
// file behind. A partial image never appears under the final name.
class StagedOutput {
public:
	StagedOutput() {
		do {
			fd_ = ::open(".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
		} while (fd_ < 0 && errno == EINTR);
		if (fd_ >= 0) {
			return;
		}
		// EOPNOTSUPP: this filesystem has no O_TMPFILE. EISDIR: a pre-3.11
		// kernel that does not know the flag and saw only its O_DIRECTORY bit.
		// ENOSYS/EINVAL: container, FUSE, or seccomp environments refusing O_TMPFILE.
		if (errno != EOPNOTSUPP && errno != EISDIR && errno != ENOSYS && errno != EINVAL) {
			throwErrnoError(OUTPUT_CREATE_ERROR, errno);
		}

		constexpr std::size_t MAX_TEMP_ATTEMPTS = 1024;
		for (std::size_t i = 0; i < MAX_TEMP_ATTEMPTS; ++i) {
			std::string candidate = concatText(".pdvzip_tmp_", toHex(randomUint64(), 16));
			do {
				fd_ = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
			} while (fd_ < 0 && errno == EINTR);
			if (fd_ >= 0) {
				staged_path_ = std::move(candidate);
				if (::fstat(fd_, &staged_stat_) != 0) {
					const int saved_errno = errno;
					::close(std::exchange(fd_, -1));
					(void)::unlink(staged_path_.c_str());
					staged_path_.clear();
					throwErrnoError(OUTPUT_CREATE_ERROR, saved_errno);
				}
				return;
			}
			if (errno != EEXIST) {
				throwErrnoError(OUTPUT_CREATE_ERROR, errno);
			}
		}
		throw std::runtime_error("Write File Error: Unable to create a unique temporary output file.");
	}

	~StagedOutput() {
		if (fd_ >= 0) {
			::close(fd_);
		}
		if (!staged_path_.empty() && stagedPathMatchesFd()) {
			(void)::unlink(staged_path_.c_str());
		}
	}

	StagedOutput(const StagedOutput&) = delete;
	StagedOutput& operator=(const StagedOutput&) = delete;

	[[nodiscard]] int fd() const noexcept { return fd_; }

	// Give the staged file `name` without ever replacing an existing entry.
	// Returns false when `name` is taken, so the caller can try another.
	[[nodiscard]] bool publish(const std::string& name) {
		int rc;
		if (staged_path_.empty()) {
			// The supported way to name an O_TMPFILE inode. link() never replaces
			// an entry. The /proc route needs no privilege; AT_EMPTY_PATH covers
			// a system without /proc mounted.
			const std::string proc_path = concatText("/proc/self/fd/", fd_);
			rc = ::linkat(AT_FDCWD, proc_path.c_str(), AT_FDCWD, name.c_str(), AT_SYMLINK_FOLLOW);
			if (rc != 0 && errno == ENOENT) {
				rc = ::linkat(fd_, "", AT_FDCWD, name.c_str(), AT_EMPTY_PATH);
			}
		} else {
			if (!stagedPathMatchesFd()) {
				throw std::runtime_error(
					"Write File Error: Staged temporary output file was replaced before publication.");
			}
			rc = ::renameat2(AT_FDCWD, staged_path_.c_str(), AT_FDCWD, name.c_str(), RENAME_NOREPLACE);
			if (rc == 0) {
				staged_path_.clear();
			} else if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) {
				// No RENAME_NOREPLACE here: link() is the other no-replace primitive.
				rc = ::link(staged_path_.c_str(), name.c_str());
				if (rc == 0 && stagedPathMatchesFd() && ::unlink(staged_path_.c_str()) == 0) {
					staged_path_.clear();
				}
			}
		}
		if (rc == 0) {
			return true;
		}
		if (errno == EEXIST) {
			return false;
		}
		throwErrnoError("Write File Error: Failed to publish output file", errno);
	}

	// Linux releases the descriptor even when close reports an error, so it is
	// never retried and the destructor will not close a reused number.
	[[nodiscard]] int close() noexcept {
		const int closing_fd = std::exchange(fd_, -1);
		return closing_fd >= 0 ? ::close(closing_fd) : 0;
	}

private:
	[[nodiscard]] bool stagedPathMatchesFd() const noexcept {
		struct stat st{};
		return ::lstat(staged_path_.c_str(), &st) == 0
			&& S_ISREG(st.st_mode)
			&& st.st_dev == staged_stat_.st_dev
			&& st.st_ino == staged_stat_.st_ino;
	}

	int fd_{-1};
	std::string staged_path_{}; // empty for an unnamed O_TMPFILE file
	struct stat staged_stat_{};
};

void writeAllParts(int fd, std::span<const std::span<const Byte>> parts) {
	for (std::span<const Byte> part : parts) {
		while (!part.empty()) {
			const std::size_t chunk = std::min<std::size_t>(
				part.size(),
				static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
			const ssize_t written = ::write(fd, part.data(), chunk);
			if (written < 0 && errno == EINTR) {
				continue;
			}
			if (written <= 0) {
				throwErrnoError("Write File Error: Failed while writing output file", written < 0 ? errno : EIO);
			}
			part = part.subspan(static_cast<std::size_t>(written));
		}
	}
}

void syncCurrentDirectoryNoThrow() noexcept {
	int dir_fd;
	do {
		dir_fd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	} while (dir_fd < 0 && errno == EINTR);
	if (dir_fd >= 0) {
		(void)::fsync(dir_fd);
		(void)::close(dir_fd);
	}
}

} // anonymous namespace

void writePolyglotFile(std::span<const std::span<const Byte>> parts, bool is_zip_file) {
	std::size_t output_size = 0;
	for (const std::span<const Byte> part : parts) {
		output_size = checkedAdd(output_size, part.size(), "Write File Error: Output exceeds maximum writable size.");
	}
	if (output_size > static_cast<std::size_t>(std::numeric_limits<off_t>::max())) {
		throw std::runtime_error("Write File Error: Output exceeds maximum writable size.");
	}

	StagedOutput output;
	// Best-effort contiguous extent preallocation for large polyglots; ignore
	// unsupported filesystems or errors so writeAllParts() reports real I/O failures.
	if (output_size >= 1024 * 1024) {
		(void)::fallocate(output.fd(), 0, 0, static_cast<off_t>(output_size));
	}
	writeAllParts(output.fd(), parts);

	// Executable for the owner (0700), with group/other rx masked by the
	// process umask (e.g. 0755 under 0022, 0700 under 0077). Apply the mode through
	// the open descriptor for both anonymous and named staging files.
	const mode_t output_permissions = outputModeForUmask(currentProcessUmask());
	int permission_status;
	do {
		permission_status = ::fchmod(output.fd(), output_permissions);
	} while (permission_status < 0 && errno == EINTR);
	const std::error_code permission_error(
		permission_status < 0 ? errno : 0, std::generic_category());

	// Sync both contents and the final permissions before naming the file:
	// publishing is the commit.
	int sync_status;
	do {
		sync_status = ::fsync(output.fd());
	} while (sync_status < 0 && errno == EINTR);
	if (sync_status < 0) {
		throwErrnoError("Write File Error: Failed while syncing output file", errno);
	}

	const std::string_view prefix = is_zip_file ? "pzip_" : "pjar_";
	constexpr std::size_t MAX_NAME_ATTEMPTS = 256;
	std::string filename;
	for (std::size_t i = 0; i < MAX_NAME_ATTEMPTS && filename.empty(); ++i) {
		std::string candidate = concatText(prefix, randomOutputNumber(), ".png");
		if (output.publish(candidate)) {
			filename = std::move(candidate);
		}
	}
	if (filename.empty()) {
		throw std::runtime_error("Write File Error: Unable to create a unique output file.");
	}

	struct stat published_file{};
	const bool have_identity = ::fstat(output.fd(), &published_file) == 0;
	if (output.close() != 0) {
		const int close_errno = errno;
		// Best-effort cleanup of the name just published: skip a path that has
		// already been replaced. This identity check and unlink are not atomic.
		struct stat current_file{};
		if (have_identity && ::lstat(filename.c_str(), &current_file) == 0
			&& current_file.st_dev == published_file.st_dev
			&& current_file.st_ino == published_file.st_ino) {
			(void)::unlink(filename.c_str());
		}
		throwErrnoError("Write File Error: Failed while finalizing output file", close_errno);
	}
	syncCurrentDirectoryNoThrow();

	writeStdout(concatText(
		"\nCreated ", is_zip_file ? "PNG-ZIP" : "PNG-JAR",
		" polyglot image file: ", filename, " (", output_size, " bytes).\n\nComplete!\n\n"));

	if (permission_error) {
		writeStderr(concatText(
			"\nWarning: Could not set executable permissions for ", filename, ".\n"
			"You may need to do this manually with: chmod u+rx \"", filename, "\"\n"));
	}

	// The name is random, so say it on stderr when stdout could not take it.
	if (const std::error_code stdout_error = flushStdout()) {
		throw std::runtime_error(concatText(
			"Output Error: Created ", filename, ", but could not write to standard output: ",
			stdout_error.message()));
	}
}

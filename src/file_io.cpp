#include "pdvzip.h"

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <cctype>
#include <limits>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

[[nodiscard]] bool equalsIgnoreAsciiCase(std::string_view lhs, std::string_view rhs) {
	return std::ranges::equal(lhs, rhs, [](unsigned char a, unsigned char b) static {
		return std::tolower(a) == std::tolower(b);
	});
}

[[nodiscard]] bool hasValidFilename(const fs::path& p) {
	const auto filename = p.filename().string();
	return !filename.empty() && std::ranges::none_of(filename, [](unsigned char c) static {
		return std::iscntrl(c) != 0;
	});
}

} // anonymous namespace

bool hasFileExtension(const fs::path& p, std::initializer_list<std::string_view> exts) {
	const std::string extension = p.extension().string();
	return std::ranges::any_of(exts, [&extension](std::string_view ext) {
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

[[nodiscard]] ScopedFd openFileForReadOrThrow(const fs::path& path) {
	// Let fstat reject FIFOs without waiting for a writer. On Linux,
	// O_NONBLOCK leaves regular-file reads unchanged.
	int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	ScopedFd handle(::open(path.c_str(), flags));
	if (handle.get() < 0) {
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText(
			"Failed to open file: ", sanitizeForDisplay(path.string()), " (", ec.message(), ")"));
	}
	return handle;
}

[[nodiscard]] std::size_t fdFileSizeChecked(int fd, const fs::path& path) {
	struct stat st{};
	if (::fstat(fd, &st) != 0) {
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText(
			"Error: Failed to stat \"", sanitizeForDisplay(path.string()), "\": ", ec.message()));
	}
	if (!S_ISREG(st.st_mode)) {
		throw std::runtime_error(concatText(
			"Error: File \"", sanitizeForDisplay(path.string()), "\" not found or not a regular file."));
	}
	if (st.st_size < 0) {
		throw std::runtime_error(concatText(
			"Error: Negative file size reported for \"", sanitizeForDisplay(path.string()), "\"."));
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

void validateCoverImageConstraints(const fs::path& path, std::size_t file_size) {
	// Application-enforced input floor for accepted cover images (above the
	// theoretical 67-byte 1x1 PNG minimum; accepted covers are at least 68x68).
	constexpr std::size_t MIN_PNG_SIZE         = 87;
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

void validateArchiveConstraints(const fs::path& path, std::size_t file_size) {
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

constexpr auto IDAT_MARKER_BYTES = std::to_array<Byte>({
	0x00, 0x00, 0x00, 0x00, 0x49, 0x44, 0x41, 0x54
});

void readRawIntoSpan(int fd, const fs::path& path, std::span<Byte> destination) {
	std::size_t total_read = 0;
	while (total_read < destination.size()) {
		const std::size_t remaining = destination.size() - total_read;
		const std::size_t chunk = std::min<std::size_t>(
			remaining,
			static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
		const ssize_t rc = ::read(fd, destination.data() + total_read, chunk);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			const std::error_code ec(errno, std::generic_category());
			throw std::runtime_error(concatText(
				"Failed to read file: ", sanitizeForDisplay(path.string()), " (", ec.message(), ")"));
		}
		if (rc == 0) {
			throw std::runtime_error("Failed to read full file: partial read");
		}
		total_read += static_cast<std::size_t>(rc);
	}

	Byte extra{};
	for (;;) {
		const ssize_t rc = ::read(fd, &extra, 1);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			const std::error_code ec(errno, std::generic_category());
			throw std::runtime_error(concatText(
				"Failed to read file: ", sanitizeForDisplay(path.string()), " (", ec.message(), ")"));
		}
		if (rc > 0) {
			throw std::runtime_error(concatText(
				"Failed to read full file: \"", sanitizeForDisplay(path.string()), "\" grew while being read."));
		}
		break;
	}
}

void validateWrappedArchiveSignature(std::span<const Byte> data) {
	if (!hasLe32Signature(data, 8, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
		throw std::runtime_error("Archive File Error: Signature check failure. Not a valid archive file.");
	}
}

} // anonymous namespace

OpenedArchiveFile::OpenedArchiveFile(int fd, fs::path path, std::size_t file_size) noexcept
	: fd_(fd), path_(std::move(path)), file_size_(file_size) {}

OpenedArchiveFile::~OpenedArchiveFile() {
	if (fd_ >= 0) {
		::close(fd_);
	}
}

OpenedArchiveFile OpenedArchiveFile::open(const fs::path& path) {
	if (!hasValidFilename(path)) {
		throw std::runtime_error("Invalid Input Error: Filename contains unsupported control characters.");
	}

	// Open the file first, then validate via fstat on the resulting fd so the
	// later read uses the exact same inode without a TOCTOU window.
	ScopedFd handle = openFileForReadOrThrow(path);
	const std::size_t file_size = fdFileSizeChecked(handle.get(), path);
	validateArchiveConstraints(path, file_size);
	fs::path owned_path(path);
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
	// Allocate without upfront zero-fill: readRawIntoSpan fills [8, 8+file_size_)
	// directly from the kernel, and we initialize only the 8-byte IDAT prefix
	// and 4-byte CRC trailer.
	ByteBuffer buffer(buffer_size);
	std::copy(IDAT_MARKER_BYTES.begin(), IDAT_MARKER_BYTES.end(), buffer.begin());
	std::fill_n(buffer.data() + buffer_size - 4, 4, Byte{0});

	readRawIntoSpan(handle.get(), path_, std::span<Byte>(buffer).subspan(8, file_size_));
	validateWrappedArchiveSignature(buffer);
	return buffer;
}

vBytes readCoverImage(const fs::path& path) {
	if (!hasValidFilename(path)) {
		throw std::runtime_error("Invalid Input Error: Filename contains unsupported control characters.");
	}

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

[[nodiscard]] std::uint64_t randomUint64() {
	std::array<Byte, sizeof(std::uint64_t)> bytes{};
	std::size_t filled = 0;
	bool use_urandom_fallback = false;
	while (filled < bytes.size()) {
		const ssize_t rc = ::getrandom(bytes.data() + filled, bytes.size() - filled, 0);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == ENOSYS || errno == EPERM) {
				use_urandom_fallback = true;
				break;
			}
			throw std::runtime_error("Write File Error: Unable to obtain random bytes.");
		}
		if (rc == 0) {
			throw std::runtime_error("Write File Error: Unable to obtain random bytes.");
		}
		filled += static_cast<std::size_t>(rc);
	}
	if (use_urandom_fallback) {
		const ScopedFd urandom(::open("/dev/urandom", O_RDONLY | O_CLOEXEC));
		if (urandom.get() < 0) {
			throw std::runtime_error("Write File Error: Unable to obtain random bytes.");
		}
		while (filled < bytes.size()) {
			const ssize_t rc = ::read(urandom.get(), bytes.data() + filled, bytes.size() - filled);
			if (rc < 0) {
				if (errno == EINTR) {
					continue;
				}
				throw std::runtime_error("Write File Error: Unable to obtain random bytes.");
			}
			if (rc == 0) {
				throw std::runtime_error("Write File Error: Unable to obtain random bytes.");
			}
			filled += static_cast<std::size_t>(rc);
		}
	}
	std::uint64_t value = 0;
	std::memcpy(&value, bytes.data(), sizeof(value));
	return value;
}

[[nodiscard]] std::uint32_t randomOutputNumber() {
	constexpr std::uint64_t MIN_SUFFIX = 10000;
	constexpr std::uint64_t SPAN = 90000;
	constexpr std::uint64_t LIMIT = (std::numeric_limits<std::uint64_t>::max() / SPAN) * SPAN;
	for (;;) {
		const std::uint64_t sample = randomUint64();
		if (sample < LIMIT) {
			return static_cast<std::uint32_t>(MIN_SUFFIX + (sample % SPAN));
		}
	}
}

[[nodiscard]] std::optional<mode_t> parseProcStatusUmask(std::string_view status_text) noexcept {
	constexpr std::string_view KEY = "Umask:";
	std::size_t pos = 0;
	while (pos < status_text.size()) {
		const std::size_t line_end = status_text.find('\n', pos);
		const std::string_view line = line_end == std::string_view::npos
			? status_text.substr(pos)
			: status_text.substr(pos, line_end - pos);
		if (line.starts_with(KEY)) {
			std::size_t cursor = KEY.size();
			while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) {
				++cursor;
			}
			unsigned value = 0;
			bool saw_digit = false;
			while (cursor < line.size() && line[cursor] >= '0' && line[cursor] <= '7') {
				saw_digit = true;
				value = (value << 3) | static_cast<unsigned>(line[cursor] - '0');
				++cursor;
			}
			if (saw_digit && (cursor == line.size() || line[cursor] == ' '
				|| line[cursor] == '\t' || line[cursor] == '\r')) {
				return static_cast<mode_t>(value & 0777U);
			}
			return std::nullopt;
		}
		if (line_end == std::string_view::npos) {
			break;
		}
		pos = line_end + 1;
	}
	return std::nullopt;
}

[[nodiscard]] mode_t currentProcessUmask() noexcept {
	const ScopedFd status_fd(::open("/proc/self/status", O_RDONLY | O_CLOEXEC));
	if (status_fd.get() < 0) {
		return static_cast<mode_t>(0077U);
	}
	std::array<char, 4096> buffer{};
	std::size_t total = 0;
	while (total < buffer.size()) {
		const ssize_t rc = ::read(status_fd.get(), buffer.data() + total, buffer.size() - total);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			return static_cast<mode_t>(0077U);
		}
		if (rc == 0) {
			break;
		}
		total += static_cast<std::size_t>(rc);
	}
	return parseProcStatusUmask(std::string_view(buffer.data(), total))
		.value_or(static_cast<mode_t>(0077U));
}

[[nodiscard]] constexpr mode_t outputModeForUmask(mode_t mask) noexcept {
	return static_cast<mode_t>(0700U | (0055U & ~static_cast<unsigned>(mask)));
}

// The finished image is staged where no other process can see it under its
// final name, then given that name in one step that never replaces an existing
// entry. Where the filesystem supports O_TMPFILE the staged file has no name at
// all: an interrupted or killed run (pdvzip installs no signal handlers, so
// Ctrl-C included) leaves nothing behind. Otherwise it is written under a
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
			std::string candidate = concatText(".pdvzip_tmp_", hexPadLower<16>(randomUint64()));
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
		if (!published_ && !staged_compromised_ && !staged_path_.empty() && stagedPathMatchesFd()) {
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
				staged_compromised_ = true;
				throw std::runtime_error(
					"Write File Error: Staged temporary output file was replaced before publication.");
			}
			rc = ::renameat2(AT_FDCWD, staged_path_.c_str(), AT_FDCWD, name.c_str(), RENAME_NOREPLACE);
			if (rc != 0 && (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)) {
				// No RENAME_NOREPLACE here: link() is the other no-replace primitive.
				rc = ::link(staged_path_.c_str(), name.c_str());
				if (rc == 0 && stagedPathMatchesFd()) {
					(void)::unlink(staged_path_.c_str());
				}
			}
		}
		if (rc == 0) {
			published_ = true;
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
	bool published_{false};
	bool staged_compromised_{false};
};

void writeAllParts(int fd, std::span<const std::span<const Byte>> parts) {
	constexpr std::size_t MAX_IOV = 8;
	const std::size_t max_single_write = static_cast<std::size_t>(std::numeric_limits<ssize_t>::max());
	std::size_t part_index = 0;
	std::size_t part_offset = 0;

	while (part_index < parts.size()) {
		if (part_offset >= parts[part_index].size()) {
			++part_index;
			part_offset = 0;
			continue;
		}

		std::array<struct iovec, MAX_IOV> iov{};
		int iov_count = 0;
		std::size_t batch_bytes = 0;
		for (std::size_t idx = part_index;
			idx < parts.size() && static_cast<std::size_t>(iov_count) < MAX_IOV;
			++idx) {
			const std::span<const Byte> part = parts[idx];
			const std::size_t offset = (idx == part_index) ? part_offset : 0;
			if (offset >= part.size()) {
				continue;
			}
			const std::size_t allowance = max_single_write - batch_bytes;
			if (allowance == 0) {
				break;
			}
			const std::size_t len = std::min(part.size() - offset, allowance);
			struct iovec& entry = iov[static_cast<std::size_t>(iov_count)];
			entry.iov_base = const_cast<Byte*>(part.data() + offset);
			entry.iov_len = len;
			++iov_count;
			batch_bytes += len;
		}

		if (iov_count == 0) {
			break;
		}

		const ssize_t written = ::writev(fd, iov.data(), iov_count);
		if (written < 0 && errno == EINTR) {
			continue;
		}
		if (written <= 0) {
			throw std::runtime_error("Write File Error: Failed while writing output file.");
		}

		std::size_t advance = static_cast<std::size_t>(written);
		if (advance > batch_bytes) {
			throw std::runtime_error("Write File Error: Failed while writing output file.");
		}
		while (advance > 0 && part_index < parts.size()) {
			const std::size_t remaining = parts[part_index].size() - part_offset;
			if (advance < remaining) {
				part_offset += advance;
				advance = 0;
			} else {
				advance -= remaining;
				++part_index;
				part_offset = 0;
			}
		}
	}
}

void syncCurrentDirectoryNoThrow() noexcept {
	const int dir_fd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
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
	writeAllParts(output.fd(), parts);

	// Executable for the owner (0700), with group/other rx masked by the
	// process umask (e.g. 0755 under 0022, 0700 under 0077). The staged file
	// is reachable only through this descriptor, so nothing else can be
	// substituted for it.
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
		throw std::runtime_error("Write File Error: Failed while syncing output file.");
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
		// Best-effort cleanup of the name just published: skip a path that has
		// already been replaced. This identity check and unlink are not atomic.
		struct stat current_file{};
		if (have_identity && ::lstat(filename.c_str(), &current_file) == 0
			&& current_file.st_dev == published_file.st_dev
			&& current_file.st_ino == published_file.st_ino) {
			(void)::unlink(filename.c_str());
		}
		throw std::runtime_error("Write File Error: Failed while finalizing output file.");
	}
	syncCurrentDirectoryNoThrow();

	writeStdout(concatText(
		"\nCreated ", is_zip_file ? "PNG-ZIP" : "PNG-JAR",
		" polyglot image file: ", filename, " (", output_size, " bytes).\n\nComplete!\n\n"));

	if (permission_error) {
		writeStderr(concatText(
			"\nWarning: Could not set executable permissions for ", filename, ".\n"
			"You may need to do this manually with: chmod +x \"", filename, "\"\n"));
	}
}

#include "binary_utils.h"
#include "text_utils.h"
#include "zip_format.h"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>

std::string toHex(std::uint64_t value, std::size_t min_digits, bool uppercase) {
	const std::string_view digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
	std::string out;
	for (; out.empty() || value != 0 || out.size() < min_digits; value >>= 4) {
		out.insert(out.begin(), digits[value & 0xF]);
	}
	return out;
}

namespace text_detail {

std::string concatArgs(std::span<const TextArg, TEXT_ARG_COUNT> args) {
	std::array<std::array<char, 24>, TEXT_ARG_COUNT> num_bufs{};
	std::array<std::string_view, TEXT_ARG_COUNT> views{};
	std::size_t total = 0;
	constexpr std::size_t count = TEXT_ARG_COUNT;

	for (std::size_t i = 0; i < count; ++i) {
		const TextArg& arg = args[i];
		if (arg.size_or_tag == TextArg::TAG_UNSIGNED) {
			const auto [ptr, ec] = std::to_chars(
				num_bufs[i].data(), num_bufs[i].data() + num_bufs[i].size(), arg.uval);
			views[i] = std::string_view(
				num_bufs[i].data(),
				ec == std::errc{} ? static_cast<std::size_t>(ptr - num_bufs[i].data()) : 0);
		} else if (arg.size_or_tag == TextArg::TAG_SIGNED) {
			const auto [ptr, ec] = std::to_chars(
				num_bufs[i].data(), num_bufs[i].data() + num_bufs[i].size(), arg.sval);
			views[i] = std::string_view(
				num_bufs[i].data(),
				ec == std::errc{} ? static_cast<std::size_t>(ptr - num_bufs[i].data()) : 0);
		} else {
			views[i] = std::string_view(arg.ptr, arg.size_or_tag);
		}
		total += views[i].size();
	}

	std::string out;
	out.reserve(total);
	for (std::size_t i = 0; i < count; ++i) {
		out.append(views[i]);
	}
	return out;
}

} // namespace text_detail

namespace {

int saved_stdout_errno = 0;

[[nodiscard]] bool fillRandomBytes(std::span<Byte> out) noexcept {
	std::size_t filled = 0;
	while (filled < out.size()) {
		const ssize_t rc = ::getrandom(out.data() + filled, out.size() - filled, 0);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			return false;
		}
		if (rc == 0) {
			return false;
		}
		filled += static_cast<std::size_t>(rc);
	}
	return true;
}

} // anonymous namespace

std::string_view pathBasename(std::string_view path) noexcept {
	const std::size_t slash = path.rfind('/');
	return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string_view pathExtension(std::string_view path) noexcept {
	const std::string_view base = pathBasename(path);
	if (base.empty() || base == "."sv || base == ".."sv) {
		return {};
	}
	const std::size_t dot = base.rfind('.');
	if (dot == std::string_view::npos || dot == 0) {
		return {};
	}
	return base.substr(dot);
}

std::uint64_t randomUint64() {
	std::array<Byte, sizeof(std::uint64_t)> bytes{};
	if (!fillRandomBytes(bytes)) {
		const std::error_code ec(errno, std::generic_category());
		throw std::runtime_error(concatText("Error: Failed to read kernel random bytes: ", ec.message()));
	}
	std::uint64_t value = 0;
	std::memcpy(&value, bytes.data(), sizeof(value));
	return value;
}

bool equalsIgnoreAsciiCase(std::string_view lhs, std::string_view rhs) noexcept {
	return std::ranges::equal(lhs, rhs, [](unsigned char a, unsigned char b) static {
		return toLowerAscii(a) == toLowerAscii(b);
	});
}

void writeStdout(std::string_view text) noexcept {
	if (!std::ferror(stdout)) {
		saved_stdout_errno = 0;
	}
	if (text.empty()) {
		return;
	}
	errno = 0;
	const std::size_t written = std::fwrite(text.data(), 1, text.size(), stdout);
	if ((written != text.size() || std::ferror(stdout))
		&& saved_stdout_errno == 0 && errno != 0) {
		saved_stdout_errno = errno;
	}
}

std::error_code flushStdout() noexcept {
	const bool had_error = std::ferror(stdout) != 0;
	errno = 0;
	const int flush_rc = std::fflush(stdout);
	const int flush_errno = errno;
	if (flush_rc == 0 && std::ferror(stdout) == 0) {
		saved_stdout_errno = 0;
		return {};
	}
	// An earlier write may have flushed (e.g. line-buffered stdout or full
	// buffer) and failed, leaving fflush nothing to report.
	if (!had_error && flush_rc != 0 && flush_errno != 0) {
		saved_stdout_errno = flush_errno;
	} else if (saved_stdout_errno == 0 && flush_errno != 0) {
		saved_stdout_errno = flush_errno;
	}
	const int error_number = saved_stdout_errno != 0
		? saved_stdout_errno
		: (flush_errno != 0 ? flush_errno : EIO);
	if (::fcntl(STDOUT_FILENO, F_GETFD) < 0 && errno == EBADF) {
		return {};
	}
	return {error_number, std::generic_category()};
}

void writeStderr(std::string_view text) noexcept {
	if (!text.empty()) {
		(void)std::fwrite(text.data(), 1, text.size(), stderr);
	}
}

std::size_t utf8SequenceLength(std::string_view text, std::size_t i) noexcept {
	if (i >= text.size()) {
		return 0;
	}
	const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
	const unsigned char lead = byte(i);
	std::size_t length = 0;
	unsigned char second_min = 0x80;
	unsigned char second_max = 0xBF;
	if (lead >= 0xC2 && lead <= 0xDF) {
		length = 2;
	} else if (lead >= 0xE0 && lead <= 0xEF) {
		length = 3;
		if (lead == 0xE0) second_min = 0xA0;  // overlong
		if (lead == 0xED) second_max = 0x9F;  // surrogates
	} else if (lead >= 0xF0 && lead <= 0xF4) {
		length = 4;
		if (lead == 0xF0) second_min = 0x90;  // overlong
		if (lead == 0xF4) second_max = 0x8F;  // past U+10FFFF
	} else {
		return 0;
	}
	if (text.size() - i < length || byte(i + 1) < second_min || byte(i + 1) > second_max) {
		return 0;
	}
	for (std::size_t k = 2; k < length; ++k) {
		if (byte(i + k) < 0x80 || byte(i + k) > 0xBF) return 0;
	}
	return length;
}

std::string sanitizeForDisplay(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (std::size_t i = 0; i < text.size();) {
		const auto c = static_cast<unsigned char>(text[i]);
		if (c < 0x80) {
			out.push_back(isAsciiControl(c) ? '?' : text[i]);
			++i;
			continue;
		}
		const std::size_t length = utf8SequenceLength(text, i);
		if (length == 0) {
			out.push_back(c <= 0x9F ? '?' : text[i]);
			++i;
			continue;
		}
		char32_t cp = c & (0x7Fu >> length);
		for (std::size_t k = 1; k < length; ++k) {
			cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
		}
		if ((cp >= 0x80 && cp <= 0x9F) || isTextDirectionControlCodePoint(cp)) {
			out.push_back('?');
		} else {
			out.append(text.substr(i, length));
		}
		i += length;
	}
	return out;
}

std::string sanitizeMessageForDisplay(std::string_view message) {
	std::string out;
	out.reserve(message.size());
	for (std::size_t start = 0;;) {
		const std::size_t end = message.find('\n', start);
		out += sanitizeForDisplay(message.substr(start, end == std::string_view::npos ? end : end - start));
		if (end == std::string_view::npos) break;
		out.push_back('\n');
		start = end + 1;
	}
	return out;
}

bool isLinuxProblemMetacharacter(Byte value) noexcept {
	switch (value) {
		case 0x0A: // LF: bash splits the header line here
		case 0x0D: // CR: refused in case CMD breaks the header line at one
		case 0x1A: // Ctrl-Z: CMD reads it as a line feed in a batch file
		case 0x22: // "
		case 0x23: // #
		case 0x24: // $
		case 0x25: // %: CMD expands %...% across the line before acting on REM
		case 0x26: // &
		case 0x27: // '
		case 0x28: // (
		case 0x29: // )
		case 0x3B: // ;
		case 0x3C: // <
		case 0x3E: // >
		case 0x60: // `
		case 0x7C: // |
			return true;
		default:
			return false;
	}
}

namespace binary_utils_detail {

[[noreturn]] void throwOutOfRange(std::string_view fn_name) {
	throw std::out_of_range(concatText(fn_name, ": index out of bounds"));
}

} // namespace binary_utils_detail

// Big-endian 32-bit fields (PNG chunk lengths, dimensions and CRCs).
void writeBe32(std::span<Byte> data, std::size_t offset, std::size_t value) {
	if (offset > data.size() || data.size() - offset < 4) {
		binary_utils_detail::throwOutOfRange("writeBe32");
	}
	if (value > UINT32_MAX) {
		throw std::out_of_range(concatText("writeBe32: value ", value, " exceeds a 4-byte field"));
	}
	for (std::size_t i = 0; i < 4; ++i) {
		data[offset + i] = static_cast<Byte>(value >> ((3 - i) * 8));
	}
}

uint32_t readBe32(std::span<const Byte> data, std::size_t offset) {
	if (offset > data.size() || data.size() - offset < 4) {
		binary_utils_detail::throwOutOfRange("readBe32");
	}
	uint32_t value = 0;
	for (std::size_t i = 0; i < 4; ++i) {
		value = (value << 8) | data[offset + i];
	}
	return value;
}

std::size_t checkedAdd(std::size_t lhs, std::size_t rhs, std::string_view context) {
	if (lhs > std::numeric_limits<std::size_t>::max() - rhs) {
		throw std::runtime_error(std::string(context));
	}
	return lhs + rhs;
}

ZipCentralRecordHeader readZipCentralRecordHeader(
	std::span<const Byte> data,
	std::size_t cursor,
	std::size_t central_end,
	std::size_t record_number,
	std::string_view error_prefix) {
	if (central_end > data.size() || cursor > central_end || ZIP_CENTRAL_RECORD_MIN_SIZE > central_end - cursor) {
		throw std::runtime_error(concatText(error_prefix, ": Truncated central directory file header."));
	}
	if (!hasLe32Signature(data, cursor, ZIP_CENTRAL_DIRECTORY_SIGNATURE)) {
		throw std::runtime_error(concatText(
			error_prefix, ": Invalid central directory file header signature at record ", record_number, "."));
	}

	const std::size_t name_length = readLe16(data, cursor + ZIP_CENTRAL_NAME_LENGTH_OFFSET);
	const std::size_t extra_length = readLe16(data, cursor + ZIP_CENTRAL_EXTRA_LENGTH_OFFSET);
	const std::size_t comment_length = readLe16(data, cursor + ZIP_CENTRAL_COMMENT_LENGTH_OFFSET);
	const std::size_t record_size = ZIP_CENTRAL_RECORD_MIN_SIZE + name_length + extra_length + comment_length;

	if (readLe16(data, cursor + ZIP_CENTRAL_DISK_START) != 0) {
		throw std::runtime_error(concatText(
			error_prefix, ": Multi-disk local header reference on record ", record_number, " is not supported."));
	}
	if (record_size > central_end - cursor) {
		throw std::runtime_error(concatText(error_prefix, ": Central directory entry exceeds archive bounds."));
	}

	return ZipCentralRecordHeader{
		.name_length         = name_length,
		.extra_length        = extra_length,
		.local_header_offset = readLe32(data, cursor + ZIP_CENTRAL_LOCAL_OFFSET),
		.record_size         = record_size,
	};
}

void validateZipCommentLength(
	uint16_t comment_length,
	std::string_view error_prefix) {
	static_assert(MAX_COMPATIBLE_ZIP_COMMENT_LENGTH + ZIP_PNG_TRAILING_BYTES <= UINT16_MAX);
	if (comment_length > MAX_COMPATIBLE_ZIP_COMMENT_LENGTH) {
		throw std::runtime_error(concatText(
			error_prefix, ": Archive comment length (", comment_length,
			" bytes) exceeds the ", MAX_COMPATIBLE_ZIP_COMMENT_LENGTH,
			"-byte limit required for extractor compatibility after PNG trailer embedding."));
	}
}

std::size_t checkedMultiply(std::size_t lhs, std::size_t rhs, std::string_view context) {
	if (lhs != 0 && rhs > std::numeric_limits<std::size_t>::max() / lhs) {
		throw std::runtime_error(std::string(context));
	}
	return lhs * rhs;
}

namespace {

struct ZipEocdLocator {
	std::size_t index;
	uint16_t comment_length;
};

// Returns the EOCD record whose comment ends exactly at archive_end. Throws if
// another EOCD signature follows it or a ZIP64 locator precedes it, since
// extractors could then select a different central directory.
[[nodiscard]] std::optional<ZipEocdLocator> findZipEocdLocator(
	std::span<const Byte> data,
	std::size_t archive_begin,
	std::size_t archive_end) {
	constexpr std::size_t
		EOCD_SIGNATURE_SIZE = 4,
		MAX_EOCD_SEARCH_DISTANCE = ZIP_EOCD_MIN_SIZE + static_cast<std::size_t>(UINT16_MAX);

	const std::size_t distance_floor = (archive_end > MAX_EOCD_SEARCH_DISTANCE)
		? archive_end - MAX_EOCD_SEARCH_DISTANCE
		: 0uz;
	const std::size_t search_floor = std::max(archive_begin, distance_floor);
	const std::size_t search_start = archive_end - EOCD_SIGNATURE_SIZE;

	// Extractors disagree on which EOCD to use when more than one signature is
	// present: Info-ZIP takes the last one in the file even if its comment
	// length does not reach the archive end. A signature after the selected
	// record could therefore point those extractors at a different, unvalidated
	// central directory, so treat it as an error rather than skipping it.
	bool found_later_signature = false;
	for (std::size_t pos = search_start; ; --pos) {
		if (hasLe32Signature(data, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			if (pos + ZIP_EOCD_MIN_SIZE <= archive_end
				&& readLe16(data, pos + ZIP_EOCD_COMMENT_LENGTH_OFFSET) == archive_end - pos - ZIP_EOCD_MIN_SIZE) {
				if (found_later_signature) {
					throw std::runtime_error(
						"Archive Security Error: Archive comment contains an end-of-central-directory signature.");
				}
				// Info-ZIP, 7-Zip and libarchive switch to ZIP64 when a ZIP64
				// locator immediately precedes the EOCD. Those bytes lie inside
				// the last central record, so a crafted record could redirect them.
				if (pos >= archive_begin + ZIP64_LOCATOR_SIZE
					&& hasLe32Signature(data, pos - ZIP64_LOCATOR_SIZE, ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE)) {
					throw std::runtime_error("Archive Security Error: ZIP64 locator signature precedes the EOCD record.");
				}
				return ZipEocdLocator{
					.index = pos,
					.comment_length = static_cast<uint16_t>(archive_end - pos - ZIP_EOCD_MIN_SIZE)
				};
			}
			found_later_signature = true;
		}

		if (pos == search_floor) {
			break;
		}
	}

	return std::nullopt;
}

} // anonymous namespace

ZipCentralDirectory readZipCentralDirectory(
	std::span<const Byte> data,
	std::size_t zip_begin,
	std::size_t zip_end,
	std::string_view error_prefix) {
	constexpr std::size_t
		EOCD_DISK_NUMBER_OFFSET   = 4,
		EOCD_CENTRAL_DISK_OFFSET  = 6,
		EOCD_RECORDS_ON_DISK      = 8,
		EOCD_TOTAL_RECORDS_OFFSET = 10,
		EOCD_CENTRAL_SIZE_OFFSET  = 12;
	const auto fail = [error_prefix](std::string_view message) -> std::runtime_error {
		return std::runtime_error(concatText(error_prefix, ": ", message));
	};

	if (zip_end > data.size() || zip_end < zip_begin || zip_end - zip_begin < ZIP_EOCD_MIN_SIZE) {
		throw fail("Archive is too small.");
	}
	const auto locator = findZipEocdLocator(data, zip_begin, zip_end);
	if (!locator) {
		throw fail("End of central directory record not found.");
	}

	const std::size_t eocd = locator->index;
	const uint16_t total_records = readLe16(data, eocd + EOCD_TOTAL_RECORDS_OFFSET);
	const uint32_t central_size = readLe32(data, eocd + EOCD_CENTRAL_SIZE_OFFSET);
	const uint32_t central_offset = readLe32(data, eocd + ZIP_EOCD_CENTRAL_OFFSET);
	if (readLe16(data, eocd + EOCD_DISK_NUMBER_OFFSET) != 0
		|| readLe16(data, eocd + EOCD_CENTRAL_DISK_OFFSET) != 0
		|| readLe16(data, eocd + EOCD_RECORDS_ON_DISK) != total_records) {
		throw fail("Multi-disk ZIP archives are not supported.");
	}
	if (total_records == 0) {
		throw fail("Archive contains no central directory entries.");
	}
	if (total_records == UINT16_MAX || central_size == UINT32_MAX || central_offset == UINT32_MAX) {
		throw fail("ZIP64 archives are not supported.");
	}

	const std::size_t central_start = checkedAdd(
		zip_begin, static_cast<std::size_t>(central_offset),
		concatText(error_prefix, ": Central directory offset overflow."));
	const std::size_t central_end = checkedAdd(
		central_start, static_cast<std::size_t>(central_size),
		concatText(error_prefix, ": Central directory size overflow."));
	if (central_end > eocd) {
		throw fail("Central directory bounds are invalid.");
	}
	if (central_end != eocd) {
		throw fail("Central directory does not end at the EOCD record.");
	}
	return ZipCentralDirectory{
		.eocd_index          = eocd,
		.eocd_comment_length = locator->comment_length,
		.total_records       = total_records,
		.start               = central_start,
	};
}

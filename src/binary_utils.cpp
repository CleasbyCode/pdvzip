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
	const char* digits = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
	char buf[32];
	std::size_t len = 0;
	for (; len == 0 || value != 0; value >>= 4) buf[len++] = digits[value & 0xF];
	std::string out(len < min_digits ? min_digits - len : 0, '0');
	out.reserve(out.size() + len);
	while (len > 0) out.push_back(buf[--len]);
	return out;
}

void fail(std::string_view message) {
	throw std::runtime_error(std::string(message));
}

namespace text_detail {

std::string concatArgs(std::span<const TextArg, TEXT_ARG_COUNT> args) {
	std::array<std::array<char, 24>, TEXT_ARG_COUNT> num_bufs{};
	std::array<std::string_view, TEXT_ARG_COUNT> views{};
	std::size_t total = 0;
	for (std::size_t i = 0; i < TEXT_ARG_COUNT; ++i) {
		const TextArg& a = args[i];
		if (a.size_or_tag == TextArg::TAG_UNSIGNED || a.size_or_tag == TextArg::TAG_SIGNED) {
			const auto res = a.size_or_tag == TextArg::TAG_UNSIGNED
				? std::to_chars(num_bufs[i].data(), num_bufs[i].data() + num_bufs[i].size(), a.uval)
				: std::to_chars(num_bufs[i].data(), num_bufs[i].data() + num_bufs[i].size(), a.sval);
			views[i] = std::string_view(
				num_bufs[i].data(),
				res.ec == std::errc{} ? static_cast<std::size_t>(res.ptr - num_bufs[i].data()) : 0);
		} else {
			views[i] = std::string_view(a.ptr, a.size_or_tag);
		}
		total += views[i].size();
	}
	std::string out;
	out.reserve(total);
	for (const std::string_view v : views) out.append(v);
	return out;
}

void failArgs(std::span<const TextArg, TEXT_ARG_COUNT> args) {
	throw std::runtime_error(concatArgs(args));
}

} // namespace text_detail

namespace {

int saved_stdout_errno = 0;

[[nodiscard]] bool fillRandomBytes(std::span<Byte> out) noexcept {
	std::size_t filled = 0;
	while (filled < out.size()) {
		const ssize_t rc = ::getrandom(out.data() + filled, out.size() - filled, 0);
		if (rc < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		if (rc == 0) return false;
		filled += static_cast<std::size_t>(rc);
	}
	return true;
}

struct ZipEocdLocator {
	std::size_t index;
	uint16_t comment_length;
};

[[nodiscard]] std::optional<ZipEocdLocator> findZipEocdLocator(
	std::span<const Byte> data, std::size_t archive_begin, std::size_t archive_end) {
	constexpr std::size_t MAX_SEARCH = ZIP_EOCD_MIN_SIZE + static_cast<std::size_t>(UINT16_MAX);
	const std::size_t floor = std::max(archive_begin, archive_end > MAX_SEARCH ? archive_end - MAX_SEARCH : 0uz);
	bool found_later_signature = false;

	for (std::size_t pos = archive_end - 4;; --pos) {
		if (hasLe32Signature(data, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			if (pos + ZIP_EOCD_MIN_SIZE <= archive_end
				&& readLe16(data, pos + ZIP_EOCD_COMMENT_LENGTH_OFFSET) == archive_end - pos - ZIP_EOCD_MIN_SIZE) {
				if (found_later_signature) {
					fail("Archive Security Error: Archive comment contains an end-of-central-directory signature.");
				}
				if (pos >= archive_begin + ZIP64_LOCATOR_SIZE
					&& hasLe32Signature(data, pos - ZIP64_LOCATOR_SIZE, ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE)) {
					fail("Archive Security Error: ZIP64 locator signature precedes the EOCD record.");
				}
				return ZipEocdLocator{pos, static_cast<uint16_t>(archive_end - pos - ZIP_EOCD_MIN_SIZE)};
			}
			found_later_signature = true;
		}
		if (pos == floor) break;
	}
	return std::nullopt;
}

} // anonymous namespace

std::string_view pathBasename(std::string_view path) noexcept {
	const std::size_t slash = path.rfind('/');
	return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string_view pathExtension(std::string_view path) noexcept {
	const std::string_view base = pathBasename(path);
	if (base.empty() || base == "."sv || base == ".."sv) return {};
	const std::size_t dot = base.rfind('.');
	return (dot == std::string_view::npos || dot == 0) ? std::string_view{} : base.substr(dot);
}

std::uint64_t randomUint64() {
	std::array<Byte, sizeof(std::uint64_t)> bytes{};
	if (!fillRandomBytes(bytes)) {
		failText("Error: Failed to read kernel random bytes: ", std::error_code(errno, std::generic_category()).message());
	}
	std::uint64_t value = 0;
	std::memcpy(&value, bytes.data(), sizeof(value));
	return value;
}

bool equalsIgnoreAsciiCase(std::string_view lhs, std::string_view rhs) noexcept {
	return std::ranges::equal(lhs, rhs, [](unsigned char a, unsigned char b) static noexcept {
		return toLowerAscii(a) == toLowerAscii(b);
	});
}

void writeStdout(std::string_view text) noexcept {
	if (!std::ferror(stdout)) saved_stdout_errno = 0;
	if (text.empty()) return;
	errno = 0;
	const std::size_t written = std::fwrite(text.data(), 1, text.size(), stdout);
	if ((written != text.size() || std::ferror(stdout)) && saved_stdout_errno == 0 && errno != 0) {
		saved_stdout_errno = errno;
	}
}

std::error_code flushStdout() noexcept {
	const bool had_error = std::ferror(stdout) != 0;
	errno = 0;
	const int rc = std::fflush(stdout);
	const int fe = errno;
	if (rc == 0 && std::ferror(stdout) == 0) {
		saved_stdout_errno = 0;
		return {};
	}
	if ((!had_error && rc != 0 && fe != 0) || (saved_stdout_errno == 0 && fe != 0)) {
		saved_stdout_errno = fe;
	}
	const int err = saved_stdout_errno != 0 ? saved_stdout_errno : (fe != 0 ? fe : EIO);
	if (::fcntl(STDOUT_FILENO, F_GETFD) < 0 && errno == EBADF) return {};
	return {err, std::generic_category()};
}

void writeStderr(std::string_view text) noexcept {
	if (!text.empty()) (void)std::fwrite(text.data(), 1, text.size(), stderr);
}

std::size_t utf8SequenceLength(std::string_view text, std::size_t i) noexcept {
	if (i >= text.size()) return 0;
	const auto b = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
	const unsigned char lead = b(i);
	std::size_t len = 0;
	unsigned char lo = 0x80, hi = 0xBF;
	if (lead >= 0xC2 && lead <= 0xDF) {
		len = 2;
	} else if (lead >= 0xE0 && lead <= 0xEF) {
		len = 3;
		if (lead == 0xE0) lo = 0xA0;
		if (lead == 0xED) hi = 0x9F;
	} else if (lead >= 0xF0 && lead <= 0xF4) {
		len = 4;
		if (lead == 0xF0) lo = 0x90;
		if (lead == 0xF4) hi = 0x8F;
	} else {
		return 0;
	}
	if (text.size() - i < len || b(i + 1) < lo || b(i + 1) > hi) return 0;
	for (std::size_t k = 2; k < len; ++k) {
		if (b(i + k) < 0x80 || b(i + k) > 0xBF) return 0;
	}
	return len;
}

namespace {

template <typename Emit>
void emitSanitizedText(std::string_view text, bool preserve_newlines, Emit&& emit) {
	for (std::size_t i = 0; i < text.size();) {
		const auto c = static_cast<unsigned char>(text[i]);
		if (c < 0x80) {
			const char ch = (preserve_newlines && c == '\n') ? '\n' : (isAsciiControl(c) ? '?' : text[i]);
			emit(std::string_view(&ch, 1));
			++i;
			continue;
		}
		const std::size_t len = utf8SequenceLength(text, i);
		if (len == 0) {
			const char ch = c <= 0x9F ? '?' : text[i];
			emit(std::string_view(&ch, 1));
			++i;
			continue;
		}
		char32_t cp = c & (0x7Fu >> len);
		for (std::size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
		if ((cp >= 0x80 && cp <= 0x9F) || isTextDirectionControlCodePoint(cp)) {
			emit("?"sv);
		} else {
			emit(text.substr(i, len));
		}
		i += len;
	}
}

} // anonymous namespace

std::string sanitizeForDisplay(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	emitSanitizedText(text, false, [&](std::string_view s) { out.append(s); });
	return out;
}

void writeSanitizedError(std::string_view message) noexcept {
	std::array<char, 256> buf{};
	std::size_t len = 0;
	const auto flush = [&]() noexcept {
		if (len != 0) {
			writeStderr({buf.data(), len});
			len = 0;
		}
	};
	const auto emit = [&](std::string_view s) noexcept {
		if (s.size() > buf.size() - len) flush();
		if (s.size() > buf.size()) {
			writeStderr(s);
			return;
		}
		std::memcpy(buf.data() + len, s.data(), s.size());
		len += s.size();
	};
	emit("\n"sv);
	emitSanitizedText(message, true, emit);
	emit("\n\n"sv);
	flush();
}

bool isLinuxProblemMetacharacter(Byte value) noexcept {
	constexpr auto MASK = [] {
		std::array<std::uint64_t, 2> m{};
		for (unsigned b : {0x0Au, 0x0Du, 0x1Au, 0x22u, 0x23u, 0x24u, 0x25u, 0x26u,
		                   0x27u, 0x28u, 0x29u, 0x3Bu, 0x3Cu, 0x3Eu, 0x60u, 0x7Cu}) {
			m[b >> 6] |= std::uint64_t{1} << (b & 63);
		}
		return m;
	}();
	return value < 128 && ((MASK[value >> 6] >> (value & 63)) & 1u) != 0;
}

namespace binary_utils_detail {
void throwOutOfRange(std::string_view fn_name) {
	throw std::out_of_range(concatText(fn_name, ": index out of bounds"));
}
} // namespace binary_utils_detail

void writeBe32(std::span<Byte> data, std::size_t offset, std::size_t value) {
	binary_utils_detail::checkBounds(data.size(), offset, 4, "writeBe32");
	if (value > UINT32_MAX) {
		throw std::out_of_range(concatText("writeBe32: value ", value, " exceeds a 4-byte field"));
	}
	for (std::size_t i = 0; i < 4; ++i) data[offset + i] = static_cast<Byte>(value >> ((3 - i) * 8));
}

uint32_t readBe32(std::span<const Byte> data, std::size_t offset) {
	binary_utils_detail::checkBounds(data.size(), offset, 4, "readBe32");
	uint32_t v = 0;
	for (std::size_t i = 0; i < 4; ++i) v = (v << 8) | data[offset + i];
	return v;
}

std::size_t checkedAdd(std::size_t lhs, std::size_t rhs, std::string_view context) {
	if (lhs > std::numeric_limits<std::size_t>::max() - rhs) fail(context);
	return lhs + rhs;
}

std::size_t checkedMultiply(std::size_t lhs, std::size_t rhs, std::string_view context) {
	if (lhs != 0 && rhs > std::numeric_limits<std::size_t>::max() / lhs) fail(context);
	return lhs * rhs;
}

ZipCentralRecordHeader readZipCentralRecordHeader(
	std::span<const Byte> data, std::size_t cursor, std::size_t central_end,
	std::size_t record_number, std::string_view error_prefix) {
	if (central_end > data.size() || cursor > central_end || ZIP_CENTRAL_RECORD_MIN_SIZE > central_end - cursor) {
		failText(error_prefix, ": Truncated central directory file header.");
	}
	if (!hasLe32Signature(data, cursor, ZIP_CENTRAL_DIRECTORY_SIGNATURE)) {
		failText(error_prefix, ": Invalid central directory file header signature at record ", record_number, ".");
	}
	const std::size_t name_len = readLe16(data, cursor + ZIP_CENTRAL_NAME_LENGTH_OFFSET);
	const std::size_t extra_len = readLe16(data, cursor + ZIP_CENTRAL_EXTRA_LENGTH_OFFSET);
	const std::size_t comment_len = readLe16(data, cursor + ZIP_CENTRAL_COMMENT_LENGTH_OFFSET);
	const std::size_t rec_size = ZIP_CENTRAL_RECORD_MIN_SIZE + name_len + extra_len + comment_len;
	if (readLe16(data, cursor + ZIP_CENTRAL_DISK_START) != 0) {
		failText(error_prefix, ": Multi-disk local header reference on record ", record_number, " is not supported.");
	}
	if (rec_size > central_end - cursor) failText(error_prefix, ": Central directory entry exceeds archive bounds.");
	return {name_len, extra_len, readLe32(data, cursor + ZIP_CENTRAL_LOCAL_OFFSET), rec_size};
}

void validateZipCommentLength(uint16_t comment_length, std::string_view error_prefix) {
	static_assert(MAX_COMPATIBLE_ZIP_COMMENT_LENGTH + ZIP_PNG_TRAILING_BYTES <= UINT16_MAX);
	if (comment_length > MAX_COMPATIBLE_ZIP_COMMENT_LENGTH) {
		failText(error_prefix, ": Archive comment length (", comment_length,
			" bytes) exceeds the ", MAX_COMPATIBLE_ZIP_COMMENT_LENGTH,
			"-byte limit required for extractor compatibility after PNG trailer embedding.");
	}
}

ZipCentralDirectory readZipCentralDirectory(
	std::span<const Byte> data, std::size_t zip_begin, std::size_t zip_end, std::string_view error_prefix) {
	if (zip_end > data.size() || zip_end < zip_begin || zip_end - zip_begin < ZIP_EOCD_MIN_SIZE) {
		failText(error_prefix, ": Archive is too small.");
	}
	const auto locator = findZipEocdLocator(data, zip_begin, zip_end);
	if (!locator) failText(error_prefix, ": End of central directory record not found.");

	const std::size_t eocd = locator->index;
	const uint16_t total_records = readLe16(data, eocd + 10);
	const uint32_t central_size = readLe32(data, eocd + 12);
	const uint32_t central_offset = readLe32(data, eocd + ZIP_EOCD_CENTRAL_OFFSET);
	if (readLe16(data, eocd + 4) != 0 || readLe16(data, eocd + 6) != 0 || readLe16(data, eocd + 8) != total_records) {
		failText(error_prefix, ": Multi-disk ZIP archives are not supported.");
	}
	if (total_records == 0) failText(error_prefix, ": Archive contains no central directory entries.");
	if (total_records == UINT16_MAX || central_size == UINT32_MAX || central_offset == UINT32_MAX) {
		failText(error_prefix, ": ZIP64 archives are not supported.");
	}
	const std::size_t central_start = checkedAdd(
		zip_begin, central_offset, concatText(error_prefix, ": Central directory offset overflow."));
	const std::size_t central_end = checkedAdd(
		central_start, central_size, concatText(error_prefix, ": Central directory size overflow."));
	if (central_end > eocd) failText(error_prefix, ": Central directory bounds are invalid.");
	if (central_end != eocd) failText(error_prefix, ": Central directory does not end at the EOCD record.");
	return {eocd, locator->comment_length, total_records, central_start};
}

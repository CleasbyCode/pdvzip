#include "archive_internal.h"
#include "scoped_thread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <zlib.h>

namespace {

constexpr auto MEDIA_EXTENSIONS = std::to_array<std::string_view>({
	"mp4", "mp3", "wav", "mpg", "webm", "flac", "3gp", "aac", "aiff", "aif", "alac", "ape", "avchd", "avi",
	"dsd", "divx", "f4v", "flv", "m4a", "m4v", "mkv", "mov", "midi", "mpeg", "ogg", "pcm", "swf", "wma", "wmv", "xvid"
});

constexpr std::pair<std::string_view, FileType> OTHER_EXTENSIONS[] = {
	{"pdf", FileType::PDF}, {"py", FileType::PYTHON}, {"js", FileType::JAVASCRIPT},
	{"ps1", FileType::POWERSHELL}, {"sh", FileType::BASH_SHELL}, {"exe", FileType::WINDOWS_EXECUTABLE}
};

constexpr std::size_t
	LOCAL_RECORD_MIN_SIZE    = 30,
	MAX_PATH_COMPONENT_BYTES = 255,
	MAX_ENTRY_PATH_BYTES     = 3840;

constexpr uint8_t MAX_SUPPORTED_ZIP_VERSION_NEEDED = 20;
constexpr std::uint64_t MAX_TOTAL_UNCOMPRESSED_SIZE = 2ULL * 1024 * 1024 * 1024;

[[nodiscard]] std::optional<char32_t> decodeUtf8(std::string_view value, std::size_t& pos) noexcept {
	const auto lead = static_cast<unsigned char>(value[pos]);
	if (lead < 0x80) { ++pos; return lead; }
	const std::size_t len = utf8SequenceLength(value, pos);
	if (len == 0) return std::nullopt;
	char32_t cp = lead & (0x7Fu >> len);
	for (std::size_t i = 1; i < len; ++i) cp = (cp << 6) | (static_cast<unsigned char>(value[pos + i]) & 0x3Fu);
	pos += len;
	return cp;
}

void appendUtf8(std::string& out, char32_t cp) {
	if (cp < 0x80) {
		out.push_back(static_cast<char>(cp));
	} else if (cp < 0x800) {
		out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp < 0x10000) {
		out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	}
}

// Regenerate or verify with tools/generate_upcase_table.py; do not edit by hand.
struct UpcaseRange {
	uint16_t first;
	uint16_t last;
	int32_t delta;
	uint8_t stride;
};

constexpr UpcaseRange BMP_UPCASE_RANGES[] = {
	{0x00B5, 0x00B5, 743, 1},
	{0x00E0, 0x00F6, -32, 1},
	{0x00F8, 0x00FE, -32, 1},
	{0x00FF, 0x00FF, 121, 1},
	{0x0101, 0x012F, -1, 2},
	{0x0131, 0x0131, -232, 1},
	{0x0133, 0x0137, -1, 2},
	{0x013A, 0x0148, -1, 2},
	{0x014B, 0x0177, -1, 2},
	{0x017A, 0x017E, -1, 2},
	{0x017F, 0x017F, -300, 1},
	{0x0180, 0x0180, 195, 1},
	{0x0183, 0x0185, -1, 2},
	{0x0188, 0x0188, -1, 1},
	{0x018C, 0x018C, -1, 1},
	{0x0192, 0x0192, -1, 1},
	{0x0195, 0x0195, 97, 1},
	{0x0199, 0x0199, -1, 1},
	{0x019A, 0x019A, 163, 1},
	{0x019E, 0x019E, 130, 1},
	{0x01A1, 0x01A5, -1, 2},
	{0x01A8, 0x01A8, -1, 1},
	{0x01AD, 0x01AD, -1, 1},
	{0x01B0, 0x01B0, -1, 1},
	{0x01B4, 0x01B6, -1, 2},
	{0x01B9, 0x01B9, -1, 1},
	{0x01BD, 0x01BD, -1, 1},
	{0x01BF, 0x01BF, 56, 1},
	{0x01C5, 0x01C5, -1, 1},
	{0x01C6, 0x01C6, -2, 1},
	{0x01C8, 0x01C8, -1, 1},
	{0x01C9, 0x01C9, -2, 1},
	{0x01CB, 0x01CB, -1, 1},
	{0x01CC, 0x01CC, -2, 1},
	{0x01CE, 0x01DC, -1, 2},
	{0x01DD, 0x01DD, -79, 1},
	{0x01DF, 0x01EF, -1, 2},
	{0x01F2, 0x01F2, -1, 1},
	{0x01F3, 0x01F3, -2, 1},
	{0x01F5, 0x01F5, -1, 1},
	{0x01F9, 0x021F, -1, 2},
	{0x0223, 0x0233, -1, 2},
	{0x023C, 0x023C, -1, 1},
	{0x023F, 0x0240, 10815, 1},
	{0x0242, 0x0242, -1, 1},
	{0x0247, 0x024F, -1, 2},
	{0x0250, 0x0250, 10783, 1},
	{0x0251, 0x0251, 10780, 1},
	{0x0252, 0x0252, 10782, 1},
	{0x0253, 0x0253, -210, 1},
	{0x0254, 0x0254, -206, 1},
	{0x0256, 0x0257, -205, 1},
	{0x0259, 0x0259, -202, 1},
	{0x025B, 0x025B, -203, 1},
	{0x025C, 0x025C, 42319, 1},
	{0x0260, 0x0260, -205, 1},
	{0x0261, 0x0261, 42315, 1},
	{0x0263, 0x0263, -207, 1},
	{0x0265, 0x0265, 42280, 1},
	{0x0266, 0x0266, 42308, 1},
	{0x0268, 0x0268, -209, 1},
	{0x0269, 0x0269, -211, 1},
	{0x026A, 0x026A, 42308, 1},
	{0x026B, 0x026B, 10743, 1},
	{0x026C, 0x026C, 42305, 1},
	{0x026F, 0x026F, -211, 1},
	{0x0271, 0x0271, 10749, 1},
	{0x0272, 0x0272, -213, 1},
	{0x0275, 0x0275, -214, 1},
	{0x027D, 0x027D, 10727, 1},
	{0x0280, 0x0280, -218, 1},
	{0x0282, 0x0282, 42307, 1},
	{0x0283, 0x0283, -218, 1},
	{0x0287, 0x0287, 42282, 1},
	{0x0288, 0x0288, -218, 1},
	{0x0289, 0x0289, -69, 1},
	{0x028A, 0x028B, -217, 1},
	{0x028C, 0x028C, -71, 1},
	{0x0292, 0x0292, -219, 1},
	{0x029D, 0x029D, 42261, 1},
	{0x029E, 0x029E, 42258, 1},
	{0x0345, 0x0345, 84, 1},
	{0x0371, 0x0373, -1, 2},
	{0x0377, 0x0377, -1, 1},
	{0x037B, 0x037D, 130, 1},
	{0x03AC, 0x03AC, -38, 1},
	{0x03AD, 0x03AF, -37, 1},
	{0x03B1, 0x03C1, -32, 1},
	{0x03C2, 0x03C2, -31, 1},
	{0x03C3, 0x03CB, -32, 1},
	{0x03CC, 0x03CC, -64, 1},
	{0x03CD, 0x03CE, -63, 1},
	{0x03D0, 0x03D0, -62, 1},
	{0x03D1, 0x03D1, -57, 1},
	{0x03D5, 0x03D5, -47, 1},
	{0x03D6, 0x03D6, -54, 1},
	{0x03D7, 0x03D7, -8, 1},
	{0x03D9, 0x03EF, -1, 2},
	{0x03F0, 0x03F0, -86, 1},
	{0x03F1, 0x03F1, -80, 1},
	{0x03F2, 0x03F2, 7, 1},
	{0x03F3, 0x03F3, -116, 1},
	{0x03F5, 0x03F5, -96, 1},
	{0x03F8, 0x03F8, -1, 1},
	{0x03FB, 0x03FB, -1, 1},
	{0x0430, 0x044F, -32, 1},
	{0x0450, 0x045F, -80, 1},
	{0x0461, 0x0481, -1, 2},
	{0x048B, 0x04BF, -1, 2},
	{0x04C2, 0x04CE, -1, 2},
	{0x04CF, 0x04CF, -15, 1},
	{0x04D1, 0x052F, -1, 2},
	{0x0561, 0x0586, -48, 1},
	{0x10D0, 0x10FA, 3008, 1},
	{0x10FD, 0x10FF, 3008, 1},
	{0x13F8, 0x13FD, -8, 1},
	{0x1C80, 0x1C80, -6254, 1},
	{0x1C81, 0x1C81, -6253, 1},
	{0x1C82, 0x1C82, -6244, 1},
	{0x1C83, 0x1C84, -6242, 1},
	{0x1C85, 0x1C85, -6243, 1},
	{0x1C86, 0x1C86, -6236, 1},
	{0x1C87, 0x1C87, -6181, 1},
	{0x1C88, 0x1C88, 35266, 1},
	{0x1D79, 0x1D79, 35332, 1},
	{0x1D7D, 0x1D7D, 3814, 1},
	{0x1D8E, 0x1D8E, 35384, 1},
	{0x1E01, 0x1E95, -1, 2},
	{0x1E9B, 0x1E9B, -59, 1},
	{0x1EA1, 0x1EFF, -1, 2},
	{0x1F00, 0x1F07, 8, 1},
	{0x1F10, 0x1F15, 8, 1},
	{0x1F20, 0x1F27, 8, 1},
	{0x1F30, 0x1F37, 8, 1},
	{0x1F40, 0x1F45, 8, 1},
	{0x1F51, 0x1F57, 8, 2},
	{0x1F60, 0x1F67, 8, 1},
	{0x1F70, 0x1F71, 74, 1},
	{0x1F72, 0x1F75, 86, 1},
	{0x1F76, 0x1F77, 100, 1},
	{0x1F78, 0x1F79, 128, 1},
	{0x1F7A, 0x1F7B, 112, 1},
	{0x1F7C, 0x1F7D, 126, 1},
	{0x1F80, 0x1F87, 8, 1},
	{0x1F90, 0x1F97, 8, 1},
	{0x1FA0, 0x1FA7, 8, 1},
	{0x1FB0, 0x1FB1, 8, 1},
	{0x1FB3, 0x1FB3, 9, 1},
	{0x1FBE, 0x1FBE, -7205, 1},
	{0x1FC3, 0x1FC3, 9, 1},
	{0x1FD0, 0x1FD1, 8, 1},
	{0x1FE0, 0x1FE1, 8, 1},
	{0x1FE5, 0x1FE5, 7, 1},
	{0x1FF3, 0x1FF3, 9, 1},
	{0x214E, 0x214E, -28, 1},
	{0x2170, 0x217F, -16, 1},
	{0x2184, 0x2184, -1, 1},
	{0x24D0, 0x24E9, -26, 1},
	{0x2C30, 0x2C5F, -48, 1},
	{0x2C61, 0x2C61, -1, 1},
	{0x2C65, 0x2C65, -10795, 1},
	{0x2C66, 0x2C66, -10792, 1},
	{0x2C68, 0x2C6C, -1, 2},
	{0x2C73, 0x2C73, -1, 1},
	{0x2C76, 0x2C76, -1, 1},
	{0x2C81, 0x2CE3, -1, 2},
	{0x2CEC, 0x2CEE, -1, 2},
	{0x2CF3, 0x2CF3, -1, 1},
	{0x2D00, 0x2D25, -7264, 1},
	{0x2D27, 0x2D27, -7264, 1},
	{0x2D2D, 0x2D2D, -7264, 1},
	{0xA641, 0xA66D, -1, 2},
	{0xA681, 0xA69B, -1, 2},
	{0xA723, 0xA72F, -1, 2},
	{0xA733, 0xA76F, -1, 2},
	{0xA77A, 0xA77C, -1, 2},
	{0xA77F, 0xA787, -1, 2},
	{0xA78C, 0xA78C, -1, 1},
	{0xA791, 0xA793, -1, 2},
	{0xA794, 0xA794, 48, 1},
	{0xA797, 0xA7A9, -1, 2},
	{0xA7B5, 0xA7C3, -1, 2},
	{0xA7C8, 0xA7CA, -1, 2},
	{0xA7D1, 0xA7D1, -1, 1},
	{0xA7D7, 0xA7D9, -1, 2},
	{0xA7F6, 0xA7F6, -1, 1},
	{0xAB53, 0xAB53, -928, 1},
	{0xAB70, 0xABBF, -38864, 1},
	{0xFF41, 0xFF5A, -32, 1},
};

[[nodiscard]] char32_t upcaseForWindowsFilename(char32_t cp) noexcept {
	if (cp < 0x80) return (cp >= 'a' && cp <= 'z') ? cp - 'a' + 'A' : cp;
	if (cp > 0xFFFF) return cp;
	const auto it = std::ranges::upper_bound(BMP_UPCASE_RANGES, cp, {}, &UpcaseRange::first);
	if (it == std::begin(BMP_UPCASE_RANGES)) return cp;
	const UpcaseRange& r = *(it - 1);
	if (cp > r.last || (cp - r.first) % r.stride != 0) return cp;
	return static_cast<char32_t>(static_cast<int32_t>(cp) + r.delta);
}

void foldNameForCollisionCheck(
	std::string_view name, std::string& out, bool is_ascii, uint16_t flags, std::size_t entry_num) {
	if (is_ascii) {
		out.resize(name.size());
		for (std::size_t i = 0; i < name.size(); ++i) {
			const char ch = name[i];
			out[i] = (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
		}
		return;
	}
	if ((flags & (1u << 11)) == 0) {
		failText("Archive File Error: Entry ", entry_num,
			" has a non-ASCII name without the ZIP UTF-8 flag. "
			"Legacy filename encodings are not supported; re-create the archive with UTF-8 filenames.");
	}
	out.clear();
	out.reserve(name.size());
	for (std::size_t pos = 0; pos < name.size();) {
		const auto cp = decodeUtf8(name, pos);
		if (!cp) failText("Archive File Error: Entry ", entry_num, " name is not valid UTF-8.");
		if ((*cp >= 0x80 && *cp <= 0x9F) || isTextDirectionControlCodePoint(*cp)) {
			failText("Archive File Error: Entry ", entry_num, " contains unsupported control characters.");
		}
		appendUtf8(out, upcaseForWindowsFilename(*cp));
	}
}

[[nodiscard]] bool hasWindowsReservedSegmentName(std::string_view segment) noexcept {
	if (segment.size() < 3) return false;
	switch (toLowerAscii(static_cast<unsigned char>(segment[0]))) {
		case 'a': case 'c': case 'l': case 'n': case 'p': break;
		default: return false;
	}
	std::string_view stem = segment.substr(0, segment.find('.'));
	while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
	if (stem.size() < 3) return false;
	for (const std::string_view name : {"con"sv, "prn"sv, "aux"sv, "nul"sv, "conin$"sv, "conout$"sv, "clock$"sv}) {
		if (equalsIgnoreAsciiCase(stem, name)) return true;
	}
	if (stem.size() < 4 || !(equalsIgnoreAsciiCase(stem.substr(0, 3), "com"sv) || equalsIgnoreAsciiCase(stem.substr(0, 3), "lpt"sv))) {
		return false;
	}
	const std::string_view suf = stem.substr(3);
	return (suf.size() == 1 && suf[0] >= '1' && suf[0] <= '9')
		|| suf == "\xC2\xB9"sv || suf == "\xC2\xB2"sv || suf == "\xC2\xB3"sv;
}

[[nodiscard]] bool hasWindowsShortNameSyntax(std::string_view segment) noexcept {
	const std::size_t dot = segment.find('.');
	std::string_view stem = segment.substr(0, dot);
	if (dot != std::string_view::npos) {
		const std::string_view ext = segment.substr(dot + 1);
		if (ext.contains('.') || ext.size() > 3) return false;
	}
	while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
	if (stem.size() < 3 || stem.size() > 8) return false;
	const std::size_t tilde = stem.rfind('~');
	if (tilde == std::string_view::npos || tilde == 0 || tilde + 1 >= stem.size()) return false;
	for (std::size_t i = tilde + 1; i < stem.size(); ++i) {
		if (stem[i] < '0' || stem[i] > '9') return false;
	}
	return true;
}

[[nodiscard]] constexpr bool isWindowsInvalidPathChar(unsigned char ch) noexcept {
	return ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '|' || ch == '?' || ch == '*';
}

struct EntryNameScan {
	bool has_control = false, is_unsafe = false, is_ascii = true;
};

[[nodiscard]] EntryNameScan scanEntryPath(std::string_view path) noexcept {
	EntryNameScan res{};
	if (path.empty()) { res.is_unsafe = true; return res; }
	const std::size_t norm_len = path.size() - static_cast<std::size_t>(path.ends_with('/'));
	if (path[0] == '/' || norm_len == 0 || norm_len > MAX_ENTRY_PATH_BYTES) res.is_unsafe = true;

	std::size_t seg_start = 0;
	bool bad_char = false;
	for (std::size_t i = 0; i <= path.size(); ++i) {
		if (i < path.size()) {
			const auto c = static_cast<unsigned char>(path[i]);
			if (isAsciiControl(c)) { res.has_control = true; return res; }
			if (c != '/') {
				if (c >= 0x80) res.is_ascii = false;
				else if (c == '\\' || isWindowsInvalidPathChar(c)) bad_char = true;
				continue;
			}
		}
		if (!res.is_unsafe) {
			const std::string_view seg = path.substr(seg_start, i - seg_start);
			if (!(i == path.size() && seg.empty())
				&& (seg.empty() || bad_char || seg.size() > MAX_PATH_COMPONENT_BYTES
					|| seg == "."sv || seg == ".."sv || seg.back() == '.' || seg.back() == ' '
					|| hasWindowsReservedSegmentName(seg) || hasWindowsShortNameSyntax(seg))) {
				res.is_unsafe = true;
			}
		}
		seg_start = i + 1;
		bad_char = false;
	}
	return res;
}

struct LocalEntrySpan { std::size_t begin, end; };

struct PendingPayload {
	uint16_t compression_method;
	std::size_t compressed_offset;
	std::span<const Byte> compressed;
	uint32_t uncompressed_size, crc32;
	std::size_t entry_number;
};

struct CentralEntryMetadata {
	std::size_t entry_number;
	uint16_t version_needed, flags, compression_method;
	uint32_t crc32, compressed_size, uncompressed_size, external_attributes;
	std::size_t local_header_offset;
	std::string_view name;
	std::span<const Byte> extra;
	std::size_t record_size;
};

class PathCollisionCheck {
	struct Key {
		std::string path;
		std::string_view name;
		std::size_t entry_number;
		bool operator<(const Key& o) const noexcept {
			const int cmp = path.compare(o.path);
			return cmp != 0 ? cmp < 0 : entry_number < o.entry_number;
		}
	};
	std::vector<Key> keys_;
	std::size_t total_path_bytes_ = 0;

public:
	void reserve(std::size_t n) { keys_.reserve(n); }

	void insert(std::string_view entry_name, std::size_t entry_number, std::string_view folded) {
		if (folded.size() > (1024 * 1024) - total_path_bytes_) {
			fail("Archive Security Error: Total archive path length exceeds the 1 MiB safety limit.");
		}
		total_path_bytes_ += folded.size();
		std::string path(folded);
		std::ranges::replace(path, '/', '\0');
		keys_.push_back({std::move(path), entry_name, entry_number});
	}

	void check() {
		if (!std::is_sorted(keys_.begin(), keys_.end())) std::sort(keys_.begin(), keys_.end());
		for (std::size_t i = 1; i < keys_.size(); ++i) {
			const Key& prev = keys_[i - 1];
			const Key& key = keys_[i];
			if (!key.path.starts_with(prev.path)) continue;
			if (key.path.size() == prev.path.size()) {
				failText("Archive Security Error: Duplicate or case-conflicting archive entry path detected: \"",
					sanitizeForDisplay(key.name), "\".");
			}
			if (key.path[prev.path.size()] == '\0' && !prev.name.ends_with('/')) {
				failText("Archive Security Error: Archive entry ", key.entry_number,
					" conflicts with an existing file path.");
			}
		}
	}
};

struct ArchiveEntryTracking {
	std::uint64_t total_declared_uncompressed = 0;
	PathCollisionCheck paths;
	std::string folded;
	std::vector<LocalEntrySpan> local_spans;
	std::vector<PendingPayload> pending_payloads;

	void reserve(std::size_t n) {
		paths.reserve(n);
		local_spans.reserve(n);
		pending_payloads.reserve(n);
	}
};

void validateZipExtraFields(std::span<const Byte> extra, std::string_view location, std::size_t entry_num) {
	for (std::size_t cursor = 0; cursor < extra.size();) {
		if (extra.size() - cursor < 4) {
			failText("Archive File Error: Malformed ", location, " extra field on entry ", entry_num, ".");
		}
		const uint16_t id = readLe16(extra, cursor);
		const std::size_t sz = readLe16(extra, cursor + 2);
		cursor += 4;
		if (sz > extra.size() - cursor) {
			failText("Archive File Error: Malformed ", location, " extra field on entry ", entry_num, ".");
		}
		if (id == 0x0001) {
			failText("Archive File Error: ZIP64 extra field is not supported on entry ", entry_num, ".");
		}
		if (id == 0x7075 || id == 0x0008) {
			failText("Archive Security Error: Path-override extra field 0x", toHex(id, 4),
				" is not supported on entry ", entry_num, ".");
		}
		if (id == 0x756e || id == 0x6c78 || id == 0x000d) {
			failText("Archive Security Error: File-type override extra field 0x", toHex(id, 4),
				" is not supported in ", location, " on entry ", entry_num, ".");
		}
		if (id != 0x000a && id != 0x5455 && id != 0x5855 && id != 0x7855 && id != 0x7875 && id != 0xcafe) {
			failText("Archive Security Error: Unsupported ZIP extra field 0x", toHex(id, 4),
				" in ", location, " on entry ", entry_num, ".");
		}
		cursor += sz;
	}
}

[[nodiscard]] bool validateEntryName(
	std::string_view name, std::string_view ctrl_label, std::string_view unsafe_err, std::size_t entry_num) {
	const EntryNameScan scan = scanEntryPath(name);
	if (scan.has_control) failText(ctrl_label, " ", entry_num, " contains unsupported control characters.");
	if (scan.is_unsafe) failText(unsafe_err, ": \"", sanitizeForDisplay(name), "\".");
	return scan.is_ascii;
}

void validateEntryAttributes(
	uint16_t flags, uint16_t method, uint32_t ext_attr, std::string_view name, std::size_t entry_num) {
	if ((flags & ((1u << 0) | (1u << 6))) != 0) {
		failText("Archive Security Error: Encrypted archive entry ", entry_num, " is not supported.");
	}
	const uint16_t supported = static_cast<uint16_t>((1u << 3) | (1u << 11) | (method == 8 ? ((1u << 1) | (1u << 2)) : 0));
	if ((flags & ~supported) != 0) failText("Archive File Error: Unsupported ZIP flags on entry ", entry_num, ".");

	const bool is_dir = name.ends_with('/');
	if ((ext_attr & 0x10u) != 0 && !is_dir) {
		failText("Archive File Error: Directory metadata does not match archive entry path ", entry_num, ".");
	}
	if ((ext_attr & 0x08u) != 0) {
		failText("Archive File Error: Archive entry ", entry_num, " is marked as a volume label.");
	}
	const uint32_t mode_type = (ext_attr >> 16) & 0170000u;
	if (mode_type == 0) return;
	if (mode_type == 0120000u) {
		failText("Archive Security Error: Symlink archive entry ", entry_num,
			" is not supported: \"", sanitizeForDisplay(name), "\".");
	}
	if (mode_type != 0100000u && mode_type != 0040000u) {
		failText("Archive Security Error: Special archive entry ", entry_num,
			" is not supported: \"", sanitizeForDisplay(name), "\".");
	}
	if (mode_type == 0040000u && !is_dir) {
		failText("Archive File Error: Directory metadata does not match archive entry path ", entry_num, ".");
	}
	if (mode_type == 0100000u && is_dir) {
		failText("Archive File Error: File metadata does not match archive entry path ", entry_num, ".");
	}
}

// Use zlib rather than libdeflate for archive validation: libdeflate accepts
// some malformed DEFLATE streams (such as dynamic blocks with >286 literal/
// length codes) that Info-ZIP unzip refuses.
class PayloadInflater {
public:
	PayloadInflater() = default;
	PayloadInflater(const PayloadInflater&) = delete;
	PayloadInflater& operator=(const PayloadInflater&) = delete;
	~PayloadInflater() { if (initialized_) (void)::inflateEnd(&stream_); }

	[[nodiscard]] z_stream& start() {
		if (!initialized_) {
			if (output_buffer_.empty()) output_buffer_.resize(256 * 1024);
			stream_ = z_stream{};
			const int rc = ::inflateInit2(&stream_, -MAX_WBITS);
			if (rc == Z_MEM_ERROR) throw std::bad_alloc();
			if (rc != Z_OK) {
				fail("Archive File Error: Unable to initialize DEFLATE validation.");
			}
			initialized_ = true;
		} else if (::inflateReset(&stream_) != Z_OK) {
			fail("Archive File Error: Unable to initialize DEFLATE validation.");
		}
		stream_.next_in = Z_NULL;
		stream_.avail_in = 0;
		return stream_;
	}
	[[nodiscard]] std::span<Byte> outputBuffer() noexcept { return output_buffer_; }

private:
	z_stream stream_{};
	bool initialized_ = false;
	vBytes output_buffer_;
};

void verifyDeflatedPayload(
	PayloadInflater& inflater, std::span<const Byte> compressed,
	uint32_t expected_size, uint32_t expected_crc, std::size_t entry_num) {
	z_stream& s = inflater.start();
	const std::span<Byte> out = inflater.outputBuffer();
	std::size_t supplied = 0;
	std::uint64_t out_size = 0;
	std::uint32_t crc = 0;
	int status = Z_OK;

	while (status != Z_STREAM_END) {
		if (s.avail_in == 0 && supplied < compressed.size()) {
			const std::size_t chunk = std::min<std::size_t>(compressed.size() - supplied, std::numeric_limits<uInt>::max());
			s.next_in = const_cast<Bytef*>(compressed.data() + supplied);
			s.avail_in = static_cast<uInt>(chunk);
			supplied += chunk;
		}
		s.next_out = out.data();
		s.avail_out = static_cast<uInt>(out.size());
		const int flush = (out_size == 0 && expected_size < out.size() && supplied == compressed.size())
			? Z_FINISH : Z_NO_FLUSH;
		status = ::inflate(&s, flush);

		const std::size_t produced = out.size() - s.avail_out;
		if (produced > expected_size - out_size) {
			failText("Archive Security Error: Actual output for entry ", entry_num, " exceeds its permitted size.");
		}
		crc = crc32Update(crc, out.first(produced));
		out_size += produced;

		if (status == Z_STREAM_END) break;
		if (status == Z_MEM_ERROR) throw std::bad_alloc();
		if (status == Z_BUF_ERROR && s.avail_in == 0 && supplied == compressed.size()) {
			failText("Archive File Error: Truncated DEFLATE stream on entry ", entry_num, ".");
		}
		if (status != Z_OK) {
			failText("Archive File Error: Corrupt DEFLATE stream on entry ", entry_num, " (zlib status ", status, ").");
		}
	}
	if (supplied - s.avail_in != compressed.size() || static_cast<std::uint64_t>(s.total_in) != compressed.size()) {
		failText("Archive File Error: DEFLATE stream on entry ", entry_num, " has trailing compressed bytes.");
	}
	if (out_size != expected_size || static_cast<std::uint64_t>(s.total_out) != out_size) {
		failText("Archive File Error: Actual uncompressed size differs from metadata on entry ", entry_num, ".");
	}
	if (crc != expected_crc) {
		failText("Archive File Error: CRC-32 verification failed on entry ", entry_num, ".");
	}
}

void verifyEntryPayload(PayloadInflater& inflater, const PendingPayload& p, bool allow_parallel_crc) {
	if (p.compression_method == 8) {
		verifyDeflatedPayload(inflater, p.compressed, p.uncompressed_size, p.crc32, p.entry_number);
		return;
	}
	if (p.compressed.size() != p.uncompressed_size) {
		failText("Archive File Error: Stored payload size differs from metadata on entry ", p.entry_number, ".");
	}
	const std::uint32_t crc = allow_parallel_crc ? crc32Parallel(p.compressed) : crc32Update(0, p.compressed);
	if (crc != p.crc32) failText("Archive File Error: CRC-32 verification failed on entry ", p.entry_number, ".");
}

[[nodiscard]] bool descriptor32Matches(
	std::span<const Byte> data, std::size_t off, uint32_t crc, uint32_t csz, uint32_t usz) {
	return readLe32(data, off) == crc && readLe32(data, off + 4) == csz && readLe32(data, off + 8) == usz;
}

[[nodiscard]] std::size_t readDataDescriptorLength(
	std::span<const Byte> data, std::size_t start, std::size_t central_start,
	uint32_t crc, uint32_t csz, uint32_t usz, std::size_t entry_num) {
	if (start > central_start) {
		failText("Archive File Error: Compressed data for entry ", entry_num, " extends past the central directory.");
	}
	const std::size_t avail = central_start - start;
	if (avail >= 16 && hasLe32Signature(data, start, ZIP_DATA_DESCRIPTOR_SIGNATURE)
		&& descriptor32Matches(data, start + 4, crc, csz, usz)) return 16;
	if (avail >= 12 && descriptor32Matches(data, start, crc, csz, usz)) return 12;
	failText("Archive File Error: Data descriptor for entry ", entry_num, " is missing or inconsistent.");
}

void validateLocalEntryPayload(
	std::span<const Byte> data, std::size_t lh_start, std::size_t lh_end, std::size_t central_start,
	const CentralEntryMetadata& e, std::vector<LocalEntrySpan>& spans, std::vector<PendingPayload>& pending) {
	if (readLe16(data, lh_start + 4) != e.version_needed) {
		failText("Archive File Error: Local and central ZIP extraction versions differ for entry ", e.entry_number, ".");
	}
	if (readLe16(data, lh_start + 6) != e.flags) {
		failText("Archive File Error: Local and central ZIP flags differ for entry ", e.entry_number, ".");
	}
	if (readLe16(data, lh_start + 8) != e.compression_method) {
		failText("Archive File Error: Local and central compression methods differ for entry ", e.entry_number, ".");
	}

	const bool has_desc = (e.flags & (1u << 3)) != 0;
	const uint32_t lcrc = readLe32(data, lh_start + 14);
	const uint32_t lcsz = readLe32(data, lh_start + 18);
	const uint32_t lusz = readLe32(data, lh_start + 22);
	const bool matches = lcrc == e.crc32 && lcsz == e.compressed_size && lusz == e.uncompressed_size;
	const bool placeholders = (lcrc == 0 || lcrc == e.crc32)
		&& (lcsz == 0 || lcsz == e.compressed_size)
		&& (lusz == 0 || lusz == e.uncompressed_size);
	if (has_desc && !matches && placeholders && e.compression_method == 0) {
		failText("Archive File Error: Streamed Stored entry ", e.entry_number,
			" has placeholder CRC or sizes. For reader compatibility, write the archive to a seekable file or use DEFLATE.");
	}
	if (!matches && !(has_desc && placeholders)) {
		failText("Archive File Error: Local and central CRC/size metadata differ for entry ", e.entry_number, ".");
	}

	const std::size_t comp_end = checkedAdd(lh_end, e.compressed_size, "Archive File Error: Local compressed data size overflow.");
	if (comp_end > central_start) {
		failText("Archive File Error: Compressed data for entry ", e.entry_number, " extends into the central directory.");
	}
	std::size_t end = comp_end;
	if (has_desc) {
		end += readDataDescriptorLength(data, comp_end, central_start, e.crc32, e.compressed_size, e.uncompressed_size, e.entry_number);
	}
	spans.push_back({lh_start, end});
	pending.push_back({e.compression_method, lh_end, data.subspan(lh_end, e.compressed_size),
		e.uncompressed_size, e.crc32, e.entry_number});
}

void validateLocalEntrySpans(std::vector<LocalEntrySpan>& spans, std::size_t central_start) {
	const auto byBegin = [](const LocalEntrySpan& a, const LocalEntrySpan& b) static noexcept { return a.begin < b.begin; };
	if (!std::is_sorted(spans.begin(), spans.end(), byBegin)) std::sort(spans.begin(), spans.end(), byBegin);
	bool has_gap = spans.empty() || spans.front().begin != ZIP_WRAP_PREFIX_SIZE || spans.back().end != central_start;
	for (std::size_t i = 1; i < spans.size(); ++i) {
		if (spans[i].begin < spans[i - 1].end) fail("Archive File Error: Local ZIP entry payloads overlap.");
		if (spans[i].begin != spans[i - 1].end) has_gap = true;
	}
	if (has_gap) fail("Archive File Error: Archive contains unreferenced data outside local ZIP entries.");
}

[[nodiscard]] std::size_t verificationCost(const PendingPayload& p) noexcept {
	return std::max<std::size_t>(p.compressed.size(), p.uncompressed_size);
}

void verifyPendingPayloads(std::span<const PendingPayload> pending) {
	constexpr std::size_t MAX_THREADS = 16, BATCH = 64;
	constexpr std::uint64_t MIN_COST = 1024 * 1024;

	std::uint64_t total_cost = 0;
	std::size_t largest = 0, largest_stored = 0;
	bool stored_only = true;
	for (const PendingPayload& p : pending) {
		const auto cost = verificationCost(p);
		total_cost += cost;
		largest = std::max(largest, cost);
		if (p.compression_method == 0) largest_stored = std::max(largest_stored, cost);
		stored_only &= (p.compression_method == 0);
	}
	const bool split_stored = largest_stored >= PARALLEL_SLICE_THRESHOLD && total_cost - largest_stored <= MIN_COST;
	std::size_t threads = 1, batch = 1;
	if (!split_stored && total_cost >= MIN_COST && pending.size() > 1
		&& !(stored_only && largest <= 4096 && total_cost <= 8 * MIN_COST)) {
		threads = static_cast<std::size_t>(std::min<std::uint64_t>({
			MAX_THREADS, std::max(1U, std::thread::hardware_concurrency()),
			pending.size(), 1 + total_cost / MIN_COST}));
		if (largest <= 4096 && pending.size() >= 2 * threads * BATCH && largest <= 4 * total_cost / pending.size()) {
			batch = BATCH;
		}
	}

	if (threads <= 1) {
		PayloadInflater inflater;
		for (const PendingPayload& p : pending) verifyEntryPayload(inflater, p, true);
		return;
	}

	std::vector<std::size_t> order;
	if (batch == 1) {
		order.resize(pending.size());
		std::iota(order.begin(), order.end(), std::size_t{0});
		std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
			const auto ca = verificationCost(pending[a]), cb = verificationCost(pending[b]);
			return ca != cb ? ca > cb : a < b;
		});
	}

	std::atomic<std::size_t> next{0}, first_failed{pending.size()};
	std::mutex mtx;
	std::exception_ptr failure;
	const auto worker = [&] {
		PayloadInflater inflater;
		for (;;) {
			const auto start = next.fetch_add(batch, std::memory_order_relaxed);
			if (start >= pending.size()) break;
			const auto end = std::min(start + batch, pending.size());
			for (auto i = start; i < end; ++i) {
				const auto idx = order.empty() ? i : order[i];
				if (idx > first_failed.load(std::memory_order_relaxed)) continue;
				try {
					verifyEntryPayload(inflater, pending[idx], false);
				} catch (...) {
					const std::scoped_lock lock(mtx);
					if (idx < first_failed.load(std::memory_order_relaxed)) {
						first_failed.store(idx, std::memory_order_relaxed);
						failure = std::current_exception();
					}
				}
			}
		}
	};
	{
		std::vector<ScopedThread> pool;
		pool.reserve(threads - 1);
		try {
			while (pool.size() < threads - 1) pool.emplace_back(worker);
		} catch (const std::system_error&) {}
		worker();
	}
	if (failure) std::rethrow_exception(failure);
}

[[nodiscard]] CentralEntryMetadata readCentralEntryMetadata(
	std::span<const Byte> data, std::size_t cursor, std::size_t central_end, std::size_t entry_num) {
	const ZipCentralRecordHeader h = readZipCentralRecordHeader(data, cursor, central_end, entry_num, "Archive File Error");
	const std::size_t name_start = cursor + ZIP_CENTRAL_RECORD_NAME_INDEX;
	return {
		entry_num,
		readLe16(data, cursor + ZIP_CENTRAL_VERSION_NEEDED),
		readLe16(data, cursor + ZIP_CENTRAL_FLAGS_OFFSET),
		readLe16(data, cursor + ZIP_CENTRAL_COMPRESSION_METHOD),
		readLe32(data, cursor + ZIP_CENTRAL_CRC32),
		readLe32(data, cursor + ZIP_CENTRAL_COMPRESSED_SIZE),
		readLe32(data, cursor + ZIP_CENTRAL_UNCOMPRESSED_SIZE),
		readLe32(data, cursor + ZIP_CENTRAL_EXTERNAL_ATTRIBUTES),
		h.local_header_offset,
		std::string_view(reinterpret_cast<const char*>(data.data() + name_start), h.name_length),
		data.subspan(name_start + h.name_length, h.extra_length),
		h.record_size,
	};
}

[[nodiscard]] bool endsWithInfoZipVersionSuffix(std::string_view name) noexcept {
	const std::string_view base = pathBasename(name);
	const std::size_t p = base.find_last_not_of("0123456789");
	return p != std::string_view::npos && p + 1 < base.size() && base[p] == ';';
}

void validateCentralEntryMetadata(const CentralEntryMetadata& e, ArchiveEntryTracking& t) {
	if (e.local_header_offset == UINT32_MAX) {
		failText("Archive File Error: ZIP64 local-header offset is not supported on entry ", e.entry_number, ".");
	}
	const bool is_ascii = validateEntryName(
		e.name, "Archive File Error: Entry", "Archive Security Error: Unsafe archive entry path detected", e.entry_number);
	std::string_view name = e.name;
	const bool is_dir = name.ends_with('/');
	if (is_dir) name.remove_suffix(1);
	foldNameForCollisionCheck(name, t.folded, is_ascii, e.flags, e.entry_number);
	if (endsWithInfoZipVersionSuffix(e.name)) {
		failText("Archive Security Error: Archive entry ", e.entry_number,
			" name carries an Info-ZIP version suffix that would be stripped on extraction: \"",
			sanitizeForDisplay(e.name), "\".");
	}
	validateZipExtraFields(e.extra, "central-directory", e.entry_number);
	const uint8_t spec_ver = static_cast<uint8_t>(e.version_needed & 0xFFu);
	if (spec_ver > MAX_SUPPORTED_ZIP_VERSION_NEEDED) {
		failText("Archive File Error: Unsupported ZIP version needed to extract (",
			static_cast<unsigned>(spec_ver / 10u), ".", static_cast<unsigned>(spec_ver % 10u),
			") on entry ", e.entry_number, ". Only ZIP versions up to 2.0 are supported.");
	}
	if (e.compression_method != 0 && e.compression_method != 8) {
		failText("Archive File Error: Unsupported ZIP compression method ", e.compression_method,
			" on entry ", e.entry_number, ".");
	}
	validateEntryAttributes(e.flags, e.compression_method, e.external_attributes, e.name, e.entry_number);

	if (e.compressed_size == UINT32_MAX || e.uncompressed_size == UINT32_MAX) {
		failText("Archive File Error: ZIP64 size metadata is not supported for entry ", e.entry_number, ".");
	}
	if (is_dir) {
		if (e.uncompressed_size != 0) {
			failText("Archive File Error: Directory entry ", e.entry_number, " has non-zero uncompressed size.");
		}
	} else {
		if (static_cast<std::uint64_t>(e.uncompressed_size) > MAX_TOTAL_UNCOMPRESSED_SIZE
			|| t.total_declared_uncompressed > MAX_TOTAL_UNCOMPRESSED_SIZE - static_cast<std::uint64_t>(e.uncompressed_size)) {
			fail("Archive Security Error: Total uncompressed archive size exceeds the safety limit.");
		}
		t.total_declared_uncompressed += e.uncompressed_size;
	}
	t.paths.insert(e.name, e.entry_number, t.folded);
}

void validateLocalEntryForCentralEntry(
	std::span<const Byte> data, std::size_t central_start, const CentralEntryMetadata& e,
	std::vector<LocalEntrySpan>& spans, std::vector<PendingPayload>& pending) {
	const std::size_t lh_start = checkedAdd(
		ZIP_WRAP_PREFIX_SIZE, e.local_header_offset, "Archive File Error: Local file header offset overflow.");
	if (lh_start >= central_start) fail("Archive File Error: Local file header points inside the central directory.");
	assert(central_start <= data.size());
	if (LOCAL_RECORD_MIN_SIZE > central_start - lh_start) fail("Archive File Error: Truncated local file header.");
	if (!hasLe32Signature(data, lh_start, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
		failText("Archive File Error: Invalid local file header signature for entry ", e.entry_number, ".");
	}

	const std::size_t name_len = readLe16(data, lh_start + 26);
	const std::size_t extra_len = readLe16(data, lh_start + 28);
	const std::size_t name_start = checkedAdd(lh_start, LOCAL_RECORD_MIN_SIZE, "Archive File Error: Local filename offset overflow.");
	const std::size_t extra_start = checkedAdd(name_start, name_len, "Archive File Error: Local filename length overflow.");
	const std::size_t lh_end = checkedAdd(extra_start, extra_len, "Archive File Error: Local header extra-field length overflow.");
	if (lh_end > central_start) fail("Archive File Error: Local file header extends into the central directory.");

	const std::string_view local_name(reinterpret_cast<const char*>(data.data() + name_start), name_len);
	const bool names_differ = local_name != e.name;
	if (names_differ) {
		(void)validateEntryName(local_name, "Archive File Error: Local entry",
			"Archive Security Error: Unsafe local archive entry path detected", e.entry_number);
	}
	validateZipExtraFields(data.subspan(extra_start, extra_len), "local-header", e.entry_number);
	if (names_differ) {
		failText("Archive Security Error: Local and central directory names differ for entry ", e.entry_number, ".");
	}
	validateLocalEntryPayload(data, lh_start, lh_end, central_start, e, spans, pending);
}

struct ValidatedArchiveSummary {
	std::string first_filename;
	std::size_t first_local_offset = std::numeric_limits<std::size_t>::max();
	bool has_jar_manifest = false;
	std::vector<VerifiedStoredSpan> verified_stored_spans;
};

[[nodiscard]] ValidatedArchiveSummary validateAndSummarizeArchive(std::span<const Byte> archive_data) {
	const ZipCentralDirectory cd = readZipCentralDirectory(
		archive_data, ZIP_WRAP_PREFIX_SIZE, archive_data.size() - ZIP_WRAP_TRAILER_SIZE, "Archive File Error");
	validateZipCommentLength(cd.eocd_comment_length, "Archive File Error");

	std::size_t cursor = cd.start;
	ArchiveEntryTracking tracking;
	tracking.reserve(cd.total_records);
	ValidatedArchiveSummary summary;

	for (uint16_t i = 0; i < cd.total_records; ++i) {
		const CentralEntryMetadata e = readCentralEntryMetadata(archive_data, cursor, cd.eocd_index, i + 1);
		validateCentralEntryMetadata(e, tracking);
		validateLocalEntryForCentralEntry(archive_data, cd.start, e, tracking.local_spans, tracking.pending_payloads);
		if (e.local_header_offset < summary.first_local_offset) {
			summary.first_local_offset = e.local_header_offset;
			summary.first_filename = e.name;
		}
		if (e.name == "META-INF/MANIFEST.MF"sv) summary.has_jar_manifest = true;
		cursor = checkedAdd(cursor, e.record_size, "Archive File Error: Central directory cursor overflow.");
	}
	if (cursor != cd.eocd_index) fail("Archive File Error: Central directory size does not match parsed records.");

	tracking.paths.check();
	validateLocalEntrySpans(tracking.local_spans, cd.start);
	verifyPendingPayloads(tracking.pending_payloads);

	for (const PendingPayload& p : tracking.pending_payloads) {
		if (p.compression_method == 0 && p.compressed.size() >= 1024 * 1024) {
			summary.verified_stored_spans.push_back({p.compressed_offset, p.compressed.size(), p.crc32});
		}
	}
	std::sort(summary.verified_stored_spans.begin(), summary.verified_stored_spans.end(),
		[](const VerifiedStoredSpan& a, const VerifiedStoredSpan& b) static noexcept { return a.begin < b.begin; });
	return summary;
}

} // anonymous namespace

ArchiveMetadata analyzeArchive(std::span<const Byte> archive_data, bool is_zip_file) {
	ValidatedArchiveSummary summary = validateAndSummarizeArchive(archive_data);
	ArchiveMetadata meta{FileType::UNKNOWN_FILE_TYPE, std::move(summary.first_filename), std::move(summary.verified_stored_spans)};
	const std::string_view filename = meta.first_filename;

	if (!is_zip_file) {
		if (!summary.has_jar_manifest) fail("File Type Error: Archive does not appear to be a valid JAR file.");
		meta.file_type = FileType::JAR;
		return meta;
	}
	if (hasNonAsciiByte(filename)) {
		fail("File Error:\n\nThe first file within the archive is launched by the extraction script,\n"
			 "so its path must contain ASCII characters only. Rename it and try again.");
	}
	if (filename.size() < 4) {
		fail("File Error:\n\nName length of first file within archive is too short.\n"
			 "Increase length (minimum 4 characters). Make sure it has a valid extension.");
	}
	if (filename.back() == '/') {
		meta.file_type = FileType::FOLDER;
		return meta;
	}
	const std::string_view ext = pathExtension(filename);
	if (ext.empty()) {
		meta.file_type = FileType::LINUX_EXECUTABLE;
		return meta;
	}
	const auto matches = [suf = ext.substr(1)](std::string_view candidate) { return equalsIgnoreAsciiCase(candidate, suf); };
	if (std::ranges::any_of(MEDIA_EXTENSIONS, matches)) {
		meta.file_type = FileType::VIDEO_AUDIO;
	} else {
		for (const auto& [candidate, type] : OTHER_EXTENSIONS) {
			if (matches(candidate)) { meta.file_type = type; break; }
		}
	}
	return meta;
}

void validateArchiveEntryPaths(std::span<const Byte> archive_data) {
	(void)validateAndSummarizeArchive(archive_data);
}

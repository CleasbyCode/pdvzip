#pragma once

#include "crc32.h"
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

using std::operator""sv;

// Lightweight text-formatting and console-output helpers (binary_utils.cpp),
// avoiding <format>/<print>'s floating-point and Unicode table runtime bloat
// and per-literal-length variadic template explosion.
namespace text_detail {

struct TextArg {
	static constexpr std::size_t TAG_UNSIGNED = ~std::size_t{0};
	static constexpr std::size_t TAG_SIGNED   = ~std::size_t{1};

	union {
		const char* ptr;
		std::uint64_t uval;
		std::int64_t sval;
	};
	std::size_t size_or_tag{0};

	constexpr TextArg(std::string_view sv) noexcept : ptr(sv.data()), size_or_tag(sv.size()) {}
	TextArg(const std::string& s) noexcept : ptr(s.data()), size_or_tag(s.size()) {}
	constexpr TextArg(const char* s) noexcept
		: ptr(s), size_or_tag(s ? std::string_view(s).size() : 0) {}
	TextArg(char) = delete;
	TextArg(bool) = delete;
	template <typename T>
		requires (std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool>)
	constexpr TextArg(T value) noexcept : uval(static_cast<std::uint64_t>(value)), size_or_tag(TAG_UNSIGNED) {}
	template <typename T>
		requires (std::is_integral_v<T> && std::is_signed_v<T> && !std::is_same_v<T, char>)
	constexpr TextArg(T value) noexcept : sval(static_cast<std::int64_t>(value)), size_or_tag(TAG_SIGNED) {}
};

inline constexpr std::size_t TEXT_ARG_COUNT = 7;
[[nodiscard]] std::string concatArgs(std::span<const TextArg, TEXT_ARG_COUNT> args);

} // namespace text_detail

// Joins two to seven text or number arguments.
[[nodiscard]] inline std::string concatText(
	text_detail::TextArg a0, text_detail::TextArg a1, text_detail::TextArg a2 = "",
	text_detail::TextArg a3 = "", text_detail::TextArg a4 = "", text_detail::TextArg a5 = "",
	text_detail::TextArg a6 = "") {
	const text_detail::TextArg args[] = {a0, a1, a2, a3, a4, a5, a6};
	return text_detail::concatArgs(args);
}

void writeStdout(std::string_view text) noexcept;
void writeStderr(std::string_view text) noexcept;
// Flushes stdout and reports any write to it that failed, now or earlier. A
// caller that closed stdout on purpose (>&-) wants no output: not an error.
[[nodiscard]] std::error_code flushStdout() noexcept;

// binary_utils.cpp
// Shared character, POSIX path, and kernel entropy helpers.
[[nodiscard]] constexpr bool isAsciiControl(unsigned char c) noexcept {
	return c < 0x20 || c == 0x7F;
}

[[nodiscard]] constexpr Byte toLowerAscii(unsigned char c) noexcept {
	return (c >= 'A' && c <= 'Z') ? static_cast<Byte>(c - 'A' + 'a') : static_cast<Byte>(c);
}

[[nodiscard]] constexpr bool hasNonAsciiByte(std::string_view value) noexcept {
	for (const char ch : value) {
		if (static_cast<unsigned char>(ch) >= 0x80) {
			return true;
		}
	}
	return false;
}

// Bidirectional formatting characters and the Unicode line separators.
[[nodiscard]] constexpr bool isTextDirectionControlCodePoint(char32_t cp) noexcept {
	return cp == 0x061C
		|| cp == 0x200E || cp == 0x200F
		|| (cp >= 0x2028 && cp <= 0x202E)
		|| (cp >= 0x2066 && cp <= 0x2069);
}

[[nodiscard]] std::string_view pathBasename(std::string_view path) noexcept;
[[nodiscard]] std::string_view pathExtension(std::string_view path) noexcept;
[[nodiscard]] std::uint64_t randomUint64();
[[nodiscard]] bool equalsIgnoreAsciiCase(std::string_view lhs, std::string_view rhs) noexcept;
// value in hexadecimal, zero-padded to min_digits.
[[nodiscard]] std::string toHex(std::uint64_t value, std::size_t min_digits, bool uppercase = false);

// Length of the well-formed UTF-8 sequence starting at text[i] (no overlong
// forms, surrogates or values past U+10FFFF), or 0 if there is none.
[[nodiscard]] std::size_t utf8SequenceLength(std::string_view text, std::size_t i) noexcept;

// Neutralize terminal controls in untrusted text before it is embedded in a
// diagnostic, so a crafted filename, archive entry name or argv[0] cannot
// inject escape sequences into the user's terminal via stderr.
[[nodiscard]] std::string sanitizeForDisplay(std::string_view text);

// sanitizeForDisplay for a whole diagnostic, keeping line breaks.
[[nodiscard]] std::string sanitizeMessageForDisplay(std::string_view message);

// Bytes that can start comments or break bash or CMD parsing, expansion,
// pipelines, or redirection before execution reaches the embedded script.
// They must not appear in the IHDR width, height or CRC, or in the low byte of
// the iCCP length, which bash or CMD skim while reading the PNG as a script.
// (The name predates the CMD cases.)
[[nodiscard]] bool isLinuxProblemMetacharacter(Byte value) noexcept;

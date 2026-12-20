#include "script_builder_internal.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace {

// ============================================================================
// Internal: Shared script fragments and per-type descriptors
// ============================================================================

constexpr auto CRLF = "\r\n"sv;

constexpr auto TOKEN_LINUX_FILENAME_ARG   = "{{LINUX_FILENAME_ARG}}"sv;
constexpr auto TOKEN_WINDOWS_FILENAME_ARG = "{{WINDOWS_FILENAME_ARG}}"sv;
constexpr auto TOKEN_LINUX_ARGS           = "{{LINUX_ARGS}}"sv;
constexpr auto TOKEN_WINDOWS_ARGS         = "{{WINDOWS_ARGS}}"sv;

constexpr auto LINUX_ITEM_ASSIGN = R"(ITEM={{LINUX_FILENAME_ARG}};)"sv;
constexpr auto LINUX_EXTRACT_SETUP =
	R"(SELF=${0##*/};DIR=${SELF%.*};case $DIR in ''|.|..|"$SELF")DIR=${SELF}_files;;esac;PATH_DIR=./$DIR;)"sv;
constexpr auto LINUX_NUL_ASSIGN = R"(NUL=/dev/null;)"sv;
// Extract from the original location before moving the polyglot. On a filename
// collision, keep both the source and the extracted member. Check explicitly
// because mv -n's skip status varies across versions; -nT also protects against
// a destination appearing after the check or being treated as a directory.
// Open the polyglot on fd 3 and pass /proc/self/fd/3 to UnZip (falling back
// to a dash-prefixed path when /proc is unmounted). Using pure POSIX sh keeps
// /bin/sh (dash) and bash working, bypasses Info-ZIP's option parsing on
// leading dashes and its archive-name wildcard globbing ([ * ? \), and closes
// fd 3 when the brace group exits so it is never leaked to the launched payload.
// -V retains version numbers: without it Info-ZIP strips a trailing ";<digits>"
// suffix, so an extracted member would land under a name differing from the one
// validated and launched (archive validation also rejects such names).
// mkdir fails immediately if PATH_DIR already exists, leaving pre-existing
// directories untouched. If unzip fails on a newly created directory, rmdir
// removes it when empty so a retry can proceed; if partial files remain, rmdir
// preserves them and prints a recovery diagnostic while preserving unzip's
// exit status.
constexpr auto LINUX_EXTRACT =
	R"(clear 2>/dev/null;mkdir -m 700 -- "$PATH_DIR"||exit;{ S=/proc/self/fd/3;[ -e $S ]||case $0 in -*)S=./$0;;*)S=$0;;esac;UNZIP= UNZIPOPT= unzip -qoV -d "$PATH_DIR" -- "$S";} 3<"$0"||{ E=$?;rmdir -- "$PATH_DIR" 2>/dev/null||printf '%s\n' "pdvzip: extraction failed; partial files remain in $PATH_DIR. Remove it before retrying." >&2;exit $E;};[ -e "$PATH_DIR/$SELF" ]||[ -L "$PATH_DIR/$SELF" ]||mv -nT -- "$0" "$PATH_DIR/$SELF"||exit;cd "$PATH_DIR"||exit;)"sv;
constexpr auto LINUX_HASH = R"(hash -r;)"sv;

// CMD closes the batch file handle before executing each parsed line.
// WINDOWS_RESTORE moves/renames the polyglot first while setlocal
// DisableDelayedExpansion is still active (protecting '!' in paths even under
// cmd /V:ON), then unwinds the batch context with (goto) 2>nul so CMD never
// reopens the moved file and finishes via %ComSpec% to set the exit status.
// NoDefaultCurrentDirectoryInExePath stops CMD from running a program of the
// same name in the current directory (Downloads, or the extracted archive)
// ahead of the real tar, where or runtime. Set inside setlocal, so it does not
// outlive the script. Archive members are launched by explicit .\ paths, which
// it does not affect.
// where.exe has its own current-directory search, so the runtime checks use
// where $PATH:<name> to look only in PATH, as CMD now does when running it.
constexpr auto WINDOWS_BASE =
	"#&cls&@echo off&setlocal EnableExtensions DisableDelayedExpansion\r\n"
	"set \"ERRORLEVEL=\"\r\n"
	"set \"NoDefaultCurrentDirectoryInExePath=1\"\r\n"sv;
constexpr auto WINDOWS_APP_INIT = "set \"APP=\"\r\n"sv;
constexpr auto WINDOWS_EXTRACT_STEPS =
	"set \"DIR=%~n0\"\r\n"
	"mkdir \".\\%DIR%\"||exit /b\r\n"
	"cd \".\\%DIR%\"||exit /b\r\n"
	"for %%I in (\".\\%~n0.png\") do set \"PDVZIP_RESTORE_TARGET=%%~fI\"\r\n"
	"cls&tar -xf \"%~dpnx0\"\r\n"
	"if not errorlevel 1 goto :PDVZIP_EXTRACTED\r\n"
	"set \"STATUS=%ERRORLEVEL%\"\r\n"
	"cd ..\r\n"
	"rmdir \".\\%DIR%\" 2>nul\r\n"
	"if exist \".\\%DIR%\\\" >&2 echo pdvzip: extraction failed; partial files remain in the extraction folder. Remove it before retrying.\r\n"
	"exit /b %STATUS%\r\n"
	":PDVZIP_EXTRACTED\r\n"sv;
constexpr auto WINDOWS_RESTORE =
	":PDVZIP_RESTORE\r\n"
	"if exist \"%PDVZIP_RESTORE_TARGET%\" (>&2 echo pdvzip: PNG restore target already exists.&exit /b 1)\r\n"
	"move /-Y \"%~f0\" \"%PDVZIP_RESTORE_TARGET%\" <nul >nul&if errorlevel 1 ((goto) 2>nul&\"%ComSpec%\" /d /c exit 1) else ((goto) 2>nul&\"%ComSpec%\" /d /c exit %STATUS%)\r\n"sv;
constexpr auto WINDOWS_JAR_RESTORE =
	":PDVZIP_RESTORE\r\n"
	"if exist \"%~dpn0.png\" (>&2 echo pdvzip: PNG restore target already exists.&exit /b 1)\r\n"
	"ren \"%~f0\" \"%~n0.png\" >nul&if errorlevel 1 ((goto) 2>nul&\"%ComSpec%\" /d /c exit 1) else ((goto) 2>nul&\"%ComSpec%\" /d /c exit %STATUS%)\r\n"sv;

constexpr auto LINUX_RUN_EXECUTABLE_BODY =
	R"(chmod +x -- "$ITEM"||exit;"$ITEM" {{LINUX_ARGS}};exit;)"sv;
constexpr auto LINUX_XDG_OPEN_BODY =
	R"(if command -v xdg-open >/dev/null 2>&1;then clear 2>/dev/null;xdg-open "$ITEM" >/dev/null 2>&1;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required launcher xdg-open was not found.' >&2;exit 127;fi;exit;)"sv;
constexpr auto WINDOWS_START_ITEM_BODY =
	"start \"\" {{WINDOWS_FILENAME_ARG}}\r\n"
	"set \"STATUS=%ERRORLEVEL%\"\r\n"sv;

enum class LinuxMode : Byte {
	extract_item_nul_hash,
	extract_item_hash,
	extract_item,
	extract_no_item,
	jar,
};

enum class WindowsMode : Byte {
	standard,
	powershell,
	jar,
};

struct ScriptSpec {
	LinuxMode linux_mode;
	std::string_view linux_body;
	WindowsMode windows_mode;
	std::string_view windows_body;
};

struct PlaceholderReplacement {
	std::string_view token;
	std::string value;
};

[[nodiscard]] constexpr ScriptSpec getScriptSpec(FileType file_type) noexcept {
	switch (file_type) {
		case FileType::VIDEO_AUDIO:
			return {
				LinuxMode::extract_item_nul_hash,
				R"(if command -v mpv >$NUL 2>&1;then clear 2>$NUL;mpv --quiet --geometry=50%:50% "$ITEM" >$NUL 2>&1;elif command -v vlc >$NUL 2>&1;then clear 2>$NUL;vlc --play-and-exit --no-video-title-show "$ITEM" >$NUL 2>&1;elif command -v firefox >$NUL 2>&1;then clear 2>$NUL;firefox "$ITEM" >$NUL 2>&1;else clear 2>$NUL;printf '%s\n' 'pdvzip: no supported media player (mpv, vlc, firefox) was found.' >&2;exit 127;fi;exit;)"sv,
				WindowsMode::standard,
				WINDOWS_START_ITEM_BODY
			};
		case FileType::PDF:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v evince >/dev/null 2>&1;then clear 2>/dev/null;evince "$ITEM" >/dev/null 2>&1;elif command -v firefox >/dev/null 2>&1;then clear 2>/dev/null;firefox "$ITEM" >/dev/null 2>&1;else clear 2>/dev/null;printf '%s\n' 'pdvzip: no supported PDF viewer (evince, firefox) was found.' >&2;exit 127;fi;exit;)"sv,
				WindowsMode::standard,
				WINDOWS_START_ITEM_BODY
			};
		case FileType::PYTHON:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v python3 >/dev/null 2>&1;then clear 2>/dev/null;python3 "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime python3 was not found.' >&2;exit 127;fi;)"sv,
				WindowsMode::standard,
				"where $PATH:python3 >nul 2>&1\r\n"
				"if errorlevel 1 (>&2 echo pdvzip: required runtime python3 was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"python3 {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::JAVASCRIPT:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v node >/dev/null 2>&1;then clear 2>/dev/null;node "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: Node.js is required to run this script.' >&2;exit 127;fi;)"sv,
				WindowsMode::standard,
				"where $PATH:node >nul 2>&1\r\n"
				"if errorlevel 1 (>&2 echo pdvzip: Node.js is required to run this script.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"node {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::POWERSHELL:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v pwsh >/dev/null 2>&1;then clear 2>/dev/null;pwsh -File "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime pwsh was not found.' >&2;exit 127;fi;)"sv,
				WindowsMode::powershell,
				"where $PATH:pwsh >nul 2>&1\r\n"
				"if not errorlevel 1 set \"APP=pwsh\"\r\n"
				"if not defined APP where $PATH:powershell >nul 2>&1\r\n"
				"if not defined APP if not errorlevel 1 set \"APP=powershell\"\r\n"
				"if not defined APP (>&2 echo pdvzip: required PowerShell runtime was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"%APP% -ExecutionPolicy Bypass -File {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::BASH_SHELL:
			return {
				LinuxMode::extract_item,
				LINUX_RUN_EXECUTABLE_BODY,
				WindowsMode::standard,
				"{{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"
				"cls\r\n"sv
			};
		case FileType::WINDOWS_EXECUTABLE:
			return {
				LinuxMode::extract_no_item,
				R"(clear 2>/dev/null;exit 0;)"sv,
				WindowsMode::standard,
				"{{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"
				"echo.\r\n"sv
			};
		case FileType::FOLDER:
			return {
				LinuxMode::extract_item_hash,
				LINUX_XDG_OPEN_BODY,
				WindowsMode::standard,
				"start \"\" {{WINDOWS_FILENAME_ARG}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"
				"cls\r\n"sv
			};
		case FileType::LINUX_EXECUTABLE:
			return {
				LinuxMode::extract_item,
				LINUX_RUN_EXECUTABLE_BODY,
				WindowsMode::standard,
				"cls\r\n"
				"set \"STATUS=0\"\r\n"sv
			};
		case FileType::JAR:
			return {
				LinuxMode::jar,
				R"(clear 2>/dev/null;hash -r;if command -v java >/dev/null 2>&1;then clear 2>/dev/null;java -jar "$0" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime java was not found.' >&2;exit 127;fi;)"sv,
				WindowsMode::jar,
				"where $PATH:java >nul 2>&1\r\n"
				"if errorlevel 1 (>&2 echo pdvzip: required runtime java was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"java -jar \"%~dpnx0\" {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::UNKNOWN_FILE_TYPE:
		default:
			return {
				LinuxMode::extract_item_hash,
				LINUX_XDG_OPEN_BODY,
				WindowsMode::standard,
				"start \"\" {{WINDOWS_FILENAME_ARG}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"
				"echo.\r\n"sv
			};
	}
}

void validateScriptInput(std::string_view value, std::string_view field_name) {
	const bool has_control_char = std::ranges::any_of(value, [](unsigned char c) static {
		return std::iscntrl(c) != 0;
	});
	if (has_control_char) {
		throw std::runtime_error(concatText(
			"Arguments Error: ", field_name, " contains unsupported control characters."));
	}
}

// Windows CMD decodes batch scripts using the console's active OEM code page,
// so non-ASCII UTF-8 bytes embedded in Windows arguments or paths would be
// misread on machines with a different code page. Enforce ASCII-only values
// consistently with first-filename validation in archive_analysis.cpp.
void validateWindowsScriptAscii(std::string_view value, std::string_view field_name) {
	const bool has_non_ascii = std::ranges::any_of(value, [](unsigned char c) static {
		return c >= 0x80;
	});
	if (has_non_ascii) {
		throw std::runtime_error(concatText(
			"Arguments Error: ", field_name,
			" must contain ASCII characters only (Windows CMD decodes batch scripts in the active OEM code page)."));
	}
}

}  // namespace (templates and validation stay internal)

namespace script_builder_internal {

std::vector<std::string> splitPosixArguments(std::string_view input, std::string_view field_name) {
	enum class QuoteState : Byte {
		none,
		single,
		double_quote
	};

	auto syntaxError = [&](std::string_view reason) {
		throw std::runtime_error(concatText(
			"Arguments Error: ", field_name, " ", reason));
	};

	std::vector<std::string> args;
	std::string current;
	QuoteState state = QuoteState::none;
	bool escaped = false;
	bool token_started = false;

	for (char ch : input) {
		if (state == QuoteState::single) {
			if (ch == '\'') {
				state = QuoteState::none;
			} else {
				current.push_back(ch);
			}
			token_started = true;
			continue;
		}

		if (escaped) {
			// Within double quotes, only $, `, ", and backslash are escaped.
			// Keep the backslash before other characters in these single-line
			// arguments; script rendering rejects control characters separately.
			if (state == QuoteState::double_quote
				&& ch != '$' && ch != '`' && ch != '"' && ch != '\\') {
				current.push_back('\\');
			}
			current.push_back(ch);
			escaped = false;
			token_started = true;
			continue;
		}

		if (state == QuoteState::double_quote) {
			if (ch == '"') {
				state = QuoteState::none;
			} else if (ch == '\\') {
				escaped = true;
			} else {
				current.push_back(ch);
			}
			token_started = true;
			continue;
		}

		if (std::isspace(static_cast<unsigned char>(ch))) {
			if (token_started) {
				args.push_back(std::move(current));
				current.clear();
				token_started = false;
			}
			continue;
		}

		switch (ch) {
			case '\\':
				escaped = true;
				token_started = true;
				break;
			case '\'':
				state = QuoteState::single;
				token_started = true;
				break;
			case '"':
				state = QuoteState::double_quote;
				token_started = true;
				break;
			default:
				current.push_back(ch);
				token_started = true;
				break;
		}
	}

	if (escaped) {
		syntaxError("end with an unfinished escape sequence.");
	}
	if (state != QuoteState::none) {
		syntaxError("contain unmatched quotes.");
	}
	if (token_started) {
		args.push_back(std::move(current));
	}

	return args;
}

}  // namespace script_builder_internal

namespace {

[[nodiscard]] std::vector<std::string> splitWindowsArguments(std::string_view input, std::string_view field_name) {
	auto syntaxError = [&](std::string_view reason) {
		throw std::runtime_error(concatText(
			"Arguments Error: ", field_name, " ", reason));
	};

	std::vector<std::string> args;
	std::size_t i = 0;

	while (i < input.size()) {
		while (i < input.size() && std::isspace(static_cast<unsigned char>(input[i]))) {
			++i;
		}
		if (i >= input.size()) {
			break;
		}

		std::string current;
		bool in_quotes = false;
		std::size_t backslashes = 0;

		while (i < input.size()) {
			const char ch = input[i];

			if (ch == '\\') {
				++backslashes;
				++i;
				continue;
			}

			if (ch == '"') {
				if ((backslashes % 2) == 0) {
					current.append(backslashes / 2, '\\');
					backslashes = 0;

					if (in_quotes && (i + 1) < input.size() && input[i + 1] == '"') {
						current.push_back('"');
						i += 2;
						continue;
					}

					in_quotes = !in_quotes;
					++i;
					continue;
				}

				current.append(backslashes / 2, '\\');
				current.push_back('"');
				backslashes = 0;
				++i;
				continue;
			}

			if (backslashes > 0) {
				current.append(backslashes, '\\');
				backslashes = 0;
			}

			if (!in_quotes && std::isspace(static_cast<unsigned char>(ch))) {
				break;
			}

			current.push_back(ch);
			++i;
		}

		if (backslashes > 0) {
			current.append(backslashes, '\\');
		}
		if (in_quotes) {
			syntaxError("contain unmatched double quotes.");
		}

		args.push_back(std::move(current));

		while (i < input.size() && std::isspace(static_cast<unsigned char>(input[i]))) {
			++i;
		}
	}

	return args;
}

[[nodiscard]] std::string quotePosixArgument(std::string_view arg) {
	std::string out;
	out.reserve(arg.size() + 2);
	out.push_back('\'');

	for (char ch : arg) {
		if (ch == '\'') {
			out.append("'\\''");
		} else {
			out.push_back(ch);
		}
	}

	out.push_back('\'');
	return out;
}

[[nodiscard]] std::string quoteWindowsArgumentForCmd(std::string_view arg) {
	// Backslash does not escape a quote from cmd.exe's command parser.  A
	// CRT-style encoding such as \" therefore lets the quote terminate this
	// argument before metacharacters that follow it.  Keep the encoder's
	// contract deliberately narrow until a CMD-aware literal-quote encoding is
	// available.
	if (arg.contains('"')) {
		throw std::runtime_error(
			"Script Error: Windows command value contains a literal double quote, which cannot be safely "
			"embedded in a Windows command.");
	}
	validateWindowsScriptAscii(arg, "Windows command value");

	std::string out;
	out.reserve(arg.size() * 2 + 2);
	out.push_back('"');

	std::size_t backslashes = 0;
	for (char ch : arg) {
		if (ch == '\\') {
			++backslashes;
			continue;
		}

		if (backslashes > 0) {
			out.append(backslashes, '\\');
			backslashes = 0;
		}

		// Prevent percent-expansion in CMD (including inside quoted args).
		if (ch == '%') {
			out.append("%%");
		} else {
			out.push_back(ch);
		}
	}

	if (backslashes > 0) {
		out.append(backslashes * 2, '\\');
	}

	out.push_back('"');
	return out;
}

using script_builder_internal::splitPosixArguments;

std::string makePosixCommandPath(std::string_view path) {
	if (path.empty()) {
		throw std::runtime_error("Script Error: Archive filename is empty.");
	}

	std::string out("./");
	out.append(path);
	return out;
}

std::string makeWindowsCommandPath(std::string_view path) {
	if (path.empty()) {
		throw std::runtime_error("Script Error: Archive filename is empty.");
	}
	while (path.size() > 1 && path.back() == '/') {
		path.remove_suffix(1);
	}

	std::string out;
	out.reserve(path.size() + 2);
	out.append(".\\");
	for (char ch : path) {
		out.push_back(ch == '/' ? '\\' : ch);
	}
	return out;
}

template <typename SplitFn, typename QuoteFn>
std::string renderArguments(std::string_view raw_args, std::string_view field_name, SplitFn split, QuoteFn quote) {
	return split(raw_args, field_name)
		| std::views::transform(quote)
		| std::views::join_with(' ')
		| std::ranges::to<std::string>();
}

struct ReplacementTable {
	std::array<PlaceholderReplacement, 4> entries{};
	std::size_t count = 0;

	void push(std::string_view token, std::string value) {
		assert(count < entries.size());
		entries[count++] = PlaceholderReplacement{ token, std::move(value) };
	}

	[[nodiscard]] std::span<const PlaceholderReplacement> span() const noexcept {
		return std::span<const PlaceholderReplacement>(entries.data(), count);
	}
};

struct TemplateSegments {
	std::array<std::string_view, 12> parts{};
	std::size_t count = 0;

	void push(std::string_view part) noexcept {
		assert(count < parts.size());
		parts[count++] = part;
	}

	[[nodiscard]] std::span<const std::string_view> span() const noexcept {
		return std::span<const std::string_view>(parts.data(), count);
	}

	[[nodiscard]] bool containsToken(std::string_view token) const noexcept {
		return std::ranges::any_of(span(), [token](std::string_view part) {
			return part.contains(token);
		});
	}

	[[nodiscard]] std::size_t totalLength() const noexcept {
		std::size_t total = 0;
		for (const std::string_view part : span()) {
			total += part.size();
		}
		return total;
	}
};

[[nodiscard]] TemplateSegments collectTemplateSegments(const ScriptSpec& spec) noexcept {
	TemplateSegments segments;
	switch (spec.linux_mode) {
		case LinuxMode::extract_item_nul_hash:
			segments.push(LINUX_ITEM_ASSIGN);
			segments.push(LINUX_EXTRACT_SETUP);
			segments.push(LINUX_NUL_ASSIGN);
			segments.push(LINUX_EXTRACT);
			segments.push(LINUX_HASH);
			break;
		case LinuxMode::extract_item_hash:
			segments.push(LINUX_ITEM_ASSIGN);
			segments.push(LINUX_EXTRACT_SETUP);
			segments.push(LINUX_EXTRACT);
			segments.push(LINUX_HASH);
			break;
		case LinuxMode::extract_item:
			segments.push(LINUX_ITEM_ASSIGN);
			segments.push(LINUX_EXTRACT_SETUP);
			segments.push(LINUX_EXTRACT);
			break;
		case LinuxMode::extract_no_item:
			segments.push(LINUX_EXTRACT_SETUP);
			segments.push(LINUX_EXTRACT);
			break;
		case LinuxMode::jar:
			break;
	}
	segments.push(spec.linux_body);
	segments.push(CRLF);
	segments.push(WINDOWS_BASE);
	switch (spec.windows_mode) {
		case WindowsMode::standard:
			segments.push(WINDOWS_EXTRACT_STEPS);
			segments.push(spec.windows_body);
			segments.push(WINDOWS_RESTORE);
			break;
		case WindowsMode::powershell:
			segments.push(WINDOWS_APP_INIT);
			segments.push(WINDOWS_EXTRACT_STEPS);
			segments.push(spec.windows_body);
			segments.push(WINDOWS_RESTORE);
			break;
		case WindowsMode::jar:
			segments.push(spec.windows_body);
			segments.push(WINDOWS_JAR_RESTORE);
			break;
	}
	return segments;
}

// Single pass over static template segments only: replacement values are
// appended verbatim and never rescanned, so user input cannot form a placeholder.
void appendRenderedSegment(
	std::string& rendered,
	std::string_view segment,
	std::span<const PlaceholderReplacement> replacements) {
	std::size_t position = 0;
	while (position < segment.size()) {
		const std::size_t marker = segment.find("{{", position);
		if (marker == std::string_view::npos) {
			rendered.append(segment.substr(position));
			break;
		}

		rendered.append(segment.substr(position, marker - position));

		bool matched = false;
		for (const PlaceholderReplacement& replacement : replacements) {
			if (segment.substr(marker, replacement.token.size()) == replacement.token) {
				rendered.append(replacement.value);
				position = marker + replacement.token.size();
				matched = true;
				break;
			}
		}

		if (!matched) {
			throw std::runtime_error("Script Error: Unknown placeholder token in extraction script template.");
		}
	}
}

[[nodiscard]] ReplacementTable makePlaceholderReplacements(
	const TemplateSegments& segments,
	const std::string& first_filename,
	const UserArguments& user_args
) {
	ReplacementTable replacements;

	if (segments.containsToken(TOKEN_LINUX_FILENAME_ARG)) {
		validateScriptInput(first_filename, "Archive filename");
		replacements.push(
			TOKEN_LINUX_FILENAME_ARG,
			quotePosixArgument(makePosixCommandPath(first_filename)));
	}
	if (segments.containsToken(TOKEN_WINDOWS_FILENAME_ARG)) {
		validateScriptInput(first_filename, "Archive filename");
		validateWindowsScriptAscii(first_filename, "Archive filename");
		// quoteWindowsArgumentForCmd() rejects literal double quotes internally, so
		// the converted path is validated there — no separate pre-check needed.
		replacements.push(
			TOKEN_WINDOWS_FILENAME_ARG,
			quoteWindowsArgumentForCmd(makeWindowsCommandPath(first_filename)));
	}
	if (segments.containsToken(TOKEN_LINUX_ARGS)) {
		validateScriptInput(user_args.linux_args, "Linux arguments");
		replacements.push(
			TOKEN_LINUX_ARGS,
			renderArguments(user_args.linux_args, "Linux arguments", splitPosixArguments, quotePosixArgument));
	}
	if (segments.containsToken(TOKEN_WINDOWS_ARGS)) {
		validateScriptInput(user_args.windows_args, "Windows arguments");
		validateWindowsScriptAscii(user_args.windows_args, "Windows arguments");
		replacements.push(
			TOKEN_WINDOWS_ARGS,
			renderArguments(user_args.windows_args, "Windows arguments", splitWindowsArguments, quoteWindowsArgumentForCmd));
	}

	return replacements;
}

}  // namespace

namespace script_builder_internal {

std::string buildScriptText(
	FileType file_type,
	const std::string& first_filename,
	const UserArguments& user_args) {

	const TemplateSegments segments = collectTemplateSegments(getScriptSpec(file_type));
	const ReplacementTable replacements = makePlaceholderReplacements(segments, first_filename, user_args);

	std::string rendered;
	rendered.reserve(segments.totalLength() + 256);
	for (const std::string_view segment : segments.span()) {
		appendRenderedSegment(rendered, segment, replacements.span());
	}
	return rendered;
}

}  // namespace script_builder_internal

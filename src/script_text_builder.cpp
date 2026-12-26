#include "script_builder_internal.h"

#include <algorithm>
#include <array>
#include <cassert>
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
// An archive can record UNIX permissions without owner read access (some tools
// write zero attributes for a UNIX host), and UnZip applies them as they are.
// chmod gives the owner read access back, plus search access to directories, so
// the launched file can be opened. X leaves ordinary files non-executable.
constexpr auto LINUX_EXTRACT =
	R"(clear 2>/dev/null;mkdir -m 700 -- "$PATH_DIR"||exit;{ S=/proc/self/fd/3;[ -e "$S" ]||case $0 in -*)S=./$0;;*)S=$0;;esac;UNZIP= UNZIPOPT= unzip -qoV -d "$PATH_DIR" -- "$S";} 3<"$0"||{ E=$?;rmdir -- "$PATH_DIR" 2>/dev/null||printf '%s\n' "pdvzip: extraction failed; partial files remain in $PATH_DIR. Remove it before retrying." >&2;exit $E;};chmod -R u+rX -- "$PATH_DIR"||exit;[ -e "$PATH_DIR/$SELF" ]||[ -L "$PATH_DIR/$SELF" ]||mv -nT -- "$0" "$PATH_DIR/$SELF"||exit;cd "$PATH_DIR"||exit;)"sv;
constexpr auto LINUX_HASH = R"(hash -r;)"sv;

// CMD closes the batch file handle before executing each parsed line.
// WINDOWS_RESTORE moves/renames the polyglot first while setlocal
// DisableDelayedExpansion is still active (protecting '!' in paths even under
// cmd /V:ON), then unwinds the batch context with (goto) 2>nul so CMD never
// reopens the moved file and finishes via %ComSpec% to set the exit status.
// Start WINDOWS_BASE exclusively with CMD internal commands (never `#`, which
// CMD searches in CWD before NoDefaultCurrentDirectoryInExePath=1 takes effect)
// and disable current-directory executable lookup on the very first line.
// Every Linux script path ends unconditionally in exit before this line.
// Built-in Windows tools use %SystemRoot%\System32\ explicitly, and runtimes
// specify .exe so .bat/.cmd shims cannot hijack control or re-parse arguments.
constexpr auto WINDOWS_BASE =
	"@echo off&setlocal EnableExtensions DisableDelayedExpansion&set \"NoDefaultCurrentDirectoryInExePath=1\"&set \"ERRORLEVEL=\"&set \"S=%SystemRoot%\\System32\"&cls\r\n"sv;
constexpr auto WINDOWS_APP_INIT = "set \"APP=\"\r\n"sv;
// "if not errorlevel 1" would also accept a negative status, which is how a
// crashed or interrupted tar ends (0xC0000005, 0xC000013A), so test for 0.
constexpr auto WINDOWS_EXTRACT_STEPS =
	"set \"DIR=%~n0\"\r\n"
	"mkdir \".\\%DIR%\"||exit /b\r\n"
	"cd \".\\%DIR%\"||exit /b\r\n"
	"for %%I in (\".\\%~n0.png\") do set \"PDVZIP_RESTORE_TARGET=%%~fI\"\r\n"
	"\"%S%\\tar.exe\" -xf \"%~dpnx0\"\r\n"
	"if \"%ERRORLEVEL%\"==\"0\" goto :PDVZIP_EXTRACTED\r\n"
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
	R"(chmod u+x -- "$ITEM"||exit;"$ITEM" {{LINUX_ARGS}};exit;)"sv;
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
				"\"%S%\\where.exe\" $PATH:python3.exe >nul 2>&1\r\n"
				"if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: required runtime python3 was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"python3.exe {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::JAVASCRIPT:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v node >/dev/null 2>&1;then clear 2>/dev/null;node "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: Node.js is required to run this script.' >&2;exit 127;fi;)"sv,
				WindowsMode::standard,
				"\"%S%\\where.exe\" $PATH:node.exe >nul 2>&1\r\n"
				"if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: Node.js is required to run this script.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"node.exe {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\n"
				"set \"STATUS=%ERRORLEVEL%\"\r\n"sv
			};
		case FileType::POWERSHELL:
			return {
				LinuxMode::extract_item_hash,
				R"(if command -v pwsh >/dev/null 2>&1;then clear 2>/dev/null;pwsh -File "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime pwsh was not found.' >&2;exit 127;fi;)"sv,
				WindowsMode::powershell,
				"\"%S%\\where.exe\" $PATH:pwsh.exe >nul 2>&1&&set \"APP=pwsh.exe\"\r\n"
				"if not defined APP (\"%S%\\where.exe\" $PATH:powershell.exe >nul 2>&1&&set \"APP=powershell.exe\")\r\n"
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
				R"(clear 2>/dev/null;hash -r;if command -v java >/dev/null 2>&1;then clear 2>/dev/null;case $0 in [-@]*)J=./$0;;*)J=$0;;esac;java -jar "$J" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime java was not found.' >&2;exit 127;fi;)"sv,
				WindowsMode::jar,
				"\"%S%\\where.exe\" $PATH:java.exe >nul 2>&1\r\n"
				"if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: required runtime java was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
				"java.exe -jar \"%~dpnx0\" {{WINDOWS_ARGS}}\r\n"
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

[[nodiscard]] constexpr bool isAsciiSpace(char ch) noexcept {
	return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' || ch == '\r';
}

void validateScriptInput(std::string_view value, std::string_view field_name) {
	const bool has_control_char = std::ranges::any_of(value, [](unsigned char c) static {
		return isAsciiControl(c);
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
	if (hasNonAsciiByte(value)) {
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

		if (isAsciiSpace(ch)) {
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
		while (i < input.size() && isAsciiSpace(input[i])) {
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

			if (!in_quotes && isAsciiSpace(ch)) {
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

		while (i < input.size() && isAsciiSpace(input[i])) {
			++i;
		}
	}

	return args;
}

// CMD reads the Linux script too, on its REM line, and expands % there first: a
// "%~" that names no batch parameter stops the whole launcher. Closing and
// reopening the quotes after each % means nothing to the shell and leaves CMD
// no such sequence.
[[nodiscard]] std::string quotePosixArgument(std::string_view arg) {
	std::string out;
	out.reserve(arg.size() + 2);
	out.push_back('\'');

	for (char ch : arg) {
		if (ch == '\'') {
			out.append("'\\''");
		} else if (ch == '%') {
			out.append("%''");
		} else {
			out.push_back(ch);
		}
	}

	out.push_back('\'');
	return out;
}

// arg must already have passed validateWindowsScriptAscii().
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

using SplitFn = std::vector<std::string>(*)(std::string_view, std::string_view);
using QuoteFn = std::string(*)(std::string_view);

std::string renderArguments(std::string_view raw_args, std::string_view field_name, SplitFn split, QuoteFn quote) {
	std::string result;
	for (const auto& arg : split(raw_args, field_name)) {
		if (!result.empty()) result.push_back(' ');
		result += quote(arg);
	}
	return result;
}

constexpr std::array<std::string_view, 4> PLACEHOLDER_TOKENS = {
	TOKEN_LINUX_FILENAME_ARG,
	TOKEN_WINDOWS_FILENAME_ARG,
	TOKEN_LINUX_ARGS,
	TOKEN_WINDOWS_ARGS,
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
};

[[nodiscard]] TemplateSegments collectTemplateSegments(const ScriptSpec& spec) noexcept {
	TemplateSegments segments;
	if (spec.linux_mode != LinuxMode::jar) {
		if (spec.linux_mode != LinuxMode::extract_no_item) {
			segments.push(LINUX_ITEM_ASSIGN);
		}
		segments.push(LINUX_EXTRACT_SETUP);
		if (spec.linux_mode == LinuxMode::extract_item_nul_hash) {
			segments.push(LINUX_NUL_ASSIGN);
		}
		segments.push(LINUX_EXTRACT);
		if (spec.linux_mode == LinuxMode::extract_item_nul_hash || spec.linux_mode == LinuxMode::extract_item_hash) {
			segments.push(LINUX_HASH);
		}
	}
	segments.push(spec.linux_body);
	segments.push(CRLF);
	segments.push(WINDOWS_BASE);
	if (spec.windows_mode == WindowsMode::powershell) {
		segments.push(WINDOWS_APP_INIT);
	}
	if (spec.windows_mode != WindowsMode::jar) {
		segments.push(WINDOWS_EXTRACT_STEPS);
	}
	segments.push(spec.windows_body);
	segments.push(spec.windows_mode == WindowsMode::jar ? WINDOWS_JAR_RESTORE : WINDOWS_RESTORE);
	return segments;
}

}  // namespace

namespace script_builder_internal {

std::string buildScriptText(
	FileType file_type,
	const std::string& first_filename,
	const UserArguments& user_args) {

	const TemplateSegments segments = collectTemplateSegments(getScriptSpec(file_type));
	validateScriptInput(first_filename, "Archive filename");

	std::array<std::string, 4> values{};
	std::array<bool, 4> prepared{};
	auto resolveToken = [&](std::size_t index) -> std::string_view {
		if (!prepared[index]) {
			switch (index) {
				case 0:
					values[0] = quotePosixArgument(makePosixCommandPath(first_filename));
					break;
				case 1:
					validateWindowsScriptAscii(first_filename, "Archive filename");
					values[1] = quoteWindowsArgumentForCmd(makeWindowsCommandPath(first_filename));
					break;
				case 2:
					validateScriptInput(user_args.linux_args, "Linux arguments");
					values[2] = renderArguments(user_args.linux_args, "Linux arguments", splitPosixArguments, quotePosixArgument);
					break;
				case 3:
					validateScriptInput(user_args.windows_args, "Windows arguments");
					validateWindowsScriptAscii(user_args.windows_args, "Windows arguments");
					values[3] = renderArguments(user_args.windows_args, "Windows arguments", splitWindowsArguments, quoteWindowsArgumentForCmd);
					break;
				default:
					assert(false);
					break;
			}
			prepared[index] = true;
		}
		return values[index];
	};

	std::size_t estimated = 256;
	for (const std::string_view segment : segments.span()) {
		estimated += segment.size();
	}
	std::string rendered;
	rendered.reserve(estimated);

	// Single pass over static template segments only: replacement values are
	// appended verbatim and never rescanned, so user input cannot form a placeholder.
	for (const std::string_view segment : segments.span()) {
		std::size_t position = 0;
		while (position < segment.size()) {
			const std::size_t marker = segment.find("{{", position);
			if (marker == std::string_view::npos) {
				rendered.append(segment.substr(position));
				break;
			}
			rendered.append(segment.substr(position, marker - position));

			bool matched = false;
			for (std::size_t idx = 0; idx < PLACEHOLDER_TOKENS.size(); ++idx) {
				if (segment.substr(marker).starts_with(PLACEHOLDER_TOKENS[idx])) {
					rendered.append(resolveToken(idx));
					position = marker + PLACEHOLDER_TOKENS[idx].size();
					matched = true;
					break;
				}
			}
			assert(matched);
			if (!matched) {
				break;
			}
		}
	}
	return rendered;
}

}  // namespace script_builder_internal

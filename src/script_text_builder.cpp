#include "script_builder_internal.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <utility>

namespace {

constexpr auto CRLF = "\r\n"sv;
constexpr std::array<std::string_view, 4> PLACEHOLDER_TOKENS = {
	"{{LINUX_FILENAME_ARG}}"sv,
	"{{WINDOWS_FILENAME_ARG}}"sv,
	"{{LINUX_ARGS}}"sv,
	"{{WINDOWS_ARGS}}"sv,
};

constexpr auto LINUX_ITEM_ASSIGN = R"(ITEM={{LINUX_FILENAME_ARG}};)"sv;
constexpr auto LINUX_EXTRACT_SETUP =
	R"(SELF=${0##*/};DIR=${SELF%.*};case $DIR in ''|.|..|"$SELF")DIR=${SELF}_files;;esac;PATH_DIR=./$DIR;)"sv;
constexpr auto LINUX_NUL_ASSIGN = R"(NUL=/dev/null;)"sv;
constexpr auto LINUX_EXTRACT =
	R"(clear 2>/dev/null;mkdir -m 700 -- "$PATH_DIR"||exit;{ S=/proc/self/fd/3;[ -e "$S" ]||case $0 in -*)S=./$0;;*)S=$0;;esac;UNZIP= UNZIPOPT= unzip -qoV -d "$PATH_DIR" -- "$S";} 3<"$0"||{ E=$?;rmdir -- "$PATH_DIR" 2>/dev/null||printf '%s\n' "pdvzip: extraction failed; partial files remain in $PATH_DIR. Remove it before retrying." >&2;exit $E;};chmod -R u+rX -- "$PATH_DIR"||exit;[ -e "$PATH_DIR/$SELF" ]||[ -L "$PATH_DIR/$SELF" ]||mv -nT -- "$0" "$PATH_DIR/$SELF"||exit;cd "$PATH_DIR"||exit;)"sv;
constexpr auto LINUX_HASH = R"(hash -r;)"sv;

constexpr auto WINDOWS_BASE =
	"@echo off&setlocal EnableExtensions DisableDelayedExpansion&set \"NoDefaultCurrentDirectoryInExePath=1\"&set \"ERRORLEVEL=\"&set \"S=%SystemRoot%\\System32\"&cls\r\n"sv;
constexpr auto WINDOWS_APP_INIT = "set \"APP=\"\r\n"sv;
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

constexpr auto LINUX_RUN_EXECUTABLE_BODY = R"(chmod u+x -- "$ITEM"||exit;"$ITEM" {{LINUX_ARGS}};exit;)"sv;
constexpr auto LINUX_XDG_OPEN_BODY =
	R"(if command -v xdg-open >/dev/null 2>&1;then clear 2>/dev/null;xdg-open "$ITEM" >/dev/null 2>&1;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required launcher xdg-open was not found.' >&2;exit 127;fi;exit;)"sv;
constexpr auto WINDOWS_START_ITEM_BODY = "start \"\" {{WINDOWS_FILENAME_ARG}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\n"sv;

enum class LinuxMode : Byte { extract_item_nul_hash, extract_item_hash, extract_item, extract_no_item, jar };
enum class WindowsMode : Byte { standard, powershell, jar };

struct ScriptSpec {
	LinuxMode linux_mode;
	std::string_view linux_body;
	WindowsMode windows_mode;
	std::string_view windows_body;
};

// Order matches FileType enumerators (0..10).
constexpr std::array<ScriptSpec, 11> SCRIPT_SPECS = {{
	// VIDEO_AUDIO
	{LinuxMode::extract_item_nul_hash,
	 R"(if command -v mpv >$NUL 2>&1;then clear 2>$NUL;mpv --quiet --geometry=50%:50% "$ITEM" >$NUL 2>&1;elif command -v vlc >$NUL 2>&1;then clear 2>$NUL;vlc --play-and-exit --no-video-title-show "$ITEM" >$NUL 2>&1;elif command -v firefox >$NUL 2>&1;then clear 2>$NUL;firefox "$ITEM" >$NUL 2>&1;else clear 2>$NUL;printf '%s\n' 'pdvzip: no supported media player (mpv, vlc, firefox) was found.' >&2;exit 127;fi;exit;)"sv,
	 WindowsMode::standard, WINDOWS_START_ITEM_BODY},
	// PDF
	{LinuxMode::extract_item_hash,
	 R"(if command -v evince >/dev/null 2>&1;then clear 2>/dev/null;evince "$ITEM" >/dev/null 2>&1;elif command -v firefox >/dev/null 2>&1;then clear 2>/dev/null;firefox "$ITEM" >/dev/null 2>&1;else clear 2>/dev/null;printf '%s\n' 'pdvzip: no supported PDF viewer (evince, firefox) was found.' >&2;exit 127;fi;exit;)"sv,
	 WindowsMode::standard, WINDOWS_START_ITEM_BODY},
	// PYTHON
	{LinuxMode::extract_item_hash,
	 R"(if command -v python3 >/dev/null 2>&1;then clear 2>/dev/null;python3 "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime python3 was not found.' >&2;exit 127;fi;)"sv,
	 WindowsMode::standard,
	 "\"%S%\\where.exe\" $PATH:python3.exe >nul 2>&1\r\n"
	 "if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: required runtime python3 was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
	 "python3.exe {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\n"sv},
	// JAVASCRIPT
	{LinuxMode::extract_item_hash,
	 R"(if command -v node >/dev/null 2>&1;then clear 2>/dev/null;node "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: Node.js is required to run this script.' >&2;exit 127;fi;)"sv,
	 WindowsMode::standard,
	 "\"%S%\\where.exe\" $PATH:node.exe >nul 2>&1\r\n"
	 "if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: Node.js is required to run this script.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
	 "node.exe {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\n"sv},
	// POWERSHELL
	{LinuxMode::extract_item_hash,
	 R"(if command -v pwsh >/dev/null 2>&1;then clear 2>/dev/null;pwsh -File "$ITEM" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime pwsh was not found.' >&2;exit 127;fi;)"sv,
	 WindowsMode::powershell,
	 "\"%S%\\where.exe\" $PATH:pwsh.exe >nul 2>&1&&set \"APP=pwsh.exe\"\r\n"
	 "if not defined APP (\"%S%\\where.exe\" $PATH:powershell.exe >nul 2>&1&&set \"APP=powershell.exe\")\r\n"
	 "if not defined APP (>&2 echo pdvzip: required PowerShell runtime was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
	 "%APP% -ExecutionPolicy Bypass -File {{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\n"sv},
	// BASH_SHELL
	{LinuxMode::extract_item, LINUX_RUN_EXECUTABLE_BODY,
	 WindowsMode::standard, "{{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\ncls\r\n"sv},
	// WINDOWS_EXECUTABLE
	{LinuxMode::extract_no_item, R"(clear 2>/dev/null;exit 0;)"sv,
	 WindowsMode::standard, "{{WINDOWS_FILENAME_ARG}} {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\necho.\r\n"sv},
	// UNKNOWN_FILE_TYPE
	{LinuxMode::extract_item_hash, LINUX_XDG_OPEN_BODY,
	 WindowsMode::standard, "start \"\" {{WINDOWS_FILENAME_ARG}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\necho.\r\n"sv},
	// FOLDER
	{LinuxMode::extract_item_hash, LINUX_XDG_OPEN_BODY,
	 WindowsMode::standard, "start \"\" {{WINDOWS_FILENAME_ARG}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\ncls\r\n"sv},
	// LINUX_EXECUTABLE
	{LinuxMode::extract_item, LINUX_RUN_EXECUTABLE_BODY,
	 WindowsMode::standard, "cls\r\nset \"STATUS=0\"\r\n"sv},
	// JAR
	{LinuxMode::jar,
	 R"(clear 2>/dev/null;hash -r;if command -v java >/dev/null 2>&1;then clear 2>/dev/null;case $0 in [-@]*)J=./$0;;*)J=$0;;esac;java -jar "$J" {{LINUX_ARGS}};exit;else clear 2>/dev/null;printf '%s\n' 'pdvzip: required runtime java was not found.' >&2;exit 127;fi;)"sv,
	 WindowsMode::jar,
	 "\"%S%\\where.exe\" $PATH:java.exe >nul 2>&1\r\n"
	 "if not \"%ERRORLEVEL%\"==\"0\" (>&2 echo pdvzip: required runtime java was not found.&set \"STATUS=127\"&goto :PDVZIP_RESTORE)\r\n"
	 "java.exe -jar \"%~dpnx0\" {{WINDOWS_ARGS}}\r\nset \"STATUS=%ERRORLEVEL%\"\r\n"sv},
}};

static_assert(static_cast<std::size_t>(FileType::VIDEO_AUDIO) == 0 && static_cast<std::size_t>(FileType::JAR) == 10);

[[nodiscard]] constexpr bool isAsciiSpace(char ch) noexcept {
	return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' || ch == '\r';
}

void validateScriptInput(std::string_view value, std::string_view field) {
	if (std::ranges::any_of(value, [](unsigned char c) static noexcept { return isAsciiControl(c); })) {
		failText("Arguments Error: ", field, " contains unsupported control characters.");
	}
}

void validateWindowsScriptAscii(std::string_view value, std::string_view field) {
	if (hasNonAsciiByte(value)) {
		failText("Arguments Error: ", field,
			" must contain ASCII characters only (Windows CMD decodes batch scripts in the active OEM code page).");
	}
}

[[nodiscard]] std::vector<std::string> splitWindowsArguments(std::string_view input, std::string_view field) {
	std::vector<std::string> args;
	std::size_t i = 0;
	while (i < input.size()) {
		while (i < input.size() && isAsciiSpace(input[i])) ++i;
		if (i >= input.size()) break;
		std::string cur;
		bool in_quotes = false;
		std::size_t bs = 0;
		while (i < input.size()) {
			const char ch = input[i];
			if (ch == '\\') { ++bs; ++i; continue; }
			if (ch == '"') {
				cur.append(bs / 2, '\\');
				const bool odd = (bs & 1) != 0;
				bs = 0;
				if (odd) { cur.push_back('"'); ++i; continue; }
				if (in_quotes && i + 1 < input.size() && input[i + 1] == '"') { cur.push_back('"'); i += 2; continue; }
				in_quotes = !in_quotes;
				++i;
				continue;
			}
			if (bs) { cur.append(bs, '\\'); bs = 0; }
			if (!in_quotes && isAsciiSpace(ch)) break;
			cur.push_back(ch);
			++i;
		}
		if (bs) cur.append(bs, '\\');
		if (in_quotes) failText("Arguments Error: ", field, " contain unmatched double quotes.");
		args.push_back(std::move(cur));
	}
	return args;
}

[[nodiscard]] std::string quotePosixArgument(std::string_view arg) {
	std::string out;
	out.reserve(arg.size() + 2);
	out.push_back('\'');
	for (char ch : arg) {
		if (ch == '\'') out.append("'\\''");
		else if (ch == '%') out.append("%''");
		else out.push_back(ch);
	}
	out.push_back('\'');
	return out;
}

[[nodiscard]] std::string quoteWindowsArgumentForCmd(std::string_view arg) {
	if (arg.contains('"')) {
		fail("Script Error: Windows command value contains a literal double quote, which cannot be safely "
			 "embedded in a Windows command.");
	}
	std::string out;
	out.reserve(arg.size() * 2 + 2);
	out.push_back('"');
	std::size_t bs = 0;
	for (char ch : arg) {
		if (ch == '\\') { ++bs; continue; }
		if (bs) { out.append(bs, '\\'); bs = 0; }
		if (ch == '%') out.append("%%");
		else out.push_back(ch);
	}
	if (bs) out.append(bs * 2, '\\');
	out.push_back('"');
	return out;
}

[[nodiscard]] std::string makeWindowsCommandPath(std::string_view path) {
	if (path.empty()) fail("Script Error: Archive filename is empty.");
	while (path.size() > 1 && path.back() == '/') path.remove_suffix(1);
	std::string out(".\\");
	out.reserve(path.size() + 2);
	for (char ch : path) out.push_back(ch == '/' ? '\\' : ch);
	return out;
}

template <typename SplitFn, typename QuoteFn>
std::string renderArguments(std::string_view raw, std::string_view field, SplitFn split, QuoteFn quote) {
	std::string out;
	for (const auto& arg : split(raw, field)) {
		if (!out.empty()) out.push_back(' ');
		out += quote(arg);
	}
	return out;
}

}  // namespace

namespace script_builder_internal {

std::vector<std::string> splitPosixArguments(std::string_view input, std::string_view field) {
	enum class Q : Byte { none, single, dbl };
	std::vector<std::string> args;
	std::string cur;
	Q state = Q::none;
	bool esc = false, started = false;

	for (char ch : input) {
		if (state == Q::single) {
			if (ch == '\'') state = Q::none;
			else cur.push_back(ch);
			started = true;
			continue;
		}
		if (esc) {
			if (state == Q::dbl && ch != '$' && ch != '`' && ch != '"' && ch != '\\') cur.push_back('\\');
			cur.push_back(ch);
			esc = false;
			started = true;
			continue;
		}
		if (state == Q::dbl) {
			if (ch == '"') state = Q::none;
			else if (ch == '\\') esc = true;
			else cur.push_back(ch);
			started = true;
			continue;
		}
		if (isAsciiSpace(ch)) {
			if (started) { args.push_back(std::move(cur)); cur.clear(); started = false; }
			continue;
		}
		started = true;
		if (ch == '\\') esc = true;
		else if (ch == '\'') state = Q::single;
		else if (ch == '"') state = Q::dbl;
		else cur.push_back(ch);
	}
	if (esc) failText("Arguments Error: ", field, " end with an unfinished escape sequence.");
	if (state != Q::none) failText("Arguments Error: ", field, " contain unmatched quotes.");
	if (started) args.push_back(std::move(cur));
	return args;
}

std::string buildScriptText(
	FileType file_type, const std::string& first_filename, const UserArguments& user_args) {
	const auto idx = static_cast<std::size_t>(file_type);
	const ScriptSpec& spec = SCRIPT_SPECS[idx < SCRIPT_SPECS.size() ? idx : static_cast<std::size_t>(FileType::UNKNOWN_FILE_TYPE)];
	validateScriptInput(first_filename, "Archive filename");

	std::array<std::string_view, 12> segs{};
	std::size_t seg_count = 0;
	const auto push = [&](std::string_view s) { assert(seg_count < segs.size()); segs[seg_count++] = s; };
	if (spec.linux_mode != LinuxMode::jar) {
		if (spec.linux_mode != LinuxMode::extract_no_item) push(LINUX_ITEM_ASSIGN);
		push(LINUX_EXTRACT_SETUP);
		if (spec.linux_mode == LinuxMode::extract_item_nul_hash) push(LINUX_NUL_ASSIGN);
		push(LINUX_EXTRACT);
		if (spec.linux_mode == LinuxMode::extract_item_nul_hash || spec.linux_mode == LinuxMode::extract_item_hash) {
			push(LINUX_HASH);
		}
	}
	push(spec.linux_body);
	push(CRLF);
	push(WINDOWS_BASE);
	if (spec.windows_mode == WindowsMode::powershell) push(WINDOWS_APP_INIT);
	if (spec.windows_mode != WindowsMode::jar) push(WINDOWS_EXTRACT_STEPS);
	push(spec.windows_body);
	push(spec.windows_mode == WindowsMode::jar ? WINDOWS_JAR_RESTORE : WINDOWS_RESTORE);

	std::array<std::string, 4> values{};
	std::array<bool, 4> prepared{};
	const auto resolve = [&](std::size_t i) -> std::string_view {
		if (!prepared[i]) {
			if (i == 0) {
				if (first_filename.empty()) fail("Script Error: Archive filename is empty.");
				values[0] = quotePosixArgument(concatText("./", first_filename));
			} else if (i == 1) {
				validateWindowsScriptAscii(first_filename, "Archive filename");
				values[1] = quoteWindowsArgumentForCmd(makeWindowsCommandPath(first_filename));
			} else if (i == 2) {
				validateScriptInput(user_args.linux_args, "Linux arguments");
				values[2] = renderArguments(user_args.linux_args, "Linux arguments", splitPosixArguments, quotePosixArgument);
			} else {
				validateScriptInput(user_args.windows_args, "Windows arguments");
				validateWindowsScriptAscii(user_args.windows_args, "Windows arguments");
				values[3] = renderArguments(user_args.windows_args, "Windows arguments", splitWindowsArguments, quoteWindowsArgumentForCmd);
			}
			prepared[i] = true;
		}
		return values[i];
	};

	std::size_t est = 256;
	for (std::size_t s = 0; s < seg_count; ++s) est += segs[s].size();
	std::string rendered;
	rendered.reserve(est);
	for (std::size_t s = 0; s < seg_count; ++s) {
		const std::string_view seg = segs[s];
		for (std::size_t pos = 0; pos < seg.size();) {
			const std::size_t m = seg.find("{{", pos);
			if (m == std::string_view::npos) { rendered.append(seg.substr(pos)); break; }
			rendered.append(seg.substr(pos, m - pos));
			bool matched = false;
			for (std::size_t t = 0; t < PLACEHOLDER_TOKENS.size(); ++t) {
				if (seg.substr(m).starts_with(PLACEHOLDER_TOKENS[t])) {
					rendered.append(resolve(t));
					pos = m + PLACEHOLDER_TOKENS[t].size();
					matched = true;
					break;
				}
			}
			assert(matched);
			if (!matched) break;
		}
	}
	return rendered;
}

}  // namespace script_builder_internal

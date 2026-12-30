#include "cli.h"
#include "text_utils.h"

#include <cstdio>

namespace {

constexpr std::size_t MAX_ARG_LENGTH = 1024;

void promptLine(std::string_view prompt, std::string_view label, std::string& out) {
	writeStdout(prompt);
	if (const auto err = flushStdout()) {
		failText("Output Error: Could not write to standard output: ", err.message());
	}
	out.clear();
	out.reserve(MAX_ARG_LENGTH + 2);
	int ch = EOF;
	while (out.size() <= MAX_ARG_LENGTH + 1 && (ch = std::getchar()) != EOF && ch != '\n') {
		out.push_back(static_cast<char>(ch));
	}
	if (ch == EOF && std::ferror(stdin) != 0) {
		failText("Input Error: Failed to read ", label, " (stdin closed or unreadable).");
	}
	if (ch == '\n' && !out.empty() && out.back() == '\r') out.pop_back();
	if (out.size() > MAX_ARG_LENGTH) {
		failText("Input Error: ", label, " exceed maximum length of ", MAX_ARG_LENGTH, " bytes.");
	}
}

} // anonymous namespace

UserArguments promptForArguments(FileType file_type) {
	UserArguments args;
	if (!fileTypeAcceptsArguments(file_type)) return args;
	writeStdout("\nFor this file type, if required, you can provide command-line arguments here.\n");
	if (file_type != FileType::WINDOWS_EXECUTABLE) promptLine("\nLinux: ", "Linux arguments", args.linux_args);
	if (file_type != FileType::LINUX_EXECUTABLE) promptLine("\nWindows: ", "Windows arguments", args.windows_args);
	return args;
}

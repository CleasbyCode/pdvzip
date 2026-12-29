#include "cli.h"
#include "text_utils.h"

#include <cstdio>
#include <stdexcept>

namespace {

constexpr std::size_t MAX_ARG_LENGTH = 1024;

void readArgumentLine(std::string& out, std::string_view label) {
	out.clear();
	out.reserve(MAX_ARG_LENGTH + 2);
	int ch = EOF;
	// One byte past the limit may still be the CR of a CRLF.
	while (out.size() <= MAX_ARG_LENGTH + 1 && (ch = std::getchar()) != EOF && ch != '\n') {
		out.push_back(static_cast<char>(ch));
	}
	if (ch == EOF && std::ferror(stdin) != 0) {
		throw std::runtime_error(concatText(
			"Input Error: Failed to read ", label, " (stdin closed or unreadable)."));
	}
	if (ch == '\n' && !out.empty() && out.back() == '\r') {
		out.pop_back();
	}
	if (out.size() > MAX_ARG_LENGTH) {
		throw std::runtime_error(concatText(
			"Input Error: ", label, " exceed maximum length of ", MAX_ARG_LENGTH, " bytes."));
	}
}

} // anonymous namespace

UserArguments promptForArguments(FileType file_type) {
	UserArguments args;

	if (!fileTypeAcceptsArguments(file_type)) {
		return args;
	}

	writeStdout("\nFor this file type, if required, you can provide command-line arguments here.\n");

	if (file_type != FileType::WINDOWS_EXECUTABLE) {
		writeStdout("\nLinux: ");
		(void)flushStdout();
		readArgumentLine(args.linux_args, "Linux arguments");
	}
	if (file_type != FileType::LINUX_EXECUTABLE) {
		writeStdout("\nWindows: ");
		(void)flushStdout();
		readArgumentLine(args.windows_args, "Windows arguments");
	}
	return args;
}

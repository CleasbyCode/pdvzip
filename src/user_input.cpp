#include "pdvzip.h"

#include <cstdio>
#include <iostream>
#include <stdexcept>

namespace {

constexpr std::size_t MAX_ARG_LENGTH = 1024;

[[nodiscard]] bool fileTypeAcceptsArguments(FileType file_type) noexcept {
	switch (file_type) {
		case FileType::PYTHON:
		case FileType::JAVASCRIPT:
		case FileType::POWERSHELL:
		case FileType::BASH_SHELL:
		case FileType::WINDOWS_EXECUTABLE:
		case FileType::LINUX_EXECUTABLE:
		case FileType::JAR:
			return true;
		case FileType::VIDEO_AUDIO:
		case FileType::PDF:
		case FileType::UNKNOWN_FILE_TYPE:
		case FileType::FOLDER:
			return false;
	}
	return false;
}

void stripSingleTrailingCr(std::string& out) {
	if (!out.empty() && out.back() == '\r') {
		out.pop_back();
	}
}

void readArgumentLine(std::string& out, std::string_view label) {
	const auto throwReadError = [label]() {
		throw std::runtime_error(concatText(
			"Input Error: Failed to read ", label, " (stdin closed or unreadable)."));
	};

	out.clear();
	if (std::cin.bad()) {
		throwReadError();
	}
	if (std::cin.eof()) {
		return;
	}
	out.reserve(MAX_ARG_LENGTH);

	while (out.size() < MAX_ARG_LENGTH) {
		const int ch = std::cin.get();
		if (ch == std::char_traits<char>::eof()) {
			if (std::cin.bad()) {
				throwReadError();
			}
			stripSingleTrailingCr(out);
			return;
		}
		if (ch == '\n') {
			stripSingleTrailingCr(out);
			return;
		}
		out.push_back(static_cast<char>(ch));
	}

	// We've read MAX_ARG_LENGTH characters without seeing a newline.
	// Accept LF, CRLF, CR+EOF, or EOF as terminating a line at the cap.
	const int next = std::cin.peek();
	if (next == std::char_traits<char>::eof()) {
		if (std::cin.bad()) {
			throwReadError();
		}
		stripSingleTrailingCr(out);
		return;
	}
	if (next == '\n') {
		(void)std::cin.get();
		stripSingleTrailingCr(out);
		return;
	}
	if (next == '\r') {
		(void)std::cin.get();
		const int after_cr = std::cin.peek();
		if (after_cr == std::char_traits<char>::eof()) {
			if (std::cin.bad()) {
				throwReadError();
			}
			return;
		}
		if (after_cr == '\n') {
			(void)std::cin.get();
			return;
		}
	}

	throw std::runtime_error(concatText(
		"Input Error: ", label, " exceed maximum length of ", MAX_ARG_LENGTH, " bytes."));
}

} // anonymous namespace

UserArguments promptForArguments(FileType file_type) {
	UserArguments args;

	if (!fileTypeAcceptsArguments(file_type)) {
		return args;
	}

	std::fputs("\nFor this file type, if required, you can provide command-line arguments here.\n", stdout);

	if (file_type != FileType::WINDOWS_EXECUTABLE) {
		std::fputs("\nLinux: ", stdout);
		std::fflush(stdout);
		readArgumentLine(args.linux_args, "Linux arguments");
	}
	if (file_type != FileType::LINUX_EXECUTABLE) {
		std::fputs("\nWindows: ", stdout);
		std::fflush(stdout);
		readArgumentLine(args.windows_args, "Windows arguments");
	}
	return args;
}

#pragma once

#include <cstddef>

enum class FileType : std::size_t {
	VIDEO_AUDIO,
	PDF,
	PYTHON,
	JAVASCRIPT,
	POWERSHELL,
	BASH_SHELL,
	WINDOWS_EXECUTABLE,
	UNKNOWN_FILE_TYPE,
	FOLDER,
	LINUX_EXECUTABLE,
	JAR
};

[[nodiscard]] constexpr bool fileTypeAcceptsArguments(FileType file_type) noexcept {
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

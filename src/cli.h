#pragma once

#include "file_type.h"

#include <string>

struct UserArguments {
	std::string linux_args;
	std::string windows_args;
};

void displayInfo();

struct ProgramArgs {
	std::string image_file_path;
	std::string archive_file_path;
	bool info_mode = false;

	static ProgramArgs parse(int argc, char** argv);
};

UserArguments promptForArguments(FileType file_type);

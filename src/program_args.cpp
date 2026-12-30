#include "cli.h"
#include "text_utils.h"

ProgramArgs ProgramArgs::parse(int argc, char** argv) {
	if (argc < 1 || argv == nullptr || argv[0] == nullptr) {
		fail("Invalid program invocation: missing program name");
	}
	if (argc == 2 && argv[1] != nullptr && std::string_view(argv[1]) == "--info") {
		ProgramArgs args;
		args.info_mode = true;
		return args;
	}
	if (argc != 3) {
		std::string prog = sanitizeForDisplay(pathBasename(argv[0]));
		if (prog.empty()) prog = "pdvzip";
		failText("Usage: ", prog, " <cover_image> <zip/jar>\n       ", prog, " --info");
	}
	if (argv[1] == nullptr || argv[2] == nullptr) {
		fail("Invalid program invocation: missing input path.");
	}
	return ProgramArgs{.image_file_path = argv[1], .archive_file_path = argv[2]};
}

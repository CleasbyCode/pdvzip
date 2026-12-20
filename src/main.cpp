#include "pdvzip.h"

#include <cstdio>
#include <exception>
#include <utility>

namespace {

int run(int argc, char** argv) {
	auto args = ProgramArgs::parse(argc, argv);

	if (args.info_mode) {
		displayInfo();
		return 0;
	}

	vBytes image_vec = readCoverImage(args.image_file_path);
	// Open and validate the archive descriptor up front without reading its
	// payload yet, so cover-image optimization failures never allocate or read
	// a large archive and the progress notice prints before reading it.
	OpenedArchiveFile archive_file = OpenedArchiveFile::open(args.archive_file_path);

	optimizeImage(image_vec);

	constexpr std::size_t LARGE_ARCHIVE_NOTICE_SIZE = 500uz * 1024 * 1024;  // 500 MiB
	if (archive_file.fileSize() >= LARGE_ARCHIVE_NOTICE_SIZE) {
		std::fputs("\nPlease wait... Larger archive files will take longer to complete the embedding process.\n", stdout);
		std::fflush(stdout);
	}

	ByteBuffer archive_vec = std::move(archive_file).readWrapped();
	const bool is_zip_file = hasFileExtension(args.archive_file_path, {".zip"});

	// Validate the referenced ZIP entries, then classify the first one in
	// physical local-header order without decompressing the archive twice.
	const ArchiveMetadata archive_metadata = analyzeArchive(archive_vec, is_zip_file);

	// Prompt for optional arguments (scripts, executables, JAR).
	const UserArguments user_args = promptForArguments(archive_metadata.file_type);

	// Build the iCCP chunk containing the extraction script.
	vBytes script_vec = buildExtractionScript(archive_metadata.file_type, archive_metadata.first_filename, user_args);

	// Assemble the polyglot: embed script + archive, fix offsets, finalize CRC.
	const PolyglotImage polyglot = embedChunks(std::move(image_vec), std::move(script_vec), std::move(archive_vec));

	writePolyglotFile(polyglot.parts(), is_zip_file);
	return 0;
}

} // anonymous namespace

int main(int argc, char** argv) {
	try {
		return run(argc, argv);
	}
	catch (const std::exception& e) {
		writeStderr(concatText("\n", sanitizeMessageForDisplay(e.what()), "\n\n"));
		return 1;
	}
}

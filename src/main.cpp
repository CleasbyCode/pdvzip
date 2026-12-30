#include "pdvzip.h"

#include <csignal>
#include <exception>
#include <new>
#include <utility>

namespace {

int run(int argc, char** argv) {
	const auto args = ProgramArgs::parse(argc, argv);
	if (args.info_mode) {
		displayInfo();
		if (const auto err = flushStdout()) {
			failText("Output Error: Could not write to standard output: ", err.message());
		}
		return 0;
	}

	vBytes image_vec = readCoverImage(args.image_file_path);
	OpenedArchiveFile archive_file = OpenedArchiveFile::open(args.archive_file_path);

	CoverWarnings warnings;
	const std::size_t trailing_bytes = optimizeImage(image_vec, &warnings);
	if (warnings.animation) {
		writeStderr("Warning: Only the default APNG image will be kept. Animation will be lost.\n");
	}
	if (warnings.orientation) {
		writeStderr("Warning: Removing EXIF orientation may rotate or mirror the cover. "
			"To preserve its appearance, apply the orientation to the pixels before embedding.\n");
	}
	if (trailing_bytes != 0) writeStdout(trailingDataNote(trailing_bytes));

	if (archive_file.fileSize() >= 500uz * 1024 * 1024) {
		writeStdout("\nPlease wait... Larger archive files will take longer to complete the embedding process.\n");
		(void)flushStdout();
	}

	ByteBuffer archive_vec = std::move(archive_file).readWrapped();
	const bool is_zip_file = hasFileExtension(args.archive_file_path, {".zip"});
	const ArchiveMetadata meta = analyzeArchive(archive_vec, is_zip_file);
	const UserArguments user_args = promptForArguments(meta.file_type);
	vBytes script_vec = buildExtractionScript(meta.file_type, meta.first_filename, user_args);
	const PolyglotImage polyglot = embedChunks(
		std::move(image_vec), std::move(script_vec), std::move(archive_vec), meta.verified_stored_spans);
	writePolyglotFile(polyglot.parts(), is_zip_file);
	return 0;
}

} // anonymous namespace

int main(int argc, char** argv) {
	if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		writeStderr("Output Error: Could not configure broken pipe handling.\n");
		return 1;
	}
	try {
		return run(argc, argv);
	} catch (const std::bad_alloc&) {
		writeStderr("\nError: Out of memory.\n\n");
	} catch (const std::exception& e) {
		writeSanitizedError(e.what());
	}
	return 1;
}

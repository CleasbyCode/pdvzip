#include "pdvzip.h"

#include <csignal>
#include <exception>
#include <new>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

int run(int argc, char** argv) {
	auto args = ProgramArgs::parse(argc, argv);

	if (args.info_mode) {
		displayInfo();
		if (const std::error_code stdout_error = flushStdout()) {
			throw std::runtime_error(concatText(
				"Output Error: Could not write to standard output: ", stdout_error.message()));
		}
		return 0;
	}

	vBytes image_vec = readCoverImage(args.image_file_path);
	// Open and validate the archive descriptor up front without reading its
	// payload yet, so cover-image optimization failures never allocate or read
	// a large archive and the progress notice prints before reading it.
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
	if (trailing_bytes != 0) {
		writeStdout(trailingDataNote(trailing_bytes));
	}

	constexpr std::size_t LARGE_ARCHIVE_NOTICE_SIZE = 500uz * 1024 * 1024;  // 500 MiB
	if (archive_file.fileSize() >= LARGE_ARCHIVE_NOTICE_SIZE) {
		writeStdout("\nPlease wait... Larger archive files will take longer to complete the embedding process.\n");
		(void)flushStdout();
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
	const PolyglotImage polyglot = embedChunks(
		std::move(image_vec),
		std::move(script_vec),
		std::move(archive_vec),
		archive_metadata.verified_stored_spans);

	writePolyglotFile(polyglot.parts(), is_zip_file);
	return 0;
}

} // anonymous namespace

int main(int argc, char** argv) {
	// Let stdio report EPIPE so a published filename can still reach stderr.
	if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		writeStderr("Output Error: Could not configure broken pipe handling.\n");
		return 1;
	}
	try {
		return run(argc, argv);
	}
	catch (const std::bad_alloc&) {
		writeStderr("\nError: Out of memory.\n\n");
		return 1;
	}
	catch (const std::exception& e) {
		try {
			writeStderr(concatText("\n", sanitizeMessageForDisplay(e.what()), "\n\n"));
		}
		catch (const std::bad_alloc&) {
			writeStderr("\nError: Out of memory while reporting an error.\n\n");
		}
		return 1;
	}
}

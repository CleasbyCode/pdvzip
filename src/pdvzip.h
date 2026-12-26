//	PNG Data Vehicle, ZIP/JAR Edition (PDVZIP)
//	Created by Nicholas Cleasby (@CleasbyCode) 6/08/2022

#pragma once

// ---------------------------------------------------------------------------
// Toolchain floor. pdvzip is distributed as source and built by each user, so
// fail early with a clear message rather than a wall of template errors when
// the compiler is too old.
// ---------------------------------------------------------------------------
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ < 14
#  error "pdvzip requires GCC >= 14 (C++23 support). Please upgrade your compiler."
#elif defined(__clang__) && __clang_major__ < 18
#  error "pdvzip requires Clang >= 18 with libstdc++ 14+. Please upgrade your compiler."
#endif

#include "binary_utils.h"
#include "byte_buffer.h"
#include "cli.h"
#include "text_utils.h"
#include "version.h"
#include "zip_format.h"

#include <array>
#include <initializer_list>

constexpr Byte
	INDEXED_PLTE    = 3,
	TRUECOLOR_RGB   = 2,
	TRUECOLOR_RGBA  = 6;

constexpr std::size_t
	CHUNK_FIELDS_COMBINED_LENGTH = 12,
	MAX_SCRIPT_SIZE              = 2500;  // iCCP data; X-Twitter keeps an iCCP chunk only up to 10 KB

// file_io.cpp
// An archive file already opened and validated via fstat on its descriptor,
// deferring allocation and reading until the cover image has been optimized.
class OpenedArchiveFile {
public:
	static OpenedArchiveFile open(const std::string& path);

	~OpenedArchiveFile();
	OpenedArchiveFile(const OpenedArchiveFile&) = delete;
	OpenedArchiveFile& operator=(const OpenedArchiveFile&) = delete;
	OpenedArchiveFile(OpenedArchiveFile&&) = delete;
	OpenedArchiveFile& operator=(OpenedArchiveFile&&) = delete;

	[[nodiscard]] std::size_t fileSize() const noexcept { return file_size_; }
	[[nodiscard]] ByteBuffer readWrapped() &&;

private:
	OpenedArchiveFile(int fd, std::string path, std::size_t file_size) noexcept;

	int fd_{-1};
	std::string path_{};
	std::size_t file_size_{0};
};

[[nodiscard]] bool hasFileExtension(std::string_view path, std::initializer_list<std::string_view> exts);
[[nodiscard]] vBytes readCoverImage(const std::string& path);
// Writes the parts back to back into one new output file.
void writePolyglotFile(std::span<const std::span<const Byte>> parts, bool is_zip_file);

// image_processing.cpp
struct CoverWarnings {
	bool animation = false;
	bool orientation = false;
};
// Returns how many bytes after the cover's IEND chunk were removed.
std::size_t optimizeImage(vBytes& image_file_vec, CoverWarnings* warnings = nullptr);
[[nodiscard]] std::string trailingDataNote(std::size_t removed_bytes);

// archive_analysis.cpp
// A large stored ZIP payload whose CRC-32 has already been verified against its
// archive bytes, allowing polyglot assembly to splice its CRC via crc32_combine
// instead of re-reading up to 2 GiB from memory.
struct VerifiedStoredSpan {
	std::size_t begin;
	std::size_t length;
	std::uint32_t crc32;
};

struct ArchiveMetadata {
	FileType file_type;
	std::string first_filename;
	std::vector<VerifiedStoredSpan> verified_stored_spans;
};

// Fully validates referenced ZIP entries and returns classification metadata.
// The sum of folded entry-name byte lengths, excluding trailing directory slashes, is
// limited to 1 MiB to bound path-validation memory and processing work.
ArchiveMetadata analyzeArchive(std::span<const Byte> archive_data, bool is_zip_file);

// script_builder.cpp
vBytes buildExtractionScript(
	FileType file_type,
	const std::string& first_filename,
	const UserArguments& user_args);

// polyglot_assembly.cpp
// The script and archive stay in their own buffers so the output never shifts
// the cover image or makes a second archive-sized copy; parts() lists the file
// contents in write order.
struct PolyglotImage {
	vBytes image;              // optimized PNG (signature + IHDR .. IEND)
	vBytes script_chunk;       // iCCP script chunk, placed after IHDR (offset 0x21)
	ByteBuffer archive_chunk;  // final IDAT chunk, placed just before IEND

	[[nodiscard]] std::array<std::span<const Byte>, 5> parts() const;
};

[[nodiscard]] PolyglotImage embedChunks(
	vBytes image_vec,
	vBytes script_vec,
	ByteBuffer archive_vec,
	std::span<const VerifiedStoredSpan> verified_stored = {});

// PNG Data Vehicle, ZIP/JAR Edition (PDVZIP) — Nicholas Cleasby (@CleasbyCode) 6/08/2022

#pragma once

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
	INDEXED_PLTE   = 3,
	TRUECOLOR_RGB  = 2,
	TRUECOLOR_RGBA = 6;

constexpr std::size_t
	CHUNK_FIELDS_COMBINED_LENGTH = 12,
	MAX_SCRIPT_SIZE              = 2500;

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
void writePolyglotFile(std::span<const std::span<const Byte>> parts, bool is_zip_file);

struct CoverWarnings {
	bool animation = false;
	bool orientation = false;
};

std::size_t optimizeImage(vBytes& image_file_vec, CoverWarnings* warnings = nullptr);
[[nodiscard]] std::string trailingDataNote(std::size_t removed_bytes);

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

ArchiveMetadata analyzeArchive(std::span<const Byte> archive_data, bool is_zip_file);

vBytes buildExtractionScript(
	FileType file_type, const std::string& first_filename, const UserArguments& user_args);

struct PolyglotImage {
	vBytes image;
	vBytes script_chunk;
	ByteBuffer archive_chunk;

	[[nodiscard]] std::array<std::span<const Byte>, 5> parts() const;
};

[[nodiscard]] PolyglotImage embedChunks(
	vBytes image_vec, vBytes script_vec, ByteBuffer archive_vec,
	std::span<const VerifiedStoredSpan> verified_stored = {});

#pragma once

#include "crc32.h"
#include <string_view>

constexpr uint32_t
	ZIP_LOCAL_FILE_HEADER_SIGNATURE   = 0x04034B50,
	ZIP_CENTRAL_DIRECTORY_SIGNATURE   = 0x02014B50,
	ZIP_END_CENTRAL_DIRECTORY_SIGNATURE = 0x06054B50,
	ZIP_DATA_DESCRIPTOR_SIGNATURE     = 0x08074B50,
	ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE = 0x07064B50;

// ZIP chunk wrapping and record layout shared by archive validation and polyglot assembly.
constexpr std::size_t
	ZIP_WRAP_PREFIX_SIZE                    = 8,      // IDAT length + type
	ZIP_WRAP_TRAILER_SIZE                   = 4,      // IDAT CRC
	ZIP_IEND_CHUNK_SIZE                     = 12,
	ZIP_PNG_TRAILING_BYTES                  = ZIP_WRAP_TRAILER_SIZE + ZIP_IEND_CHUNK_SIZE,
	ZIP_EOCD_MIN_SIZE                       = 22,
	ZIP_EOCD_CENTRAL_OFFSET                 = 16,
	ZIP_EOCD_COMMENT_LENGTH_OFFSET          = 20,
	// libarchive (backing Windows tar.exe) scans at most 16,383 bytes back from
	// EOF for the EOCD record: 16,383 - 22 (EOCD) = 16,361 final comment bytes,
	// leaving 16,345 bytes before appending the 16-byte PNG trailer.
	MAX_COMPATIBLE_FINAL_ZIP_COMMENT_LENGTH = 16361,
	MAX_COMPATIBLE_ZIP_COMMENT_LENGTH       = MAX_COMPATIBLE_FINAL_ZIP_COMMENT_LENGTH - ZIP_PNG_TRAILING_BYTES,
	ZIP64_LOCATOR_SIZE                      = 20,
	ZIP_CENTRAL_RECORD_MIN_SIZE             = 46,
	ZIP_CENTRAL_RECORD_NAME_INDEX           = ZIP_CENTRAL_RECORD_MIN_SIZE,
	ZIP_CENTRAL_VERSION_MADE_BY             = 4,
	ZIP_CENTRAL_VERSION_NEEDED              = 6,
	ZIP_CENTRAL_FLAGS_OFFSET                = 8,
	ZIP_CENTRAL_COMPRESSION_METHOD          = 10,
	ZIP_CENTRAL_CRC32                       = 16,
	ZIP_CENTRAL_COMPRESSED_SIZE             = 20,
	ZIP_CENTRAL_UNCOMPRESSED_SIZE           = 24,
	ZIP_CENTRAL_NAME_LENGTH_OFFSET          = 28,
	ZIP_CENTRAL_EXTRA_LENGTH_OFFSET         = 30,
	ZIP_CENTRAL_COMMENT_LENGTH_OFFSET       = 32,
	ZIP_CENTRAL_DISK_START                  = 34,
	ZIP_CENTRAL_EXTERNAL_ATTRIBUTES         = 38,
	ZIP_CENTRAL_LOCAL_OFFSET                = 42;

struct ZipCentralRecordHeader {
	std::size_t name_length;
	std::size_t extra_length;
	std::size_t local_header_offset;
	std::size_t record_size;
};

// Reads and structurally validates one central directory file header at
// data[cursor..central_end): checks bounds, signature, zero disk start, and
// that the full variable-length record fits within [cursor, central_end).
[[nodiscard]] ZipCentralRecordHeader readZipCentralRecordHeader(
	std::span<const Byte> data,
	std::size_t cursor,
	std::size_t central_end,
	std::size_t record_number,
	std::string_view error_prefix);

// Validates that an EOCD comment length leaves room for the appended PNG
// trailer within extractor search limits (and so within its uint16_t field).
void validateZipCommentLength(
	uint16_t comment_length,
	std::string_view error_prefix);

struct ZipCentralDirectory {
	std::size_t eocd_index;
	uint16_t eocd_comment_length;
	uint16_t total_records;
	std::size_t start;  // first central record; offsets are positions in data
};

// Finds the EOCD of the ZIP data in data[zip_begin, zip_end) and validates it:
// one disk, no ZIP64 markers, at least one record, and a central directory
// that ends exactly at the EOCD. Error messages start with error_prefix. A
// zip_end past the data (as an unsigned size - trailer underflow gives) is
// reported as too small.
[[nodiscard]] ZipCentralDirectory readZipCentralDirectory(
	std::span<const Byte> data,
	std::size_t zip_begin,
	std::size_t zip_end,
	std::string_view error_prefix);

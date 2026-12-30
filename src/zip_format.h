#pragma once

#include "crc32.h"
#include <string_view>

constexpr uint32_t
	ZIP_LOCAL_FILE_HEADER_SIGNATURE               = 0x04034B50,
	ZIP_CENTRAL_DIRECTORY_SIGNATURE               = 0x02014B50,
	ZIP_END_CENTRAL_DIRECTORY_SIGNATURE           = 0x06054B50,
	ZIP_DATA_DESCRIPTOR_SIGNATURE                 = 0x08074B50,
	ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE = 0x07064B50;

constexpr std::size_t
	ZIP_WRAP_PREFIX_SIZE                    = 8,
	ZIP_WRAP_TRAILER_SIZE                   = 4,
	ZIP_IEND_CHUNK_SIZE                     = 12,
	ZIP_PNG_TRAILING_BYTES                  = ZIP_WRAP_TRAILER_SIZE + ZIP_IEND_CHUNK_SIZE,
	ZIP_EOCD_MIN_SIZE                       = 22,
	ZIP_EOCD_CENTRAL_OFFSET                 = 16,
	ZIP_EOCD_COMMENT_LENGTH_OFFSET          = 20,
	// libarchive scans at most 16,383 bytes back for EOCD: 16,383 - 22 = 16,361 final comment bytes.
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

struct ZipCentralDirectory {
	std::size_t eocd_index;
	uint16_t eocd_comment_length;
	uint16_t total_records;
	std::size_t start;
};

[[nodiscard]] ZipCentralRecordHeader readZipCentralRecordHeader(
	std::span<const Byte> data, std::size_t cursor, std::size_t central_end,
	std::size_t record_number, std::string_view error_prefix);
void validateZipCommentLength(uint16_t comment_length, std::string_view error_prefix);
[[nodiscard]] ZipCentralDirectory readZipCentralDirectory(
	std::span<const Byte> data, std::size_t zip_begin, std::size_t zip_end, std::string_view error_prefix);

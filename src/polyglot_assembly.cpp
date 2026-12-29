#include "pdvzip.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

constexpr std::size_t ICCP_CHUNK_INDEX = 0x21;

constexpr std::array<Byte, ZIP_IEND_CHUNK_SIZE> CANONICAL_IEND_CHUNK = {
	0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82
};

struct RebasedDirectory {
	std::size_t central_start;
	std::size_t eocd_index;
};

// UnZip reads names from FAT, HPFS and NTFS 5.0 creators in an OEM code page,
// even with the UTF-8 flag, so a renamed entry could replace the validated first
// one. Marking them NTFS 2.0 keeps the name; ASCII names are the same either way.
void keepUtf8NameOnExtraction(std::span<Byte> archive, std::size_t record, std::size_t name_length) {
	constexpr uint16_t NTFS_2_0 = 0x0B14, NTFS_5_0 = 0x0B32;
	const uint16_t made_by = readLe16(archive, record + ZIP_CENTRAL_VERSION_MADE_BY);
	const unsigned host = made_by >> 8;
	if ((host == 0 || host == 6 || made_by == NTFS_5_0)
		&& std::ranges::any_of(archive.subspan(record + ZIP_CENTRAL_RECORD_NAME_INDEX, name_length),
			[](Byte c) { return c >= 0x80; })) {
		writeLe16(archive, record + ZIP_CENTRAL_VERSION_MADE_BY, NTFS_2_0);
	}
}

// Rebase all ZIP record offsets onto zip_base_offset, the absolute file offset
// of the ZIP data once the archive chunk is placed in the output image.
// Returns the central directory and EOCD positions in the archive chunk.
[[nodiscard]] RebasedDirectory fixZipOffsets(std::span<Byte> archive, std::size_t zip_base_offset) {
	// Re-check the EOCD at the mutation boundary.
	const ZipCentralDirectory directory = readZipCentralDirectory(
		archive, ZIP_WRAP_PREFIX_SIZE, archive.size() - ZIP_WRAP_TRAILER_SIZE, "ZIP Error");

	const std::size_t central_offset = checkedAdd(
		zip_base_offset,
		directory.start - ZIP_WRAP_PREFIX_SIZE,
		"ZIP Error: Central directory offset overflow.");
	if (central_offset >= UINT32_MAX) {
		throw std::runtime_error("ZIP Error: Central directory offset exceeds ZIP32 limits.");
	}
	validateZipCommentLength(directory.eocd_comment_length, "ZIP Error");

	writeLe16(archive, directory.eocd_index + ZIP_EOCD_COMMENT_LENGTH_OFFSET,
		static_cast<uint16_t>(directory.eocd_comment_length + ZIP_PNG_TRAILING_BYTES));
	writeLe32(archive, directory.eocd_index + ZIP_EOCD_CENTRAL_OFFSET, static_cast<uint32_t>(central_offset));

	std::size_t cursor = directory.start;
	for (uint16_t i = 0; i < directory.total_records; ++i) {
		const ZipCentralRecordHeader header = readZipCentralRecordHeader(
			archive, cursor, directory.eocd_index, i + 1, "ZIP Error");

		const std::size_t local_header = checkedAdd(
			ZIP_WRAP_PREFIX_SIZE,
			header.local_header_offset,
			"ZIP Error: Local file header offset overflow.");
		if (local_header >= directory.start
			|| !hasLe32Signature(archive, local_header, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
			throw std::runtime_error(concatText(
				"ZIP Error: Local file header for record ", i + 1, " is missing or out of bounds."));
		}
		const std::size_t local_offset = checkedAdd(
			zip_base_offset,
			header.local_header_offset,
			"ZIP Error: Local file header offset overflow.");
		if (local_offset >= UINT32_MAX) {
			throw std::runtime_error("ZIP Error: Local file header offset exceeds ZIP32 limits.");
		}

		writeLe32(archive, cursor + ZIP_CENTRAL_LOCAL_OFFSET, static_cast<uint32_t>(local_offset));
		keepUtf8NameOnExtraction(archive, cursor, header.name_length);
		cursor += header.record_size;
	}

	if (cursor != directory.eocd_index) {
		throw std::runtime_error("ZIP Error: Central directory size does not match parsed records.");
	}
	return RebasedDirectory{ .central_start = directory.start, .eocd_index = directory.eocd_index };
}

void writeArchiveChunkCrc(
	std::span<Byte> archive,
	std::size_t central_start,
	std::span<const VerifiedStoredSpan> verified_stored) {
	// The CRC covers the chunk type and data, excluding the length and CRC fields.
	const std::size_t crc_start = ZIP_WRAP_PREFIX_SIZE - 4;
	const std::size_t crc_index = archive.size() - ZIP_WRAP_TRAILER_SIZE;
	const std::span<const Byte> full_archive(archive);

	uint32_t crc = 0;
	std::size_t cursor = crc_start;
	for (const VerifiedStoredSpan& span : verified_stored) {
		// fixZipOffsets only mutates [central_start, crc_index); only splice
		// pre-verified stored payloads that lie strictly before central_start.
		if (span.length == 0
			|| span.begin < std::max(cursor, ZIP_WRAP_PREFIX_SIZE)
			|| span.begin > central_start
			|| span.length > central_start - span.begin) {
			continue;
		}
		if (span.begin > cursor) {
			const auto gap = full_archive.subspan(cursor, span.begin - cursor);
			crc = crc32Combine(crc, crc32Parallel(gap), gap.size());
		}
		crc = crc32Combine(crc, span.crc32, span.length);
		cursor = span.begin + span.length;
	}
	if (cursor < crc_index) {
		const auto tail = full_archive.subspan(cursor, crc_index - cursor);
		crc = crc32Combine(crc, crc32Parallel(tail), tail.size());
	}
	writeBe32(archive, crc_index, crc);
}

// findZipEocdLocator checked the archive as the user supplied it, but the
// bytes written since then can spell a signature that extractors would act on:
// rebasing rewrote the EOCD's comment length and central directory offset and
// every record's local header offset (the last record's sits 20 bytes before
// the EOCD, where a ZIP64 locator would be read), and the final CRC and IEND
// chunk extend the comment to the end of the file. Re-check the final bytes:
// no EOCD signature may follow the real record, since Info-ZIP and others take
// the last one, and no ZIP64 locator may precede it.
void ensureEocdIsStillSelected(std::span<const Byte> archive, std::size_t eocd_index, std::span<const Byte> iend) {
	constexpr std::size_t SIGNATURE_OVERLAP = 3;

	const std::size_t crc_index = archive.size() - ZIP_WRAP_TRAILER_SIZE;
	for (std::size_t pos = eocd_index + 1; pos + 4 <= crc_index; ++pos) {
		if (hasLe32Signature(archive, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			throw std::runtime_error(
				"Embed Error: Rebasing the archive's offsets for this cover image forms a second ZIP "
				"end-of-central-directory signature. Change the archive (or its comment) or the cover "
				"image and try again.");
		}
	}
	std::array<Byte, SIGNATURE_OVERLAP + ZIP_WRAP_TRAILER_SIZE + ZIP_IEND_CHUNK_SIZE> tail{};
	std::copy_n(archive.data() + (crc_index - SIGNATURE_OVERLAP), SIGNATURE_OVERLAP + ZIP_WRAP_TRAILER_SIZE, tail.begin());
	std::copy_n(iend.data(), ZIP_IEND_CHUNK_SIZE, tail.begin() + SIGNATURE_OVERLAP + ZIP_WRAP_TRAILER_SIZE);
	for (std::size_t pos = 0; pos + 4 <= tail.size(); ++pos) {
		if (hasLe32Signature(tail, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			throw std::runtime_error(
				"Embed Error: The final IDAT CRC forms a ZIP end-of-central-directory signature. "
				"Change the archive or cover image slightly and try again.");
		}
	}
	if (eocd_index >= ZIP_WRAP_PREFIX_SIZE + ZIP64_LOCATOR_SIZE
		&& hasLe32Signature(archive, eocd_index - ZIP64_LOCATOR_SIZE, ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE)) {
		throw std::runtime_error(
			"Embed Error: Rebasing the archive's offsets for this cover image forms a ZIP64 locator "
			"signature before the end-of-central-directory record. Change the archive or the cover "
			"image and try again.");
	}
}

} // anonymous namespace

std::array<std::span<const Byte>, 5> PolyglotImage::parts() const {
	if (image.size() < ICCP_CHUNK_INDEX + ZIP_IEND_CHUNK_SIZE
		|| script_chunk.size() < CHUNK_FIELDS_COMBINED_LENGTH
		|| !std::ranges::equal(std::span<const Byte>(image).last(ZIP_IEND_CHUNK_SIZE), CANONICAL_IEND_CHUNK)) {
		throw std::logic_error("PolyglotImage Error: Image buffer does not end with a canonical IEND chunk.");
	}
	const std::span<const Byte> png(image);
	return {
		png.first(ICCP_CHUNK_INDEX),
		std::span<const Byte>(script_chunk),
		png.subspan(ICCP_CHUNK_INDEX, png.size() - ICCP_CHUNK_INDEX - ZIP_IEND_CHUNK_SIZE),
		std::span<const Byte>(archive_chunk),
		png.last(ZIP_IEND_CHUNK_SIZE),
	};
}

// ============================================================================
// Public: Embed the script chunk and archive into the image
// ============================================================================

PolyglotImage embedChunks(
	vBytes image_vec,
	vBytes script_vec,
	ByteBuffer archive_vec,
	std::span<const VerifiedStoredSpan> verified_stored) {
	if (image_vec.size() < ICCP_CHUNK_INDEX + ZIP_IEND_CHUNK_SIZE) {
		throw std::runtime_error("Embed Error: Optimized PNG is too small for chunk insertion.");
	}
	if (script_vec.size() < CHUNK_FIELDS_COMBINED_LENGTH) {
		throw std::runtime_error("Embed Error: Script chunk is truncated.");
	}
	if (archive_vec.size() < CHUNK_FIELDS_COMBINED_LENGTH) {
		throw std::runtime_error("Embed Error: Archive chunk is truncated.");
	}
	if (!std::ranges::equal(std::span<const Byte>(image_vec).last(ZIP_IEND_CHUNK_SIZE), CANONICAL_IEND_CHUNK)) {
		throw std::runtime_error("Embed Error: Optimized PNG does not end with a canonical IEND chunk.");
	}
	const std::size_t archive_data_size = archive_vec.size() - CHUNK_FIELDS_COMBINED_LENGTH;
	if (archive_data_size > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
		throw std::runtime_error("Embed Error: Archive chunk exceeds PNG 31-bit length limit.");
	}
	writeBe32(archive_vec, 0, archive_data_size);
	archive_vec[4] = 'I';
	archive_vec[5] = 'D';
	archive_vec[6] = 'A';
	archive_vec[7] = 'T';

	// The iCCP script chunk is emitted after IHDR via PolyglotImage::parts()
	// without shifting image_vec. The archive chunk sits just before IEND, so
	// its ZIP data starts ZIP_WRAP_PREFIX_SIZE bytes past PNG-before-IEND + script.
	const std::size_t png_with_script_before_iend = checkedAdd(
		image_vec.size() - ZIP_IEND_CHUNK_SIZE,
		script_vec.size(),
		"ZIP Error: Base offset overflow.");
	const std::size_t zip_base_offset = checkedAdd(
		png_with_script_before_iend,
		ZIP_WRAP_PREFIX_SIZE,
		"ZIP Error: Base offset overflow.");

	// Offsets are inside the CRC-covered region, so fix them first.
	const RebasedDirectory rebased = fixZipOffsets(archive_vec, zip_base_offset);
	writeArchiveChunkCrc(archive_vec, rebased.central_start, verified_stored);
	ensureEocdIsStillSelected(archive_vec, rebased.eocd_index, std::span<const Byte>(image_vec).last(ZIP_IEND_CHUNK_SIZE));

	return PolyglotImage{
		.image = std::move(image_vec),
		.script_chunk = std::move(script_vec),
		.archive_chunk = std::move(archive_vec),
	};
}

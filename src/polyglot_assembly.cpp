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

[[nodiscard]] bool endsWithCanonicalIend(std::span<const Byte> image) noexcept {
	return image.size() >= ICCP_CHUNK_INDEX + ZIP_IEND_CHUNK_SIZE
		&& std::ranges::equal(image.last(ZIP_IEND_CHUNK_SIZE), CANONICAL_IEND_CHUNK);
}

// Mark FAT/HPFS/NTFS-5.0 non-ASCII entries as NTFS 2.0 so UnZip preserves UTF-8 names.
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

[[nodiscard]] RebasedDirectory fixZipOffsets(std::span<Byte> archive, std::size_t zip_base_offset) {
	const ZipCentralDirectory dir = readZipCentralDirectory(
		archive, ZIP_WRAP_PREFIX_SIZE, archive.size() - ZIP_WRAP_TRAILER_SIZE, "ZIP Error");

	const std::size_t central_offset = checkedAdd(
		zip_base_offset, dir.start - ZIP_WRAP_PREFIX_SIZE, "ZIP Error: Central directory offset overflow.");
	if (central_offset >= UINT32_MAX) fail("ZIP Error: Central directory offset exceeds ZIP32 limits.");
	validateZipCommentLength(dir.eocd_comment_length, "ZIP Error");

	writeLe16(archive, dir.eocd_index + ZIP_EOCD_COMMENT_LENGTH_OFFSET,
		static_cast<uint16_t>(dir.eocd_comment_length + ZIP_PNG_TRAILING_BYTES));
	writeLe32(archive, dir.eocd_index + ZIP_EOCD_CENTRAL_OFFSET, static_cast<uint32_t>(central_offset));

	std::size_t cursor = dir.start;
	for (uint16_t i = 0; i < dir.total_records; ++i) {
		const ZipCentralRecordHeader hdr = readZipCentralRecordHeader(
			archive, cursor, dir.eocd_index, i + 1, "ZIP Error");
		const std::size_t local_hdr = checkedAdd(
			ZIP_WRAP_PREFIX_SIZE, hdr.local_header_offset, "ZIP Error: Local file header offset overflow.");
		if (local_hdr >= dir.start || !hasLe32Signature(archive, local_hdr, ZIP_LOCAL_FILE_HEADER_SIGNATURE)) {
			failText("ZIP Error: Local file header for record ", i + 1, " is missing or out of bounds.");
		}
		const std::size_t local_off = checkedAdd(
			zip_base_offset, hdr.local_header_offset, "ZIP Error: Local file header offset overflow.");
		if (local_off >= UINT32_MAX) fail("ZIP Error: Local file header offset exceeds ZIP32 limits.");
		writeLe32(archive, cursor + ZIP_CENTRAL_LOCAL_OFFSET, static_cast<uint32_t>(local_off));
		keepUtf8NameOnExtraction(archive, cursor, hdr.name_length);
		cursor += hdr.record_size;
	}
	if (cursor != dir.eocd_index) fail("ZIP Error: Central directory size does not match parsed records.");
	return {dir.start, dir.eocd_index};
}

void writeArchiveChunkCrc(
	std::span<Byte> archive, std::size_t central_start, std::span<const VerifiedStoredSpan> verified_stored) {
	const std::size_t crc_index = archive.size() - ZIP_WRAP_TRAILER_SIZE;
	const std::span<const Byte> full(archive);
	uint32_t crc = 0;
	std::size_t cursor = ZIP_WRAP_PREFIX_SIZE - 4;
	const auto hashGap = [&](std::size_t end) {
		if (end > cursor) {
			const auto gap = full.subspan(cursor, end - cursor);
			crc = crc32Combine(crc, crc32Parallel(gap), gap.size());
		}
	};
	for (const VerifiedStoredSpan& s : verified_stored) {
		if (s.length == 0 || s.begin < std::max(cursor, ZIP_WRAP_PREFIX_SIZE)
			|| s.begin > central_start || s.length > central_start - s.begin) {
			continue;
		}
		hashGap(s.begin);
		crc = crc32Combine(crc, s.crc32, s.length);
		cursor = s.begin + s.length;
	}
	hashGap(crc_index);
	writeBe32(archive, crc_index, crc);
}

void ensureEocdIsStillSelected(std::span<const Byte> archive, std::size_t eocd_index, std::span<const Byte> iend) {
	constexpr std::size_t OVERLAP = 3;
	const std::size_t crc_index = archive.size() - ZIP_WRAP_TRAILER_SIZE;
	for (std::size_t pos = eocd_index + 1; pos + 4 <= crc_index; ++pos) {
		if (hasLe32Signature(archive, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			fail("Embed Error: Rebasing the archive's offsets for this cover image forms a second ZIP "
				 "end-of-central-directory signature. Change the archive (or its comment) or the cover "
				 "image and try again.");
		}
	}
	std::array<Byte, OVERLAP + ZIP_WRAP_TRAILER_SIZE + ZIP_IEND_CHUNK_SIZE> tail{};
	std::copy_n(archive.data() + (crc_index - OVERLAP), OVERLAP + ZIP_WRAP_TRAILER_SIZE, tail.begin());
	std::copy_n(iend.data(), ZIP_IEND_CHUNK_SIZE, tail.begin() + OVERLAP + ZIP_WRAP_TRAILER_SIZE);
	for (std::size_t pos = 0; pos + 4 <= tail.size(); ++pos) {
		if (hasLe32Signature(tail, pos, ZIP_END_CENTRAL_DIRECTORY_SIGNATURE)) {
			fail("Embed Error: The final IDAT CRC forms a ZIP end-of-central-directory signature. "
				 "Change the archive or cover image slightly and try again.");
		}
	}
	if (eocd_index >= ZIP_WRAP_PREFIX_SIZE + ZIP64_LOCATOR_SIZE
		&& hasLe32Signature(archive, eocd_index - ZIP64_LOCATOR_SIZE, ZIP64_END_CENTRAL_DIRECTORY_LOCATOR_SIGNATURE)) {
		fail("Embed Error: Rebasing the archive's offsets for this cover image forms a ZIP64 locator "
			 "signature before the end-of-central-directory record. Change the archive or the cover "
			 "image and try again.");
	}
}

} // anonymous namespace

std::array<std::span<const Byte>, 5> PolyglotImage::parts() const {
	if (script_chunk.size() < CHUNK_FIELDS_COMBINED_LENGTH || !endsWithCanonicalIend(image)) {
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

PolyglotImage embedChunks(
	vBytes image_vec, vBytes script_vec, ByteBuffer archive_vec,
	std::span<const VerifiedStoredSpan> verified_stored) {
	if (image_vec.size() < ICCP_CHUNK_INDEX + ZIP_IEND_CHUNK_SIZE) {
		fail("Embed Error: Optimized PNG is too small for chunk insertion.");
	}
	if (script_vec.size() < CHUNK_FIELDS_COMBINED_LENGTH) fail("Embed Error: Script chunk is truncated.");
	if (archive_vec.size() < CHUNK_FIELDS_COMBINED_LENGTH) fail("Embed Error: Archive chunk is truncated.");
	if (!endsWithCanonicalIend(image_vec)) {
		fail("Embed Error: Optimized PNG does not end with a canonical IEND chunk.");
	}
	const std::size_t archive_data_size = archive_vec.size() - CHUNK_FIELDS_COMBINED_LENGTH;
	if (archive_data_size > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
		fail("Embed Error: Archive chunk exceeds PNG 31-bit length limit.");
	}
	writeBe32(archive_vec, 0, archive_data_size);
	archive_vec[4] = 'I'; archive_vec[5] = 'D'; archive_vec[6] = 'A'; archive_vec[7] = 'T';

	const std::size_t zip_base = checkedAdd(
		checkedAdd(image_vec.size() - ZIP_IEND_CHUNK_SIZE, script_vec.size(), "ZIP Error: Base offset overflow."),
		ZIP_WRAP_PREFIX_SIZE, "ZIP Error: Base offset overflow.");
	const RebasedDirectory rebased = fixZipOffsets(archive_vec, zip_base);
	writeArchiveChunkCrc(archive_vec, rebased.central_start, verified_stored);
	ensureEocdIsStillSelected(archive_vec, rebased.eocd_index, std::span<const Byte>(image_vec).last(ZIP_IEND_CHUNK_SIZE));
	return {std::move(image_vec), std::move(script_vec), std::move(archive_vec)};
}

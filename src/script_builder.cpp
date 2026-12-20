#include "script_builder_internal.h"

#include <algorithm>
#include <array>
#include <stdexcept>

using script_builder_internal::buildScriptText;

namespace {

static_assert(MAX_SCRIPT_SIZE < 0x0A00,
	"iCCP length high bytes must stay below the lowest shell problem byte (0x0A)");

constexpr std::size_t SCRIPT_INDEX = 0x16;
constexpr std::size_t ICCP_CHUNK_NAME_INDEX = 0x04;
constexpr std::size_t ICCP_CHUNK_NAME_LENGTH = 4;
constexpr std::size_t ICCP_CRC_INDEX_DIFF = 8;
constexpr std::size_t LENGTH_FIELD_SIZE = 4;
constexpr std::size_t LENGTH_INDEX = 0;
constexpr std::size_t PAD_OFFSET = 8;
constexpr std::size_t MAX_PAD_ATTEMPTS = 32;
constexpr Byte PAD_BYTE = '.';

constexpr auto ICCP_CHUNK_SKELETON = std::to_array<Byte>({
	0x00, 0x00, 0x00, 0x00, 0x69, 0x43, 0x43, 0x50,
	0x44, 0x56, 0x5A, 0x49, 0x50, 0x5F, 0x5F, 0x00,
	0x00, 0x0D, 0x52, 0x45, 0x4D, 0x3B, 0x0D, 0x0A,
	0x00, 0x00, 0x00, 0x00
});

void padChunkLengthUntilLinuxSafe(vBytes& script_vec, std::size_t& chunk_data_size) {
	std::size_t pad_attempts = 0;

	while (std::ranges::any_of(std::span<const Byte>(script_vec).first(LENGTH_FIELD_SIZE), isLinuxProblemMetacharacter)) {
		if (++pad_attempts > MAX_PAD_ATTEMPTS) {
			throw std::runtime_error("Script Error: Could not make iCCP chunk length Linux-safe.");
		}

		const auto pad_position = script_vec.begin()
			+ static_cast<vBytes::difference_type>(chunk_data_size + PAD_OFFSET);
		script_vec.insert(pad_position, PAD_BYTE);

		chunk_data_size = script_vec.size() - CHUNK_FIELDS_COMBINED_LENGTH;
		writeBe32(script_vec, LENGTH_INDEX, chunk_data_size);
	}
}

void writeChunkCrc(vBytes& script_vec, std::size_t chunk_data_size) {
	const std::size_t iccp_chunk_length = chunk_data_size + ICCP_CHUNK_NAME_LENGTH;
	const uint32_t crc = crc32Update(0, std::span<const Byte>(script_vec).subspan(ICCP_CHUNK_NAME_INDEX, iccp_chunk_length));
	const std::size_t crc_index = chunk_data_size + ICCP_CRC_INDEX_DIFF;

	writeBe32(script_vec, crc_index, crc);
}

}  // namespace

// ============================================================================
// Public: Build the extraction script chunk (iCCP)
// ============================================================================

vBytes buildExtractionScript(
	FileType file_type,
	const std::string& first_filename,
	const UserArguments& user_args) {

	const std::string script_text = buildScriptText(file_type, first_filename, user_args);

	vBytes script_vec;
	script_vec.reserve(ICCP_CHUNK_SKELETON.size() + script_text.size() + MAX_PAD_ATTEMPTS);
	script_vec.assign(ICCP_CHUNK_SKELETON.begin(), ICCP_CHUNK_SKELETON.end());
	script_vec.insert(script_vec.begin() + SCRIPT_INDEX, script_text.begin(), script_text.end());

	std::size_t chunk_data_size = script_vec.size() - CHUNK_FIELDS_COMBINED_LENGTH;
	writeBe32(script_vec, LENGTH_INDEX, chunk_data_size);
	if (chunk_data_size > MAX_SCRIPT_SIZE) {
		throw std::runtime_error("Script Size Error: Extraction script exceeds size limit.");
	}

	// If any byte of the chunk length is a problematic metacharacter for
	// the extraction script, pad the chunk until all four length bytes are safe.
	padChunkLengthUntilLinuxSafe(script_vec, chunk_data_size);

	if (chunk_data_size > MAX_SCRIPT_SIZE) {
		throw std::runtime_error("Script Size Error: Extraction script exceeds size limit.");
	}

	writeChunkCrc(script_vec, chunk_data_size);
	return script_vec;
}

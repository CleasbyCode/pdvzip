#include "script_builder_internal.h"

#include <algorithm>
#include <array>

namespace {

static_assert(MAX_SCRIPT_SIZE < 0x0A00,
	"iCCP length high bytes must stay below the lowest shell problem byte (0x0A)");

constexpr std::size_t
	SCRIPT_INDEX          = 0x16,
	ICCP_CHUNK_NAME_INDEX = 0x04,
	ICCP_CHUNK_NAME_LEN   = 4,
	ICCP_DATA_END_OFFSET  = 8,
	MAX_PAD_ATTEMPTS      = 32;

constexpr auto ICCP_CHUNK_SKELETON = std::to_array<Byte>({
	0x00, 0x00, 0x00, 0x00, 0x69, 0x43, 0x43, 0x50,
	0x44, 0x56, 0x5A, 0x49, 0x50, 0x5F, 0x5F, 0x00,
	0x00, 0x0D, 0x52, 0x45, 0x4D, 0x3B, 0x0D, 0x0A,
	0x00, 0x00, 0x00, 0x00
});

void checkScriptSize(std::size_t size) {
	if (size > MAX_SCRIPT_SIZE) fail("Script Size Error: Extraction script exceeds size limit.");
}

}  // namespace

vBytes buildExtractionScript(
	FileType file_type, const std::string& first_filename, const UserArguments& user_args) {
	const std::string script_text = script_builder_internal::buildScriptText(file_type, first_filename, user_args);

	vBytes out;
	out.reserve(ICCP_CHUNK_SKELETON.size() + script_text.size() + MAX_PAD_ATTEMPTS);
	out.assign(ICCP_CHUNK_SKELETON.begin(), ICCP_CHUNK_SKELETON.end());
	out.insert(out.begin() + SCRIPT_INDEX, script_text.begin(), script_text.end());

	std::size_t data_size = out.size() - CHUNK_FIELDS_COMBINED_LENGTH;
	checkScriptSize(data_size);
	writeBe32(out, 0, data_size);

	std::size_t pad_attempts = 0;
	while (std::ranges::any_of(std::span<const Byte>(out).first(4), isLinuxProblemMetacharacter)) {
		if (++pad_attempts > MAX_PAD_ATTEMPTS) {
			fail("Script Error: Could not make iCCP chunk length Linux-safe.");
		}
		out.insert(out.begin() + static_cast<vBytes::difference_type>(data_size + ICCP_DATA_END_OFFSET), Byte{'.'});
		data_size = out.size() - CHUNK_FIELDS_COMBINED_LENGTH;
		writeBe32(out, 0, data_size);
	}
	checkScriptSize(data_size);

	const uint32_t crc = crc32Update(
		0, std::span<const Byte>(out).subspan(ICCP_CHUNK_NAME_INDEX, data_size + ICCP_CHUNK_NAME_LEN));
	writeBe32(out, data_size + ICCP_DATA_END_OFFSET, crc);
	return out;
}

#include "crc32.h"
#include "lodepng/lodepng.h"
#include "scoped_thread.h"

#include <array>

#include <libdeflate.h>
#include <zlib.h>

std::uint32_t crc32Update(std::uint32_t crc, std::span<const Byte> data) noexcept {
	return data.empty() ? crc : libdeflate_crc32(crc, data.data(), data.size());
}

std::uint32_t crc32Combine(std::uint32_t crc1, std::uint32_t crc2, std::size_t len2) noexcept {
	static_assert(sizeof(z_off_t) >= sizeof(std::size_t));
	return static_cast<std::uint32_t>(::crc32_combine(crc1, crc2, static_cast<z_off_t>(len2)));
}

std::uint32_t crc32Parallel(std::span<const Byte> data) noexcept {
	if (data.size() < PARALLEL_SLICE_THRESHOLD) return crc32Update(0, data);
	std::array<std::uint32_t, MAX_SLICES> partials{};
	std::array<std::size_t, MAX_SLICES> lengths{};
	forEachSlice(data.size(), [&](std::size_t idx, std::size_t off, std::size_t len) {
		partials[idx] = crc32Update(0, data.subspan(off, len));
		lengths[idx] = len;
	});
	std::uint32_t combined = partials[0];
	for (std::size_t i = 1; i < MAX_SLICES && lengths[i] != 0; ++i) {
		combined = crc32Combine(combined, partials[i], lengths[i]);
	}
	return combined;
}

unsigned lodepng_crc32(const unsigned char* data, std::size_t length) {
	return libdeflate_crc32(0, data, length);
}

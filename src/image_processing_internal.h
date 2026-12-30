#pragma once

#include "pdvzip.h"
#include "lodepng/lodepng.h"

#include <cstdlib>
#include <memory>
#include <span>

namespace image_processing_internal {

constexpr unsigned MIN_IMAGE_DIMENSION = 68;
constexpr std::size_t MAX_PALETTE_ENTRIES = 256;
constexpr std::size_t RGBA_COMPONENTS = 4;
constexpr unsigned PNG_ZLIB_TRAILING_DATA_ERROR = 1000;

struct ScopedLodePngState : LodePNGState {
	ScopedLodePngState() noexcept { lodepng_state_init(this); }
	~ScopedLodePngState() { lodepng_state_cleanup(this); }
	ScopedLodePngState(const ScopedLodePngState&) = delete;
	ScopedLodePngState& operator=(const ScopedLodePngState&) = delete;
};

void useSystemZlib(LodePNGState& state);
void useFastInflate(LodePNGState& state);
void useTruecolorDeflate(LodePNGState& state);

struct PngBufferDeleter {
	void operator()(unsigned char* ptr) const noexcept { std::free(ptr); }
};
using PngBufferPtr = std::unique_ptr<unsigned char, PngBufferDeleter>;

[[nodiscard]] inline unsigned encodePngWithState(
	vBytes& dst, const Byte* pixels, unsigned width, unsigned height, LodePNGState& state) {
	unsigned char* buffer = nullptr;
	std::size_t size = 0;
	const unsigned error = lodepng_encode(&buffer, &size, pixels, width, height, &state);
	const PngBufferPtr guard(buffer);
	if (!error) dst.assign(buffer, buffer + size);
	return error;
}

inline void throwLodepngError(std::string_view context, unsigned error, bool include_error_text = false) {
	if (!error) return;
	if (error == PNG_ZLIB_TRAILING_DATA_ERROR) {
		fail("PNG Error: IDAT data continues after the end of its zlib stream. The cover image may already be a pdvzip output; use the original PNG instead.");
	}
	if (include_error_text) failText(context, " ", error, ": ", lodepng_error_text(error));
	failText(context, ": ", error);
}

inline void copyPalette(const Byte* palette, std::size_t count, LodePNGColorMode& target) {
	if (count > 0 && palette == nullptr) fail("LodePNG palette setup error: source palette is null");
	for (std::size_t i = 0; i < count; ++i) {
		const Byte* p = palette + i * RGBA_COMPONENTS;
		throwLodepngError("LodePNG palette setup error", lodepng_palette_add(&target, p[0], p[1], p[2], p[3]));
	}
}

[[nodiscard]] inline std::size_t checkedPaletteIndexCount(
	std::span<const Byte> packed, unsigned width, unsigned height, unsigned bitdepth) {
	if (bitdepth != 1 && bitdepth != 2 && bitdepth != 4 && bitdepth != 8) {
		fail("Image Error: Unsupported palette bit depth.");
	}
	const std::size_t pixels = checkedMultiply(width, height, "Image Error: Image dimensions overflow.");
	const std::size_t bits = checkedMultiply(pixels, bitdepth, "Image Error: Image dimensions overflow.");
	if (packed.size() < bits / 8 + (bits % 8 != 0)) fail("Image Error: Decoded image buffer is truncated.");
	return pixels;
}

struct PixelReleaseHook {
	void* context = nullptr;
	void (*release_fn)(void*) noexcept = nullptr;
	void release() noexcept {
		if (release_fn) {
			release_fn(context);
			release_fn = nullptr;
		}
	}
};

void resizeDecodedImage(
	vBytes& image_file_vec, std::span<const Byte> pixels, unsigned width, unsigned height,
	const LodePNGColorMode& color, unsigned new_width, unsigned new_height,
	PixelReleaseHook release_source = {});

}  // namespace image_processing_internal

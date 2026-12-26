#pragma once

#include "pdvzip.h"
#include "lodepng/lodepng.h"

#include <cstdlib>
#include <memory>
#include <span>
#include <stdexcept>

namespace image_processing_internal {

constexpr unsigned MIN_IMAGE_DIMENSION = 68;
constexpr std::size_t MAX_PALETTE_ENTRIES = 256;
constexpr std::size_t RGBA_COMPONENTS = 4;

// RAII wrapper around LodePNG's C LodePNGState (the trimmed LodePNG has no C++
// wrapper layer).
struct ScopedLodePngState : LodePNGState {
	ScopedLodePngState() noexcept { lodepng_state_init(this); }
	~ScopedLodePngState() { lodepng_state_cleanup(this); }
	ScopedLodePngState(const ScopedLodePngState&) = delete;
	ScopedLodePngState& operator=(const ScopedLodePngState&) = delete;
};

// Route the state's PNG inflate and deflate through the system zlib
// (png_zlib.cpp). Required for every LodePNGState: the trimmed LodePNG has no
// zlib of its own.
void useSystemZlib(LodePNGState& state);

// Then switch the state's inflate to the faster decoder, which accepts some
// malformed streams. Only for covers whose own IDAT can never reach the output.
void useFastInflate(LodePNGState& state);

// Then switch the state's deflate to the faster encoder for truecolor pixels.
void useTruecolorDeflate(LodePNGState& state);

struct PngBufferDeleter {
	void operator()(unsigned char* ptr) const noexcept {
		std::free(ptr);
	}
};

using PngBufferPtr = std::unique_ptr<unsigned char, PngBufferDeleter>;

[[nodiscard]] inline unsigned encodePngWithState(
	vBytes& dst,
	const Byte* pixels,
	unsigned width,
	unsigned height,
	LodePNGState& state) {
	unsigned char* buffer = nullptr;
	std::size_t size = 0;
	const unsigned error = lodepng_encode(&buffer, &size, pixels, width, height, &state);
	const PngBufferPtr guard(buffer);
	if (!error) {
		dst.assign(buffer, buffer + size);
	}
	return error;
}

// Returned by the inflate hook (png_zlib.cpp) when IDAT data continues after
// the end of its zlib stream, as in a pdvzip output, whose ZIP sits in its last
// IDAT. Outside LodePNG's own codes, so it gets its own message below.
constexpr unsigned PNG_ZLIB_TRAILING_DATA_ERROR = 1000;

inline void throwLodepngError(std::string_view context, unsigned error, bool include_error_text = false) {
	if (!error) return;
	if (error == PNG_ZLIB_TRAILING_DATA_ERROR) {
		throw std::runtime_error("PNG Error: IDAT data continues after the end of its zlib stream. The cover image may already be a pdvzip output; use the original PNG instead.");
	}
	throw std::runtime_error(include_error_text
		? concatText(context, " ", error, ": ", lodepng_error_text(error))
		: concatText(context, ": ", error));
}

inline void copyPalette(const Byte* palette, std::size_t count, LodePNGColorMode& target) {
	if (count > 0 && palette == nullptr) {
		throw std::runtime_error("LodePNG palette setup error: source palette is null");
	}
	for (std::size_t i = 0; i < count; ++i) {
		const Byte* const p = palette + i * RGBA_COMPONENTS;
		throwLodepngError("LodePNG palette setup error", lodepng_palette_add(&target, p[0], p[1], p[2], p[3]));
	}
}

// The pixel count of LodePNG's raw indices, after checking the bit depth and
// that `packed` holds every index. Sub-byte depths are packed MSB first with no
// padding between scanlines.
[[nodiscard]] inline std::size_t checkedPaletteIndexCount(
	std::span<const Byte> packed, unsigned width, unsigned height, unsigned bitdepth) {
	if (bitdepth != 1 && bitdepth != 2 && bitdepth != 4 && bitdepth != 8) {
		throw std::runtime_error("Image Error: Unsupported palette bit depth.");
	}
	const std::size_t pixel_count = checkedMultiply(width, height, "Image Error: Image dimensions overflow.");
	const std::size_t packed_bits = checkedMultiply(pixel_count, bitdepth, "Image Error: Image dimensions overflow.");
	if (packed.size() < packed_bits / 8 + (packed_bits % 8 != 0)) {
		throw std::runtime_error("Image Error: Decoded image buffer is truncated.");
	}
	return pixel_count;
}

// Optional callback letting callers drop an owned source pixel buffer as soon
// as resizeDecodedImage finishes reading from it (before PNG encoding runs).
struct PixelReleaseHook {
	void* context = nullptr;
	void (*release_fn)(void*) noexcept = nullptr;

	void release() noexcept {
		if (release_fn != nullptr) {
			release_fn(context);
			release_fn = nullptr;
		}
	}
};

// Resample pixels that are already decoded and re-encode them into
// image_file_vec. color describes the pixels, and the new PNG keeps it, except
// that an RGB color key becomes RGBA. Spares callers that hold the pixels a
// decode.
void resizeDecodedImage(vBytes& image_file_vec, std::span<const Byte> pixels, unsigned width, unsigned height,
                        const LodePNGColorMode& color, unsigned new_width, unsigned new_height,
                        PixelReleaseHook release_source = {});

}  // namespace image_processing_internal

#pragma once

#include "pdvzip.h"
#include "lodepng/lodepng.h"

#include <cstdlib>
#include <memory>
#include <ranges>
#include <span>
#include <stdexcept>

namespace image_processing_internal {

constexpr std::size_t RGBA_COMPONENTS = 4;

// RAII wrapper around LodePNG's C LodePNGState so LODEPNG_NO_COMPILE_CPP can
// omit LodePNG's C++ vector wrapper layer.
struct ScopedLodePngState : LodePNGState {
	ScopedLodePngState() noexcept { lodepng_state_init(this); }
	~ScopedLodePngState() { lodepng_state_cleanup(this); }
	ScopedLodePngState(const ScopedLodePngState&) = delete;
	ScopedLodePngState& operator=(const ScopedLodePngState&) = delete;
};

// Route the state's PNG inflate and deflate through the system zlib
// (png_zlib.cpp). Required for every LodePNGState: LodePNG's own zlib is
// not compiled in.
void useSystemZlib(LodePNGState& state);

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
	for (const auto p : std::span(palette, count * RGBA_COMPONENTS) | std::views::chunk(RGBA_COMPONENTS)) {
		throwLodepngError("LodePNG palette setup error", lodepng_palette_add(&target, p[0], p[1], p[2], p[3]));
	}
}

// Visit each palette index in lodepng's raw indexed output. Sub-byte depths
// are packed MSB first with no padding between scanlines.
// Returns the pixel count after checking the bit depth and that `packed`
// holds every index.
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

template <typename Visit>
void forEachPaletteIndex(std::span<const Byte> packed, unsigned width, unsigned height, unsigned bitdepth, Visit visit) {
	const std::size_t pixel_count = checkedPaletteIndexCount(packed, width, height, bitdepth);
	const unsigned mask = (1u << bitdepth) - 1;
	for (std::size_t i = 0, bit = 0; i < pixel_count; ++i, bit += bitdepth) {
		const unsigned shift = 8 - bitdepth - static_cast<unsigned>(bit % 8);
		visit(static_cast<Byte>((packed[bit / 8] >> shift) & mask));
	}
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
// image_file_vec. pixel_mode describes the buffer (a native decode, or RGBA
// decoded from an RGB PNG); png_color is the PNG mode to keep, except that an
// RGB color key becomes RGBA. Spares callers that hold the pixels a decode.
void resizeDecodedImage(vBytes& image_file_vec, std::span<const Byte> pixels, unsigned width, unsigned height,
                        const LodePNGColorMode& pixel_mode, const LodePNGColorMode& png_color,
                        unsigned new_width, unsigned new_height,
                        PixelReleaseHook release_source = {});

}  // namespace image_processing_internal

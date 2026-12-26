// PNG fixtures shared by the image tests. The program's LodePNG decodes to and
// encodes from a PNG's own pixel format and cannot write interlaced images, so
// the RGBA expansion, index packing and Adam7 encoder the tests need are here.

#pragma once

#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <zlib.h>

namespace {

using Pixel = std::array<Byte, 4>;

inline void require(bool condition, std::string_view message) {
	if (!condition) throw std::runtime_error(std::string(message));
}

inline void checkLodepng(unsigned error) {
	if (error) throw std::runtime_error(lodepng_error_text(error));
}

inline void append32(vBytes& bytes, std::uint32_t value) {
	for (unsigned shift : {24, 16, 8, 0}) bytes.push_back(static_cast<Byte>(value >> shift));
}

inline void appendChunk(vBytes& png, std::string_view type, std::span<const Byte> data) {
	require(type.size() == 4, "invalid fixture chunk name");
	append32(png, static_cast<std::uint32_t>(data.size()));
	const std::size_t crc_start = png.size();
	png.insert(png.end(), type.begin(), type.end());
	png.insert(png.end(), data.begin(), data.end());
	append32(png, lodepng_crc32(png.data() + crc_start, data.size() + 4));
}

inline vBytes compressed(const vBytes& data) {
	uLongf size = compressBound(static_cast<uLong>(data.size()));
	vBytes result(size);
	require(compress2(result.data(), &size, data.data(), static_cast<uLong>(data.size()), Z_BEST_SPEED) == Z_OK,
		"fixture compression failed");
	result.resize(size);
	return result;
}

// Decodes to the PNG's own pixel format, which state.info_png.color describes.
inline unsigned decodePng(vBytes& out, unsigned& width, unsigned& height, LodePNGState& state, const vBytes& png) {
	unsigned char* raw = nullptr;
	const unsigned error = lodepng_decode(&raw, &width, &height, &state, png.data(), png.size());
	const image_processing_internal::PngBufferPtr guard(raw);
	if (!error) {
		out.assign(raw, raw + lodepng_get_raw_size(width, height, &state.info_png.color));
	}
	return error;
}

inline unsigned indexAt(const vBytes& packed, std::size_t pixel, unsigned depth) {
	const std::size_t bit = pixel * depth;
	return (packed[bit / 8] >> (8 - depth - bit % 8)) & ((1U << depth) - 1);
}

// One byte per index to LodePNG's raw layout: MSB first, no row padding.
inline vBytes packIndices(const vBytes& indices, unsigned depth) {
	vBytes packed((indices.size() * depth + 7) / 8);
	for (std::size_t i = 0; i < indices.size(); ++i) {
		const std::size_t bit = i * depth;
		packed[bit / 8] |= static_cast<Byte>(indices[i] << (8 - depth - bit % 8));
	}
	return packed;
}

inline vBytes toRgba(const vBytes& pixels, std::size_t count, const LodePNGColorMode& mode) {
	vBytes rgba;
	rgba.reserve(count * 4);
	const unsigned channels = lodepng_get_channels(&mode);
	for (std::size_t i = 0; i < count; ++i) {
		Pixel pixel{0, 0, 0, 255};
		if (mode.colortype == LCT_PALETTE) {
			const unsigned index = indexAt(pixels, i, mode.bitdepth);
			require(index < mode.palettesize, "decoded index has no palette entry");
			std::copy_n(mode.palette + index * 4, 4, pixel.begin());
		} else {
			std::copy_n(pixels.data() + i * channels, channels, pixel.begin());
			if (mode.key_defined && pixel[0] == mode.key_r && pixel[1] == mode.key_g && pixel[2] == mode.key_b) {
				pixel[3] = 0;
			}
		}
		rgba.insert(rgba.end(), pixel.begin(), pixel.end());
	}
	return rgba;
}

// A decoded PNG with its pixels expanded to RGBA.
struct Decoded {
	vBytes pixels;
	unsigned width{};
	unsigned height{};
	image_processing_internal::ScopedLodePngState state;

	explicit Decoded(const vBytes& png) {
		image_processing_internal::useSystemZlib(state);
		vBytes native;
		checkLodepng(decodePng(native, width, height, state, png));
		pixels = toRgba(native, static_cast<std::size_t>(width) * height, state.info_png.color);
	}
};

// Rewrites a non-interlaced PNG as an Adam7 one; `pixels` are its raw pixels.
// Rows use the Up filter, so de-interlacing also meets filtered passes.
inline vBytes interlaced(const vBytes& png, const vBytes& pixels, unsigned width, unsigned height, unsigned bpp) {
	struct Pass { unsigned x, y, dx, dy; };
	constexpr std::array<Pass, 7> PASSES{{
		{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}
	}};
	vBytes scanlines;
	for (const Pass& pass : PASSES) {
		vBytes previous;
		for (unsigned y = pass.y; y < height; y += pass.dy) {
			vBytes row;
			unsigned bits = 0;
			for (unsigned x = pass.x; x < width; x += pass.dx) {
				const std::size_t first = (static_cast<std::size_t>(y) * width + x) * bpp;
				for (std::size_t bit = first; bit < first + bpp; ++bit, ++bits) {
					if (bits % 8 == 0) row.push_back(0);
					row.back() |= static_cast<Byte>((pixels[bit / 8] >> (7 - bit % 8) & 1) << (7 - bits % 8));
				}
			}
			if (row.empty()) continue;
			previous.resize(row.size());
			scanlines.push_back(2);
			for (std::size_t i = 0; i < row.size(); ++i) scanlines.push_back(static_cast<Byte>(row[i] - previous[i]));
			previous = row;
		}
	}

	vBytes result(png.begin(), png.begin() + 8);
	for (std::size_t offset = 8; offset < png.size();) {
		const std::size_t size = readBe32(png, offset);
		const std::string_view type(reinterpret_cast<const char*>(png.data() + offset + 4), 4);
		vBytes data(png.data() + offset + 8, png.data() + offset + 8 + size);
		if (type == "IHDR") data.back() = 1;
		if (type == "IDAT") data = compressed(scanlines);
		appendChunk(result, type, data);
		offset += size + 12;
	}
	return result;
}

// Encodes raw pixels in the format state.info_png.color describes.
inline vBytes encodePng(LodePNGState& state, const vBytes& pixels, unsigned width, unsigned height, bool interlace = false) {
	image_processing_internal::useSystemZlib(state);
	vBytes png;
	checkLodepng(image_processing_internal::encodePngWithState(png, pixels.data(), width, height, state));
	return interlace ? interlaced(png, pixels, width, height, lodepng_get_bpp(&state.info_png.color)) : png;
}

} // namespace

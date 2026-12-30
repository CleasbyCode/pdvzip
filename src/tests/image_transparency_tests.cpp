// Regression tests for transparency-preserving PNG resampling (review issue 6).
// From the source directory:
/*
g++ -std=c++23 -O1 -I. \
  tests/image_transparency_tests.cpp image_processing.cpp image_resize.cpp \
  png_zlib.cpp binary_utils.cpp crc32.cpp lodepng/lodepng.cpp -ldeflate -lz \
  -o /tmp/pdvzip-image-transparency-tests
*/

#include "png_fixtures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <zlib.h>

namespace {

vBytes encodeTruecolor(const vBytes& pixels, unsigned width, unsigned height,
	LodePNGColorType mode, bool transparent_key = false, Pixel key = {}) {
	image_processing_internal::ScopedLodePngState state;
	LodePNGColorMode& color = state.info_png.color;
	color.colortype = mode;
	color.key_defined = transparent_key;
	color.key_r = key[0];
	color.key_g = key[1];
	color.key_b = key[2];
	return encodePng(state, pixels, width, height);
}

vBytes alternatingPixels(unsigned width, unsigned height, LodePNGColorType mode,
	Pixel left, Pixel right) {
	const unsigned channels = mode == LCT_RGBA ? 4 : 3;
	vBytes pixels(static_cast<std::size_t>(width) * height * channels);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			const Pixel& pixel = x % 2 ? right : left;
			const auto start = pixels.begin() + (static_cast<std::size_t>(y) * width + x) * channels;
			std::copy_n(pixel.begin(), channels, start);
		}
	}
	return pixels;
}

void requireSolid(const Decoded& image, Pixel expected) {
	require(image.width == 68 && image.height == 68, "unexpected resized dimensions");
	for (std::size_t offset = 0; offset < image.pixels.size(); offset += 4) {
		require(std::equal(expected.begin(), expected.end(), image.pixels.begin() + offset),
			"resized pixel differs from analytic alpha-weighted result");
	}
}

// Decode a PNG in its own color type and resize it, as optimizeImage() does
// with the pixels it has already decoded.
void resizeImage(vBytes& png, unsigned new_width, unsigned new_height) {
	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	vBytes pixels;
	unsigned width = 0;
	unsigned height = 0;
	checkLodepng(decodePng(pixels, width, height, state, png));
	image_processing_internal::resizeDecodedImage(png, pixels, width, height,
		state.info_png.color, new_width, new_height);
}

void testHalfCoverage(LodePNGColorType mode) {
	const vBytes pixels = alternatingPixels(136, 68, mode,
		Pixel{0, 0, 0, 0}, Pixel{255, 255, 255, 255});
	vBytes png = encodeTruecolor(pixels, 136, 68, mode, mode == LCT_RGB);
	resizeImage(png, 68, 68);
	const Decoded image(png);
	requireSolid(image, Pixel{255, 255, 255, 128});
	require(image.state.info_png.color.colortype == LCT_RGBA,
		"fractional coverage requires RGBA output");
	require(!image.state.info_png.color.key_defined, "RGBA output retains an obsolete color key");
}

void testPartialAlpha() {
	vBytes png = encodeTruecolor(alternatingPixels(136, 68, LCT_RGBA,
		Pixel{255, 0, 0, 64}, Pixel{0, 0, 255, 192}), 136, 68, LCT_RGBA);
	resizeImage(png, 68, 68);
	// Equal spatial weights give alpha 128; the visible red:blue ratio is 1:3.
	requireSolid(Decoded(png), Pixel{64, 0, 191, 128});
}

void testTwoDimensionalAlpha() {
	constexpr std::array<Pixel, 4> tile{
		Pixel{0, 0, 0, 0}, Pixel{255, 0, 0, 64},
		Pixel{0, 255, 0, 128}, Pixel{0, 0, 255, 192}};
	vBytes pixels(136 * 136 * 4);
	for (unsigned y = 0; y < 136; ++y) {
		for (unsigned x = 0; x < 136; ++x) {
			const Pixel& pixel = tile[(y % 2) * 2 + x % 2];
			std::copy(pixel.begin(), pixel.end(), pixels.begin() + (y * 136 + x) * 4);
		}
	}
	vBytes png = encodeTruecolor(pixels, 136, 136, LCT_RGBA);
	resizeImage(png, 68, 68);
	// Four equal spatial weights give alpha 96 and visible RGB proportions 1:2:3.
	requireSolid(Decoded(png), Pixel{43, 85, 128, 96});
}

void testTransparentHiddenColors() {
	vBytes png = encodeTruecolor(alternatingPixels(136, 68, LCT_RGBA,
		Pixel{255, 17, 0, 0}, Pixel{0, 93, 255, 0}), 136, 68, LCT_RGBA);
	resizeImage(png, 68, 68);
	requireSolid(Decoded(png), Pixel{0, 0, 0, 0});
}

void testColoredTransparencyKey() {
	constexpr Pixel key{12, 34, 56, 0};
	for (const Pixel other : {Pixel{99, 34, 56, 255}, Pixel{12, 99, 56, 255}, Pixel{12, 34, 99, 255}}) {
		vBytes png = encodeTruecolor(alternatingPixels(136, 68, LCT_RGB, key, other), 136, 68, LCT_RGB, true, key);
		resizeImage(png, 68, 68);
		requireSolid(Decoded(png), Pixel{other[0], other[1], other[2], 128});
	}
}

void testPaletteConversionColorKeyChannels() {
	// Exercise RGB+tRNS -> palette conversion with colors differing from the key
	// in only red, only green, or only blue so every channel comparison is required.
	constexpr unsigned W = 68, H = 68;
	constexpr Pixel key{12, 34, 56, 0};
	constexpr std::array<Pixel, 4> expected = {{
		{12, 34, 56, 0},    // exact key match -> transparent
		{99, 34, 56, 255},  // differs only in red -> opaque
		{12, 99, 56, 255},  // differs only in green -> opaque
		{12, 34, 99, 255},  // differs only in blue -> opaque
	}};
	vBytes pixels(static_cast<std::size_t>(W) * H * 3);
	for (unsigned y = 0; y < H; ++y) {
		for (unsigned x = 0; x < W; ++x) {
			const Pixel& px = expected[x % 4];
			const std::size_t off = (static_cast<std::size_t>(y) * W + x) * 3;
			pixels[off] = px[0];
			pixels[off + 1] = px[1];
			pixels[off + 2] = px[2];
		}
	}
	vBytes png = encodeTruecolor(pixels, W, H, LCT_RGB, true, key);
	optimizeImage(png);
	const Decoded decoded(png);
	require(decoded.state.info_png.color.colortype == LCT_PALETTE,
		"low-color RGB+tRNS should convert to palette");
	require(decoded.width == W && decoded.height == H, "unexpected dimensions after palette conversion");
	for (unsigned y = 0; y < H; ++y) {
		for (unsigned x = 0; x < W; ++x) {
			const Pixel& exp = expected[x % 4];
			const std::size_t off = (static_cast<std::size_t>(y) * W + x) * 4;
			if (exp[3] == 0) {
				require(decoded.pixels[off + 3] == 0,
					"exact RGB color-key pixel lost transparency during palette conversion");
			} else {
				require(std::equal(exp.begin(), exp.end(), decoded.pixels.begin() + static_cast<std::ptrdiff_t>(off)),
					"near-key RGB pixel (single-channel difference) was misclassified during palette conversion");
			}
		}
	}
}

void testOpaqueRgb() {
	vBytes png = encodeTruecolor(alternatingPixels(136, 68, LCT_RGB,
		Pixel{0, 0, 0, 255}, Pixel{255, 255, 255, 255}), 136, 68, LCT_RGB);
	resizeImage(png, 68, 68);
	const Decoded image(png);
	requireSolid(image, Pixel{128, 128, 128, 255});
	require(image.state.info_png.color.colortype == LCT_RGB,
		"opaque RGB output unnecessarily changes color type");
}

void testOpaqueRgba() {
	vBytes png = encodeTruecolor(alternatingPixels(136, 68, LCT_RGBA,
		Pixel{0, 0, 0, 255}, Pixel{255, 255, 255, 255}), 136, 68, LCT_RGBA);
	resizeImage(png, 68, 68);
	requireSolid(Decoded(png), Pixel{128, 128, 128, 255});
}

void testPaletteTransparency() {
	image_processing_internal::ScopedLodePngState state;
	LodePNGColorMode& color = state.info_png.color;
	color.colortype = LCT_PALETTE;
	color.bitdepth = 1;
	checkLodepng(lodepng_palette_add(&color, 255, 0, 0, 0));
	checkLodepng(lodepng_palette_add(&color, 0, 255, 0, 255));
	vBytes indices(136 * 68);
	constexpr std::array<Byte, 4> pattern{1, 0, 0, 1};
	for (unsigned y = 0; y < 68; ++y) {
		for (unsigned x = 0; x < 136; ++x) indices[y * 136 + x] = pattern[x % 4];
	}
	vBytes png = encodePng(state, packIndices(indices, 1), 136, 68);
	resizeImage(png, 68, 68);
	const Decoded image(png);
	require(image.state.info_png.color.colortype == LCT_PALETTE,
		"indexed image was promoted instead of using nearest-neighbor sampling");
	require(image.state.info_png.color.bitdepth == 1, "indexed bit depth changed");
	require(image.width == 68 && image.height == 68, "indexed resize dimensions changed");
	for (unsigned y = 0; y < 68; ++y) {
		for (unsigned x = 0; x < 68; ++x) {
			const Pixel expected = x % 2 ? Pixel{0, 255, 0, 255} : Pixel{255, 0, 0, 0};
			require(std::equal(expected.begin(), expected.end(), image.pixels.begin() + (y * 68 + x) * 4),
				"indexed nearest-neighbor color or transparency changed");
		}
	}
}

void requireLinuxSafeIhdr(const vBytes& png) {
	for (const auto& [first, last] : {std::pair{16, 24}, std::pair{29, 33}}) {
		for (int i = first; i < last; ++i) {
			require(!isLinuxProblemMetacharacter(png[i]), "optimized IHDR contains a shell metacharacter");
		}
	}
	require(readBe32(png, 29) == lodepng_crc32(png.data() + 12, 17),
		"optimized IHDR checksum is invalid");
}

vBytes optimizationFixture(unsigned width, LodePNGColorType mode) {
	constexpr unsigned height = 68;
	vBytes pixels = alternatingPixels(width, height, mode,
		Pixel{0, 0, 0, 0}, Pixel{255, 255, 255, 255});
	const unsigned channels = mode == LCT_RGBA ? 4 : 3;
	// More than 256 distinct opaque colors prevent the optimizer from converting
	// this fixture to a palette. They cannot affect the first row's interpolation.
	for (unsigned x = 0; x < width; ++x) {
		const auto offset = (static_cast<std::size_t>(height - 1) * width + x) * channels;
		pixels[offset] = static_cast<Byte>(x);
		pixels[offset + 1] = static_cast<Byte>(x >> 8);
		pixels[offset + 2] = 127;
		if (channels == 4) pixels[offset + 3] = 255;
	}
	return encodeTruecolor(pixels, width, height, mode, mode == LCT_RGB);
}

void testOptimization(unsigned width, LodePNGColorType mode) {
	vBytes png = optimizationFixture(width, mode);
	optimizeImage(png);
	const Decoded image(png);
	require(image.width >= 68 && image.width < width && image.height == 68,
		"unsafe image was not resized within the valid dimensions");
	require(image.state.info_png.color.colortype == LCT_RGBA,
		"optimized truecolor transparency is not represented as RGBA");
	requireLinuxSafeIhdr(png);
	bool has_partial_alpha = false;
	for (unsigned x = 0; x < image.width; ++x) {
		const Byte* pixel = image.pixels.data() + x * 4;
		has_partial_alpha |= pixel[3] > 0 && pixel[3] < 255;
		const Byte expected_rgb = pixel[3] == 0 ? 0 : 255;
		require(pixel[0] == expected_rgb && pixel[1] == expected_rgb && pixel[2] == expected_rgb,
			"optimized transparency introduces a dark fringe or noncanonical transparent pixel");
	}
	require(has_partial_alpha, "optimization discarded fractional transparency coverage");
}

bool safeHeader(unsigned width, LodePNGColorType mode) {
	// Encoding a real, small-height PNG gives independent CRC and layout checks
	// without reproducing the optimizer's candidate-header construction.
	const vBytes png = encodeTruecolor(vBytes(static_cast<std::size_t>(width) * 68 * 3),
		width, 68, LCT_RGB);
	vBytes candidate(png.begin(), png.begin() + 33);
	candidate[25] = static_cast<Byte>(mode);
	const std::uint32_t crc = lodepng_crc32(candidate.data() + 12, 17);
	for (unsigned i = 0; i < 4; ++i) candidate[29 + i] = static_cast<Byte>(crc >> (24 - i * 8));
	try {
		requireLinuxSafeIhdr(candidate);
		return true;
	} catch (const std::runtime_error&) {
		return false;
	}
}

// Covers with up to 256 colors (alpha included; an RGB color key counts as
// transparent) become an indexed PNG whose palette lists the colors in order of
// first appearance. A 257th color keeps the cover truecolor.
void testPaletteConversionLimit(LodePNGColorType mode, bool transparent_key, unsigned colors) {
	unsigned width = 68;
	while (!safeHeader(width, LCT_PALETTE) || !safeHeader(width, mode)) ++width;
	constexpr unsigned height = 68;
	constexpr unsigned KEY_INDEX = 3;
	const auto color = [mode](unsigned i) {
		return Pixel{ static_cast<Byte>(i & 0xFF), static_cast<Byte>(i >> 8), static_cast<Byte>(i * 7),
			static_cast<Byte>(mode == LCT_RGBA && i % 5 == 0 ? 128 : 255) };
	};
	const unsigned channels = mode == LCT_RGBA ? 4 : 3;
	vBytes pixels(static_cast<std::size_t>(width) * height * channels);
	for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) {
		const Pixel pixel = color(static_cast<unsigned>(i % colors));
		std::copy_n(pixel.begin(), channels, pixels.begin() + static_cast<std::ptrdiff_t>(i * channels));
	}
	vBytes png = encodeTruecolor(pixels, width, height, mode, transparent_key, color(KEY_INDEX));
	optimizeImage(png);

	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	vBytes decoded;
	unsigned decoded_width = 0, decoded_height = 0;
	checkLodepng(decodePng(decoded, decoded_width, decoded_height, state, png));
	require(decoded_width == width && decoded_height == height, "cover with a safe header was resized");
	const LodePNGColorMode& result = state.info_png.color;
	if (colors > 256) {
		require(result.colortype == mode, "cover with 257 colors was not kept truecolor");
		return;
	}
	require(result.colortype == LCT_PALETTE && result.bitdepth == 8 && result.palettesize == colors,
		"cover with at most 256 colors was not converted to an 8-bit palette of those colors");
	for (unsigned i = 0; i < colors; ++i) {
		Pixel expected = color(i);
		if (transparent_key && i == KEY_INDEX) expected[3] = 0;
		require(std::equal(expected.begin(), expected.end(), result.palette + i * 4),
			"palette does not list the colors in order of first appearance");
	}
	for (std::size_t i = 0; i < decoded.size(); ++i) {
		require(decoded[i] == i % colors, "pixel maps to the wrong palette index");
	}
}

void testPromotedHeaderPrediction() {
	// Height 68 permits only horizontal reduction. Select a source that still
	// requires resizing even after promotion to RGBA and whose first RGB-safe
	// width is unsafe for RGBA, exposing use of the old color type when
	// predicting the resized checksum. The bounded search is independent of
	// pixel interpolation and does not dictate the eventual safe target.
	for (unsigned width = 258; width <= 600; ++width) {
		if (safeHeader(width, LCT_RGB) || safeHeader(width, LCT_RGBA)) continue;
		for (unsigned delta = 1; delta <= 200 && width - delta >= 68; ++delta) {
			const unsigned candidate = width - delta;
			if (!safeHeader(candidate, LCT_RGB)) continue;
			if (!safeHeader(candidate, LCT_RGBA)) {
				testOptimization(width, LCT_RGB);
				return;
			}
			break;
		}
	}
	throw std::runtime_error("no color-type-dependent IHDR fixture found within the bounded search");
}

void testMinimumInterlacedRgbaDeinterlacesLosslessly() {
	constexpr unsigned WIDTH = 68, HEIGHT = 68;
	vBytes pixels(static_cast<std::size_t>(WIDTH) * HEIGHT * 4);
	for (unsigned y = 0; y < HEIGHT; ++y) {
		for (unsigned x = 0; x < WIDTH; ++x) {
			const std::size_t offset = (static_cast<std::size_t>(y) * WIDTH + x) * 4;
			pixels[offset] = static_cast<Byte>((x * 3 + y) & 0xFF);
			pixels[offset + 1] = static_cast<Byte>((y * 3 + x) & 0xFF);
			pixels[offset + 2] = static_cast<Byte>((x ^ y) & 0xFF);
			pixels[offset + 3] = 255;
		}
	}
	image_processing_internal::ScopedLodePngState state; // RGBA by default
	vBytes png = encodePng(state, pixels, WIDTH, HEIGHT, true);
	require(png[28] == 1, "fixture must be Adam7-interlaced");

	optimizeImage(png);
	require(png[28] == 0, "optimized 68x68 cover must be non-interlaced");
	requireLinuxSafeIhdr(png);
	const Decoded decoded(png);
	require(decoded.width == WIDTH && decoded.height == HEIGHT,
		"68x68 interlaced cover must preserve exact 68x68 dimensions");
	require(decoded.pixels == pixels,
		"68x68 interlaced cover must de-interlace losslessly");
}

void testLosslessRgbColorKeyPromotionAtDeltaZero() {
	constexpr unsigned WIDTH = 259, HEIGHT = 68;
	require(!safeHeader(WIDTH, LCT_RGB) && safeHeader(WIDTH, LCT_RGBA),
		"259x68 fixture must be RGB-unsafe and RGBA-safe");
	vBytes png = optimizationFixture(WIDTH, LCT_RGB);
	const Decoded original(png);

	optimizeImage(png);
	requireLinuxSafeIhdr(png);
	const Decoded optimized(png);
	require(optimized.width == WIDTH && optimized.height == HEIGHT,
		"RGB+tRNS cover with safe RGBA IHDR must promote without shrinking");
	require(optimized.state.info_png.color.colortype == LCT_RGBA,
		"promoted cover must be RGBA");
	require(optimized.pixels == original.pixels,
		"delta-zero RGB+tRNS promotion must preserve exact pixels");
}

}  // namespace

bool unsafeTruecolorHeader(unsigned width, unsigned height, LodePNGColorType mode) {
	Byte ihdr[17] = {'I', 'H', 'D', 'R'};
	for (unsigned i = 0; i < 4; ++i) {
		ihdr[4 + i] = static_cast<Byte>(width >> (24 - i * 8));
		ihdr[8 + i] = static_cast<Byte>(height >> (24 - i * 8));
	}
	ihdr[12] = 8;
	ihdr[13] = static_cast<Byte>(mode);
	const std::uint32_t crc = lodepng_crc32(ihdr, sizeof(ihdr));
	bool unsafe = false;
	for (unsigned i = 4; i < 12; ++i) unsafe |= isLinuxProblemMetacharacter(ihdr[i]);
	for (unsigned i = 0; i < 4; ++i) unsafe |= isLinuxProblemMetacharacter(static_cast<Byte>(crc >> (24 - i * 8)));
	return unsafe;
}

// A truecolor cover over 900 pixels wide must be refused whether or not its
// header needs a safety resize: shrinking it by a pixel or two to fix the
// header must not slip it under the limit.
void testOversizedTruecolorIsRejectedBeforeResize(LodePNGColorType mode) {
	// One pixel over the limit, with a header that needs a resize whose
	// cheapest fix is cutting that one column: (900, height) is safe, and at
	// equal total change the search prefers it over dropping a row from a
	// shorter-than-wide image.
	constexpr unsigned width = 901;
	unsigned height = 68;
	while (height < 900
		&& !(unsafeTruecolorHeader(width, height, mode) && !unsafeTruecolorHeader(width - 1, height, mode))) {
		++height;
	}
	require(height < 900, "no oversized fixture height found");
	const unsigned channels = mode == LCT_RGBA ? 4 : 3;
	vBytes pixels(static_cast<std::size_t>(width) * height * channels);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			// Over 256 distinct opaque colors, so the cover stays truecolor.
			const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * channels;
			pixels[offset] = static_cast<Byte>(x);
			pixels[offset + 1] = static_cast<Byte>(x >> 8);
			pixels[offset + 2] = static_cast<Byte>(y);
			if (channels == 4) pixels[offset + 3] = 255;
		}
	}
	vBytes png = encodeTruecolor(pixels, width, height, mode);
	try {
		optimizeImage(png);
	} catch (const std::runtime_error& error) {
		require(std::string_view(error.what()).find("Incompatible image") != std::string_view::npos,
			"oversized cover was refused for the wrong reason");
		return;
	}
	throw std::runtime_error("oversized truecolor cover was accepted after a safety resize");
}

// ---------------------------------------------------------------------------
// LodePNG's zlib hooks (png_zlib.cpp), called directly.

vBytes zlibCompress(const vBytes& input, int level = Z_BEST_COMPRESSION) {
	uLongf size = compressBound(static_cast<uLong>(input.size()));
	vBytes output(size);
	require(compress2(output.data(), &size, input.data(), static_cast<uLong>(input.size()), level) == Z_OK,
		"zlib compress2 failed");
	output.resize(size);
	return output;
}

struct HookResult {
	unsigned error{};
	vBytes output;
};

// Runs the inflate hook the way LodePNG does: no existing output, and
// max_output_size set.
HookResult inflateHook(const vBytes& input, std::size_t limit) {
	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	LodePNGDecompressSettings settings = state.decoder.zlibsettings;
	settings.max_output_size = limit;
	require(settings.custom_zlib != nullptr, "inflate hook not installed");

	unsigned char* out = nullptr;
	std::size_t size = 0;
	HookResult result;
	result.error = settings.custom_zlib(&out, &size, input.data(), input.size(), &settings);
	if (out) result.output.assign(out, out + size);
	std::free(out);
	return result;
}

vBytes deflateHook(const vBytes& input) {
	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	require(state.encoder.zlibsettings.custom_zlib != nullptr, "deflate hook not installed");
	unsigned char* out = nullptr;
	std::size_t size = 0;
	const unsigned error = state.encoder.zlibsettings.custom_zlib(
		&out, &size, input.data(), input.size(), &state.encoder.zlibsettings);
	vBytes result;
	if (out) result.assign(out, out + size);
	std::free(out);
	require(error == 0, std::format("deflate hook failed with {}", error));
	return result;
}

vBytes hookPayload() {
	vBytes payload(200'000);
	for (std::size_t i = 0; i < payload.size(); ++i) {
		payload[i] = static_cast<Byte>((i % 251) ^ (i / 997));
	}
	return payload;
}

void testSystemZlibRoundTrip() {
	const vBytes payload = hookPayload();

	// The encoder writes a standard zlib stream that plain zlib reads back.
	const vBytes compressed = deflateHook(payload);
	require(compressed.size() < payload.size() / 4, "deflate hook did not compress");
	vBytes check(payload.size());
	uLongf check_size = static_cast<uLongf>(check.size());
	require(uncompress(check.data(), &check_size, compressed.data(), static_cast<uLong>(compressed.size())) == Z_OK
		&& check_size == payload.size() && check == payload, "plain zlib did not read back the deflate hook's stream");

	// Empty input still makes a valid stream.
	const HookResult empty = inflateHook(deflateHook({}), 1);
	require(empty.error == 0 && empty.output.empty(), "empty round trip failed");

	// A limit of exactly the output size is enough.
	const HookResult result = inflateHook(compressed, payload.size());
	require(result.error == 0, std::format("inflate hook failed with {}", result.error));
	require(result.output == payload, "inflate hook output differs");
	// Streams from another encoder (zlib at level 9, as PIL or libpng write) work too.
	require(inflateHook(zlibCompress(payload), payload.size()).output == payload, "level-9 stream not inflated");
}

// Large input is deflated in blocks on several threads. The blocks must join into
// one standard stream at every size around the threshold and the block boundaries.
void testLargeDeflateRoundTrip() {
	constexpr std::size_t MIB = 1024 * 1024;
	for (const std::size_t size : {4 * MIB - 1, 4 * MIB, 4 * MIB + 1, 6 * MIB, 6 * MIB + 1, 17 * MIB + 12345}) {
		vBytes payload(size);
		std::uint32_t noise = 1;
		for (std::size_t i = 0; i < size; ++i) {
			noise = noise * 1103515245U + 12345U;
			// Every third MiB is incompressible.
			payload[i] = static_cast<Byte>(i / MIB % 3 == 2 ? noise >> 16 : (i % 4097 / 40) ^ (i / 90000));
		}
		const vBytes compressed = deflateHook(payload);
		vBytes check(size);
		uLongf check_size = static_cast<uLongf>(size);
		require(uncompress(check.data(), &check_size, compressed.data(), static_cast<uLong>(compressed.size())) == Z_OK
			&& check_size == size && check == payload, std::format("{}-byte stream not read back", size));
		require(compressed == deflateHook(payload), std::format("{}-byte stream is not reproducible", size));
		const vBytes reference = zlibCompress(payload);
		require(compressed.size() < reference.size() + reference.size() / 50,
			std::format("{}-byte stream is {} bytes against {} at level 9", size, compressed.size(), reference.size()));
	}
}

void testSystemZlibRefusesBadStreams() {
	constexpr unsigned OVER_MAX_OUTPUT_SIZE = 109;
	constexpr unsigned INFLATE_FAILED = 110;
	const vBytes payload = hookPayload();
	const vBytes compressed = zlibCompress(payload);

	// A stream that inflates past the limit stops one byte over it instead of
	// being inflated in full (a 16 MiB bomb here).
	const vBytes bomb = zlibCompress(vBytes(16 * 1024 * 1024, 0));
	const HookResult bombed = inflateHook(bomb, 1000);
	require(bombed.error == OVER_MAX_OUTPUT_SIZE, std::format("bomb gave error {}", bombed.error));
	require(bombed.output.size() == 1001, std::format("bomb inflated to {} bytes", bombed.output.size()));
	require(inflateHook(compressed, payload.size() - 1).error == OVER_MAX_OUTPUT_SIZE,
		"output one byte over the limit was accepted");

	// LodePNG's own codes where it had one, so users see the same messages.
	const auto refuse = [&](std::string_view label, const vBytes& stream, unsigned expected) {
		const HookResult result = inflateHook(stream, payload.size());
		require(result.error == expected, std::format("{}: error {}, expected {}", label, result.error, expected));
	};
	refuse("empty input", {}, INFLATE_FAILED);
	refuse("truncated stream", vBytes(compressed.begin(), compressed.end() - 1), INFLATE_FAILED);
	vBytes trailing = compressed;
	trailing.push_back(0);
	refuse("data after the stream", trailing, image_processing_internal::PNG_ZLIB_TRAILING_DATA_ERROR);
	vBytes bad_adler = compressed;
	bad_adler.back() ^= 1;
	refuse("bad Adler-32", bad_adler, 58);
	vBytes bad_check = compressed;
	bad_check[1] ^= 1;
	refuse("bad header check", bad_check, 24);
	refuse("bad compression method", vBytes{0x79, 0x18, 0x03, 0x00}, 25);  // CM 9, valid check bits
	vBytes corrupt = compressed;
	corrupt[2] = 0xff;  // reserved block type 3
	refuse("corrupt deflate data", corrupt, INFLATE_FAILED);

	// PNG forbids a preset dictionary.
	z_stream stream{};
	require(deflateInit(&stream, Z_BEST_COMPRESSION) == Z_OK, "deflateInit failed");
	const vBytes dictionary(payload.begin(), payload.begin() + 4096);
	require(deflateSetDictionary(&stream, dictionary.data(), static_cast<uInt>(dictionary.size())) == Z_OK,
		"deflateSetDictionary failed");
	vBytes primed(compressBound(static_cast<uLong>(payload.size())) + 64);
	stream.next_in = const_cast<Byte*>(payload.data());
	stream.avail_in = static_cast<uInt>(payload.size());
	stream.next_out = primed.data();
	stream.avail_out = static_cast<uInt>(primed.size());
	require(deflate(&stream, Z_FINISH) == Z_STREAM_END, "primed deflate failed");
	primed.resize(stream.total_out);
	deflateEnd(&stream);
	refuse("preset dictionary", primed, 26);
}

// A pdvzip output carries its ZIP in an IDAT after the image's zlib stream.
// Given back as a cover it is refused with a message that says so, whether
// the data is in a separate IDAT or appended to the image's own.
void testTrailingIdatDataIsNamed() {
	constexpr unsigned SIZE = 68;
	const vBytes png = encodeTruecolor(alternatingPixels(SIZE, SIZE, LCT_RGB, {10, 20, 30, 255}, {200, 100, 50, 255}),
		SIZE, SIZE, LCT_RGB);
	const auto chunk = [](std::string_view type, std::span<const Byte> data) {
		vBytes out(4);
		writeBe32(out, 0, data.size());
		out.insert(out.end(), type.begin(), type.end());
		out.insert(out.end(), data.begin(), data.end());
		const std::uint32_t crc = lodepng_crc32(out.data() + 4, out.size() - 4);
		out.resize(out.size() + 4);
		writeBe32(out, out.size() - 4, crc);
		return out;
	};
	const std::string_view zip = "PK\x03\x04 zip data";
	const std::span<const Byte> zip_bytes(reinterpret_cast<const Byte*>(zip.data()), zip.size());

	// Separate IDAT before IEND (the last 12 bytes).
	vBytes separate(png.begin(), png.end() - 12);
	const vBytes extra = chunk("IDAT", zip_bytes);
	separate.insert(separate.end(), extra.begin(), extra.end());
	separate.insert(separate.end(), png.end() - 12, png.end());

	// The same bytes appended inside the image's only IDAT, which lodepng
	// writes straight after IHDR (8 + 25 bytes).
	constexpr std::size_t IDAT_START = 33;
	require(std::string_view(reinterpret_cast<const char*>(png.data() + IDAT_START + 4), 4) == "IDAT",
		"fixture IDAT follows IHDR");
	const std::size_t idat_length = readBe32(png, IDAT_START);
	vBytes idat_data(png.begin() + IDAT_START + 8, png.begin() + static_cast<std::ptrdiff_t>(IDAT_START + 8 + idat_length));
	idat_data.insert(idat_data.end(), zip_bytes.begin(), zip_bytes.end());
	vBytes same(png.begin(), png.begin() + IDAT_START);
	const vBytes replaced = chunk("IDAT", idat_data);
	same.insert(same.end(), replaced.begin(), replaced.end());
	same.insert(same.end(), png.begin() + static_cast<std::ptrdiff_t>(IDAT_START + 12 + idat_length), png.end());

	vBytes accepted = png;
	optimizeImage(accepted);
	for (vBytes cover : {separate, same}) {
		try {
			optimizeImage(cover);
		} catch (const std::runtime_error& error) {
			require(std::string_view(error.what()) == "PNG Error: IDAT data continues after the end of its zlib stream. The cover image may already be a pdvzip output; use the original PNG instead.",
				std::format("unexpected message: {}", error.what()));
			continue;
		}
		throw std::runtime_error("cover with data after its zlib stream was accepted");
	}
}

void testChunkStreamSecurityValidation() {
	constexpr unsigned SIZE = 68;
	const auto makeChunk = [](std::string_view type, std::span<const Byte> data) {
		vBytes out(4);
		writeBe32(out, 0, data.size());
		out.insert(out.end(), type.begin(), type.end());
		out.insert(out.end(), data.begin(), data.end());
		const std::uint32_t crc = lodepng_crc32(out.data() + 4, out.size() - 4);
		out.resize(out.size() + 4);
		writeBe32(out, out.size() - 4, crc);
		return out;
	};
	const auto expectRejected = [](vBytes png, std::string_view expected, std::string_view label) {
		try {
			optimizeImage(png);
		} catch (const std::runtime_error& error) {
			require(std::string_view(error.what()).find(expected) != std::string_view::npos,
				std::format("{}: unexpected message: {}", label, error.what()));
			return;
		}
		throw std::runtime_error(std::format("{} was accepted", label));
	};

	// Build both a 2-color RGB cover (takes the palette-conversion early return)
	// and a >256-color RGB cover (takes the truecolor keep path).
	const vBytes low_color_png = encodeTruecolor(
		alternatingPixels(SIZE, SIZE, LCT_RGB, {10, 20, 30, 255}, {200, 100, 50, 255}),
		SIZE, SIZE, LCT_RGB);
	vBytes high_color_pixels(static_cast<std::size_t>(SIZE) * SIZE * 3);
	for (unsigned y = 0; y < SIZE; ++y) {
		for (unsigned x = 0; x < SIZE; ++x) {
			const std::size_t off = (static_cast<std::size_t>(y) * SIZE + x) * 3;
			high_color_pixels[off] = static_cast<Byte>((x * 3 + y) & 0xFF);
			high_color_pixels[off + 1] = static_cast<Byte>((y * 3 + x) & 0xFF);
			high_color_pixels[off + 2] = static_cast<Byte>((x ^ y) & 0xFF);
		}
	}
	const vBytes high_color_png = encodeTruecolor(high_color_pixels, SIZE, SIZE, LCT_RGB);

	const std::array<Byte, 5> text_payload{'a', 0, 'b', 'c', 'd'};
	for (const auto& [label, base_png] : std::array<std::pair<std::string_view, const vBytes&>, 2>{{
		{"palette-convertible RGB", low_color_png},
		{"high-color RGB", high_color_png},
	}}) {
		// 1. A pdvzip output keeps its ZIP inside the last IDAT, so trimming
		// what follows IEND must not hide that the cover is one.
		constexpr std::size_t IEND_CHUNK_SIZE = 12;
		vBytes wrapped(base_png.begin(), base_png.end() - IEND_CHUNK_SIZE);
		const vBytes zip_idat = makeChunk("IDAT", text_payload);
		wrapped.insert(wrapped.end(), zip_idat.begin(), zip_idat.end());
		wrapped.insert(wrapped.end(), base_png.end() - IEND_CHUNK_SIZE, base_png.end());
		wrapped.push_back('\n');
		expectRejected(std::move(wrapped), "already be a pdvzip output",
			std::format("{} pdvzip output with trailing data", label));

		// 2. Corrupt CRC on an ancillary tEXt chunk (LodePNG skips unknown CRCs).
		vBytes bad_text = makeChunk("tEXt", text_payload);
		bad_text.back() ^= 0xFF;
		vBytes with_bad_crc(base_png.begin(), base_png.begin() + 33);
		with_bad_crc.insert(with_bad_crc.end(), bad_text.begin(), bad_text.end());
		with_bad_crc.insert(with_bad_crc.end(), base_png.begin() + 33, base_png.end());
		expectRejected(std::move(with_bad_crc), "CRC mismatch for tEXt chunk",
			std::format("{} bad ancillary chunk CRC", label));

		// 3. Non-consecutive IDAT chunks separated by a valid-CRC tEXt chunk.
		constexpr std::size_t IDAT_START = 33;
		const std::size_t idat_len = readBe32(base_png, IDAT_START);
		require(idat_len >= 4, "fixture IDAT too small to split");
		const std::span<const Byte> idat_bytes(base_png.data() + IDAT_START + 8, idat_len);
		const std::size_t split = idat_len / 2;
		const vBytes idat1 = makeChunk("IDAT", idat_bytes.first(split));
		const vBytes idat2 = makeChunk("IDAT", idat_bytes.subspan(split));
		const vBytes good_text = makeChunk("tEXt", text_payload);
		vBytes non_consecutive(base_png.begin(), base_png.begin() + IDAT_START);
		non_consecutive.insert(non_consecutive.end(), idat1.begin(), idat1.end());
		non_consecutive.insert(non_consecutive.end(), good_text.begin(), good_text.end());
		non_consecutive.insert(non_consecutive.end(), idat2.begin(), idat2.end());
		non_consecutive.insert(non_consecutive.end(),
			base_png.begin() + static_cast<std::ptrdiff_t>(IDAT_START + 12 + idat_len),
			base_png.end());
		expectRejected(std::move(non_consecutive), "IDAT chunks must be consecutive",
			std::format("{} non-consecutive IDAT chunks", label));
	}
}

void testTrailingDataIsTrimmed() {
	constexpr unsigned SIZE = 68;
	// One cover for each way an accepted cover leaves optimizeImage(): converted
	// to a palette, kept with its own encoding, and resized for a safe header.
	const auto noisyRgb = [](unsigned width, unsigned height) {
		vBytes pixels;
		for (unsigned y = 0; y < height; ++y) {
			for (unsigned x = 0; x < width; ++x) {
				pixels.insert(pixels.end(), {
					static_cast<Byte>(x * 3 + y), static_cast<Byte>(y * 3 + x), static_cast<Byte>(x ^ y)});
			}
		}
		return encodeTruecolor(pixels, width, height, LCT_RGB);
	};
	const std::array<vBytes, 3> covers{
		encodeTruecolor(alternatingPixels(SIZE, SIZE, LCT_RGB, {10, 20, 30, 255}, {200, 100, 50, 255}),
			SIZE, SIZE, LCT_RGB),
		noisyRgb(SIZE, SIZE),
		noisyRgb(294, SIZE),  // 294 = 0x126: '&' in the width
	};
	const std::array<vBytes, 4> tails{
		vBytes{},
		vBytes{0},
		vBytes{'P', 'K', 3, 4},
		covers[0],  // a second whole PNG, with chunks of its own
	};
	for (const vBytes& cover : covers) {
		vBytes expected = cover;
		optimizeImage(expected);
		for (const vBytes& tail : tails) {
			vBytes png = cover;
			png.insert(png.end(), tail.begin(), tail.end());
			require(optimizeImage(png) == tail.size(), "wrong trailing byte count");
			require(png == expected, "trailing data changed the optimized cover");
		}
	}

	require(trailingDataNote(1) == "\nNote: Removed 1 byte of trailing data from the cover image.\n",
		"wrong note for one byte");
	for (const auto& [size, text] : std::array<std::pair<std::size_t, std::string_view>, 5>{{
		{2, "2"}, {999, "999"}, {1000, "1,000"}, {12034, "12,034"}, {4194304, "4,194,304"},
	}}) {
		require(trailingDataNote(size)
				== std::format("\nNote: Removed {} bytes of trailing data from the cover image.\n", text),
			std::format("wrong note for {} bytes", size));
	}
}

void testSeparableResizeMatchesReference() {
	// Independent 2D alpha-weighted bilinear reference used to check the
	// separable 2-row-cached resampler across vertical-only, horizontal-only,
	// 2D opaque, 2D mixed-opacity, and odd-width 3-byte RGB boundary cases.
	const auto referenceResize = [](
		const vBytes& src, unsigned width, unsigned height,
		unsigned new_width, unsigned new_height, unsigned channels) {
		vBytes out(static_cast<std::size_t>(new_width) * new_height * channels, Byte{0});
		const double x_ratio = static_cast<double>(width) / static_cast<double>(new_width);
		const double y_ratio = static_cast<double>(height) / static_cast<double>(new_height);
		for (unsigned y = 0; y < new_height; ++y) {
			const double sy = std::clamp((y + 0.5) * y_ratio - 0.5, 0.0, static_cast<double>(height - 1));
			const unsigned y0 = static_cast<unsigned>(sy);
			const unsigned y1 = std::min(y0 + 1, height - 1);
			const float wy1 = static_cast<float>(sy - static_cast<double>(y0));
			const float wy0 = 1.0f - wy1;
			for (unsigned x = 0; x < new_width; ++x) {
				const double sx = std::clamp((x + 0.5) * x_ratio - 0.5, 0.0, static_cast<double>(width - 1));
				const unsigned x0 = static_cast<unsigned>(sx);
				const unsigned x1 = std::min(x0 + 1, width - 1);
				const float wx1 = static_cast<float>(sx - static_cast<double>(x0));
				const float wx0 = 1.0f - wx1;

				const Byte* p00 = src.data() + (static_cast<std::size_t>(y0) * width + x0) * channels;
				const Byte* p10 = src.data() + (static_cast<std::size_t>(y0) * width + x1) * channels;
				const Byte* p01 = src.data() + (static_cast<std::size_t>(y1) * width + x0) * channels;
				const Byte* p11 = src.data() + (static_cast<std::size_t>(y1) * width + x1) * channels;

				float w00 = wx0 * wy0;
				float w10 = wx1 * wy0;
				float w01 = wx0 * wy1;
				float w11 = wx1 * wy1;
				float alpha = 1.0f;
				Byte* dst = out.data() + (static_cast<std::size_t>(y) * new_width + x) * channels;
				if (channels == 4) {
					w00 *= static_cast<float>(p00[3]);
					w10 *= static_cast<float>(p10[3]);
					w01 *= static_cast<float>(p01[3]);
					w11 *= static_cast<float>(p11[3]);
					alpha = w00 + w10 + w01 + w11;
					if (alpha < 0.5f) {
						continue;
					}
					dst[3] = static_cast<Byte>(std::clamp(std::round(alpha), 0.0f, 255.0f));
				}
				for (unsigned c = 0; c < 3; ++c) {
					const float value = w00 * p00[c] + w10 * p10[c] + w01 * p01[c] + w11 * p11[c];
					dst[c] = static_cast<Byte>(std::clamp(std::round(value / alpha), 0.0f, 255.0f));
				}
			}
		}
		return out;
	};

	struct Case {
		unsigned width;
		unsigned height;
		unsigned new_width;
		unsigned new_height;
		LodePNGColorType mode;
		bool mixed_alpha;
	};
	constexpr std::array<Case, 8> cases{{
		// Vertical-only (identity-x fast path + odd RGB final pixel boundary).
		{71, 136, 71, 68, LCT_RGB, false},
		{71, 136, 71, 68, LCT_RGBA, true},
		// Horizontal-only (single-row vertical fast path + odd dimensions).
		{137, 69, 68, 69, LCT_RGB, false},
		{137, 69, 68, 69, LCT_RGBA, true},
		// 2D opaque (row_opaque fast path for RGBA + odd RGB boundary).
		{103, 97, 81, 73, LCT_RGB, false},
		{103, 97, 81, 73, LCT_RGBA, false},
		// 2D mixed-opacity (alternating all-opaque and semi-transparent rows).
		{103, 97, 81, 73, LCT_RGBA, true},
		// 1-pixel shrink in both dimensions (heavy 2-row cache reuse).
		{101, 99, 100, 98, LCT_RGBA, true},
	}};

	constexpr std::array<Byte, 6> ALPHA_PATTERN{0, 1, 64, 128, 192, 255};
	for (const Case& c : cases) {
		const unsigned channels = c.mode == LCT_RGBA ? 4 : 3;
		vBytes pixels(static_cast<std::size_t>(c.width) * c.height * channels);
		for (unsigned y = 0; y < c.height; ++y) {
			const bool opaque_row = !c.mixed_alpha || (y % 4 == 0);
			for (unsigned x = 0; x < c.width; ++x) {
				const std::size_t off = (static_cast<std::size_t>(y) * c.width + x) * channels;
				pixels[off] = static_cast<Byte>((x * 29 + y * 13) & 0xFF);
				pixels[off + 1] = static_cast<Byte>((x * 7 + y * 41) & 0xFF);
				pixels[off + 2] = static_cast<Byte>(((x ^ y) * 17) & 0xFF);
				if (channels == 4) {
					pixels[off + 3] = opaque_row ? Byte{255} : ALPHA_PATTERN[(x + y) % ALPHA_PATTERN.size()];
				}
			}
		}

		vBytes png = encodeTruecolor(pixels, c.width, c.height, c.mode);
		resizeImage(png, c.new_width, c.new_height);

		image_processing_internal::ScopedLodePngState decode_state;
		image_processing_internal::useSystemZlib(decode_state);
		vBytes actual;
		unsigned out_w = 0, out_h = 0;
		checkLodepng(decodePng(actual, out_w, out_h, decode_state, png));
		require(out_w == c.new_width && out_h == c.new_height, "separable resize dimensions mismatch");
		require(decode_state.info_png.color.colortype == c.mode, "separable resize changed color type");

		const vBytes expected = referenceResize(pixels, c.width, c.height, c.new_width, c.new_height, channels);
		require(actual.size() == expected.size(), "separable resize byte size mismatch");
		for (std::size_t i = 0; i < actual.size(); ++i) {
			const int diff = std::abs(static_cast<int>(actual[i]) - static_cast<int>(expected[i]));
			require(diff <= 1, std::format("separable resize pixel byte {} differed by {} (> 1)", i, diff));
		}
	}
}

void testEncoderValidation() {
	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	auto& mode = state.info_png.color;
	mode.colortype = LCT_PALETTE;
	const Byte pixel = 0;
	const auto reject = [&](unsigned width, unsigned height, unsigned expected) {
		unsigned char* data = nullptr;
		std::size_t size = 1;
		const auto error = lodepng_encode(&data, &size, &pixel, width, height, &state);
		const image_processing_internal::PngBufferPtr guard(data);
		require(error == expected && state.error == expected && !data && !size, "invalid PNG encoder state accepted");
	};
	mode.bitdepth = 1;
	checkLodepng(lodepng_palette_add(&mode, 0, 0, 0, 255));
	reject(0, 1, 93);
	reject(1, 0, 93);
	reject(0x80000000u, 1, 92);
	for (unsigned depth : {1u, 2u, 4u}) {
		mode.bitdepth = depth;
		while (mode.palettesize < (1u << depth)) checkLodepng(lodepng_palette_add(&mode, 0, 0, 0, 255));
		require(!encodePng(state, {pixel}, 1, 1).empty(), "full legal palette rejected");
		checkLodepng(lodepng_palette_add(&mode, 1, 2, 3, 255));
		reject(1, 1, 68);
	}
}

int main() {
	unsigned failures = 0;
	const auto run = [&failures](std::string_view name, const auto& test) {
		try {
			test();
			std::cout << "PASS: " << name << '\n';
		} catch (const std::exception& error) {
			++failures;
			std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
		}
	};
	run("encoder dimension and palette validation", testEncoderValidation);
	run("RGB+tRNS half coverage", [] { testHalfCoverage(LCT_RGB); });
	run("RGBA half coverage", [] { testHalfCoverage(LCT_RGBA); });
	run("partial alpha mixing", testPartialAlpha);
	run("trailing data after IEND is trimmed", testTrailingDataIsTrimmed);
	run("two-dimensional alpha mixing", testTwoDimensionalAlpha);
	run("fully transparent hidden colors", testTransparentHiddenColors);
	run("nonzero RGB transparency key", testColoredTransparencyKey);
	run("RGB+tRNS palette conversion checks R, G, and B channels", testPaletteConversionColorKeyChannels);
	run("opaque RGB interpolation", testOpaqueRgb);
	run("opaque RGBA interpolation", testOpaqueRgba);
	run("indexed nearest-neighbor transparency", testPaletteTransparency);
	run("RGB+tRNS optimization", [] { testOptimization(294, LCT_RGB); });
	run("RGBA optimization", [] { testOptimization(294, LCT_RGBA); });
	run("promoted RGBA IHDR prediction", testPromotedHeaderPrediction);
	run("68x68 interlaced RGBA lossless de-interlacing", testMinimumInterlacedRgbaDeinterlacesLosslessly);
	run("259x68 RGB+tRNS lossless delta-zero promotion", testLosslessRgbColorKeyPromotionAtDeltaZero);
	run("oversized RGB refused before resize", [] { testOversizedTruecolorIsRejectedBeforeResize(LCT_RGB); });
	run("oversized RGBA refused before resize", [] { testOversizedTruecolorIsRejectedBeforeResize(LCT_RGBA); });
	for (const unsigned colors : {1u, 256u, 257u}) {
		run(std::format("RGB palette limit {}", colors), [colors] { testPaletteConversionLimit(LCT_RGB, false, colors); });
		run(std::format("RGB+tRNS palette limit {}", colors), [colors] { testPaletteConversionLimit(LCT_RGB, true, colors); });
		run(std::format("RGBA palette limit {}", colors), [colors] { testPaletteConversionLimit(LCT_RGBA, false, colors); });
	}
	run("separable RGB/RGBA resize matches 2D reference", testSeparableResizeMatchesReference);
	run("system zlib round trip", testSystemZlibRoundTrip);
	run("large deflate round trip", testLargeDeflateRoundTrip);
	run("system zlib refuses bad streams", testSystemZlibRefusesBadStreams);
	run("data after the IDAT zlib stream is named", testTrailingIdatDataIsNamed);
	run("chunk stream security validation", testChunkStreamSecurityValidation);
	return failures ? 1 : 0;
}

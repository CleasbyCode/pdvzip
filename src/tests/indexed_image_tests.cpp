// Regression tests for native indexed PNG validation (review issue 8).
// From the source directory:
/*
g++ -std=c++23 -O1 -I. \
  tests/indexed_image_tests.cpp image_processing.cpp image_resize.cpp \
  png_zlib.cpp binary_utils.cpp crc32.cpp lodepng/lodepng.cpp -ldeflate -lz \
  -o /tmp/pdvzip-indexed-image-tests
*/

#include "png_fixtures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <zlib.h>

namespace {

vBytes replaceChunk(const vBytes& png, std::string_view type, const vBytes* replacement) {
	vBytes result(png.begin(), png.begin() + 8);
	bool replaced = false;
	for (std::size_t offset = 8; offset < png.size();) {
		const std::size_t size = readBe32(png, offset) + 12;
		require(size <= png.size() - offset, "fixture contains a truncated chunk");
		const std::string_view chunk_type(reinterpret_cast<const char*>(png.data() + offset + 4), 4);
		if (chunk_type == type) {
			if (!replaced && replacement) appendChunk(result, type, *replacement);
			replaced = true;
		} else {
			result.insert(result.end(), png.begin() + offset, png.begin() + offset + size);
		}
		offset += size;
	}
	require(replaced, "fixture chunk to replace is absent");
	return result;
}

bool linuxSafeHeader(const vBytes& png) {
	for (const auto& [first, last] : {std::pair{16, 24}, std::pair{29, 33}}) {
		for (int index = first; index < last; ++index) {
			if (isLinuxProblemMetacharacter(png[index])) return false;
		}
	}
	return true;
}

vBytes header(unsigned width, unsigned height, unsigned depth, unsigned interlace,
	LodePNGColorType color = LCT_PALETTE) {
	vBytes png{137, 80, 78, 71, 13, 10, 26, 10};
	vBytes ihdr;
	append32(ihdr, width);
	append32(ihdr, height);
	ihdr.insert(ihdr.end(), {static_cast<Byte>(depth), static_cast<Byte>(color),
		0, 0, static_cast<Byte>(interlace)});
	appendChunk(png, "IHDR", ihdr);
	return png;
}

unsigned safeHeight(unsigned width, unsigned depth, unsigned interlace) {
	for (unsigned height = 69; height < 200; ++height) {
		if (linuxSafeHeader(header(width, height, depth, interlace))) return height;
	}
	throw std::runtime_error("no safe fixture dimensions found");
}

Pixel paletteColor(unsigned index) {
	constexpr std::array<Byte, 4> alpha{0, 255, 64, 128};
	return {static_cast<Byte>(index), static_cast<Byte>(index * 37 + 11),
		static_cast<Byte>(index * 13 + 19), alpha[index % alpha.size()]};
}

Byte paletteIndex(unsigned x, unsigned y, unsigned depth) {
	return static_cast<Byte>((x * 5 + y * 7) % (1U << depth));
}

vBytes indexedPng(unsigned width, unsigned height, unsigned depth, unsigned interlace) {
	image_processing_internal::ScopedLodePngState state;
	state.info_png.color.colortype = LCT_PALETTE;
	state.info_png.color.bitdepth = depth;
	for (unsigned index = 0; index < (1U << depth); ++index) {
		const Pixel color = paletteColor(index);
		checkLodepng(lodepng_palette_add(&state.info_png.color, color[0], color[1], color[2], color[3]));
	}
	vBytes indices(static_cast<std::size_t>(width) * height);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) indices[y * width + x] = paletteIndex(x, y, depth);
	}
	return encodePng(state, packIndices(indices, depth), width, height, interlace != 0);
}

void requirePalette(const Decoded& image, unsigned depth) {
	const LodePNGColorMode& mode = image.state.info_png.color;
	require(mode.colortype == LCT_PALETTE && mode.bitdepth == depth,
		"indexed color type or bit depth changed");
	require(mode.palettesize == (1U << depth), "palette size changed");
	for (unsigned index = 0; index < mode.palettesize; ++index) {
		const Pixel expected = paletteColor(index);
		require(std::equal(expected.begin(), expected.end(), mode.palette + index * 4),
			"palette RGB or tRNS alpha value changed");
	}
}

// Duplicate RGBA entries make an index->colour->index round trip observable.
// Check every row alignment, including a partial final byte and height-only scaling.
void testRawIndexResize(unsigned depth) {
	constexpr unsigned width = 77, height = 75, target_height = 71;
	image_processing_internal::ScopedLodePngState state;
	auto& mode = state.info_png.color;
	mode.colortype = LCT_PALETTE;
	mode.bitdepth = depth;
	for (unsigned i = 0; i < (1u << depth); ++i) {
		checkLodepng(lodepng_palette_add(&mode, 3, 4, 5, 128));
	}
	auto put = [depth](vBytes& bytes, unsigned pixel, Byte index) {
		const unsigned bit = pixel * depth;
		bytes[bit / 8] |= static_cast<Byte>(index << (8 - depth - bit % 8));
	};
	vBytes source((width * height * depth + 7) / 8);
	for (unsigned i = 0; i < width * height; ++i) {
		put(source, i, paletteIndex(i % width, i / width, depth));
	}
	for (unsigned w = 68; w <= width; ++w) {
		vBytes png;
		image_processing_internal::resizeDecodedImage(png, source, width, height, mode, w, target_height);
		image_processing_internal::ScopedLodePngState decode;
		image_processing_internal::useSystemZlib(decode);
		unsigned actual_width = 0, actual_height = 0;
		vBytes actual;
		checkLodepng(decodePng(actual, actual_width, actual_height, decode, png));
		require(actual_width == w && actual_height == target_height, "wrong resized dimensions");
		vBytes expected((w * target_height * depth + 7) / 8);
		for (unsigned y = 0; y < target_height; ++y) {
			for (unsigned x = 0; x < w; ++x) {
				put(expected, y * w + x, paletteIndex((2*x+1)*width/(2*w),
					(2*y+1)*height/(2*target_height), depth));
			}
		}
		require(actual == expected, "packed resize changed duplicate indices or row boundaries");
	}
}

void testPreserved(unsigned depth, unsigned interlace) {
	// An odd width exercises packed scanline padding at every sub-byte depth.
	constexpr unsigned width = 69;
	const unsigned height = safeHeight(width, depth, interlace);
	const vBytes original = indexedPng(width, height, depth, interlace);
	require(linuxSafeHeader(original), "preservation fixture needs an unexpected resize");
	vBytes png = original;
	// Insert an ancillary chunk to ensure the native validation path still strips it.
	vBytes ancillary;
	appendChunk(ancillary, "tEXt", vBytes{'n', 'o', 't', 'e', 0, 't', 'e', 's', 't'});
	png.insert(png.begin() + 33, ancillary.begin(), ancillary.end());
	optimizeImage(png);
	require(png == original, "optimization changed an already-safe indexed encoding");
	const Decoded image(png);
	require(image.width == width && image.height == height, "indexed dimensions changed");
	require(image.state.info_png.interlace_method == interlace, "interlace mode changed");
	requirePalette(image, depth);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			const Pixel expected = paletteColor(paletteIndex(x, y, depth));
			require(std::equal(expected.begin(), expected.end(), image.pixels.begin() + (y * width + x) * 4),
				"decoded indexed pixel changed");
		}
	}
}

void testSingleAxisResize(unsigned depth, unsigned interlace) {
	constexpr unsigned width = 68;
	unsigned height = 90;
	while (height < 200
		&& (linuxSafeHeader(header(width, height, depth, interlace))
			|| linuxSafeHeader(header(width, height, depth, 0)))) {
		++height;
	}
	require(height < 200, "no unsafe fixture height found");
	vBytes png = indexedPng(width, height, depth, interlace);
	require(!linuxSafeHeader(png), "resize fixture has an unexpectedly safe header");
	optimizeImage(png);
	const Decoded image(png);
	require(image.width == width && image.height >= 68 && image.height < height,
		"indexed image was not resized along its available axis");
	require(linuxSafeHeader(png), "resized indexed header remains unsafe");
	requirePalette(image, depth);
	for (unsigned y = 0; y < image.height; ++y) {
		const unsigned source_y = static_cast<unsigned>(std::floor(
			(static_cast<double>(y) + 0.5) * height / image.height));
		for (unsigned x = 0; x < width; ++x) {
			const Pixel expected = paletteColor(paletteIndex(x, source_y, depth));
			require(std::equal(expected.begin(), expected.end(), image.pixels.begin() + (y * width + x) * 4),
				"indexed resize changed nearest-neighbor color or transparency");
		}
	}
}

void testLosslessIndexedDeinterlace(unsigned depth) {
	constexpr unsigned width = 68;
	unsigned height = 68;
	while (height < 200
		&& (linuxSafeHeader(header(width, height, depth, 1))
			|| !linuxSafeHeader(header(width, height, depth, 0)))) {
		++height;
	}
	require(height < 200, "no delta-zero de-interlace fixture height found");
	vBytes png = indexedPng(width, height, depth, 1);
	require(!linuxSafeHeader(png), "interlaced fixture has an unexpectedly safe header");
	optimizeImage(png);
	const Decoded image(png);
	require(image.width == width && image.height == height,
		"interlaced indexed image with safe non-interlaced header was unexpectedly shrunk");
	require(image.state.info_png.interlace_method == 0,
		"optimized indexed image was not de-interlaced");
	require(linuxSafeHeader(png), "de-interlaced indexed header remains unsafe");
	requirePalette(image, depth);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			const Pixel expected = paletteColor(paletteIndex(x, y, depth));
			require(std::equal(expected.begin(), expected.end(), image.pixels.begin() + (y * width + x) * 4),
				"lossless indexed de-interlace changed pixel values");
		}
	}
}

// A dimension whose high byte is 0x0A or 0x0D (the 2560-2815 and 3328-3583
// bands for indexed covers) is unsafe for the whole band, so escaping it needs
// a resize delta of up to 256 -- more than the per-axis budget used for
// scattered low-byte hits.
void testHighByteBandResize(unsigned depth, unsigned band_byte) {
	const unsigned width = band_byte << 8 | 0xFF;  // the top of the band
	constexpr unsigned height = 68;    // the minimum, so only width can move
	vBytes png = indexedPng(width, height, depth, 0);
	require(!linuxSafeHeader(png), "band fixture has an unexpectedly safe header");
	optimizeImage(png);
	const Decoded image(png);
	require(image.height == height, "band resize changed the fixed axis");
	require(image.width >= 68 && image.width < band_byte << 8,
		"band resize did not move the width below the band");
	require(linuxSafeHeader(png), "resized header still contains a problem byte");
	requirePalette(image, depth);
	for (unsigned y = 0; y < image.height; ++y) {
		for (unsigned x = 0; x < image.width; ++x) {
			const unsigned source_x = static_cast<unsigned>(std::floor(
				(static_cast<double>(x) + 0.5) * width / image.width));
			const Pixel expected = paletteColor(paletteIndex(source_x, y, depth));
			require(std::equal(expected.begin(), expected.end(),
				image.pixels.begin() + (y * image.width + x) * 4),
				"band resize changed nearest-neighbor color or transparency");
		}
	}
}

void requireRejected(vBytes png) {
	try {
		optimizeImage(png);
	} catch (const std::runtime_error&) {
		return;
	}
	throw std::runtime_error("malformed indexed PNG was accepted");
}

void testMalformed(unsigned interlace) {
	const vBytes original = indexedPng(69, safeHeight(69, 1, interlace), 1, interlace);
	const vBytes invalid_deflate{0, 0, 0};
	requireRejected(replaceChunk(original, "IDAT", &invalid_deflate));
	const vBytes oversized = compressed(vBytes(8 * 1024 * 1024, 0));
	requireRejected(replaceChunk(original, "IDAT", &oversized));
	requireRejected(replaceChunk(original, "PLTE", nullptr));
	requireRejected(replaceChunk(original, "IDAT", nullptr));
	requireRejected(replaceChunk(original, "IEND", nullptr));
	const vBytes invalid_iend{0};
	requireRejected(replaceChunk(original, "IEND", &invalid_iend));
	vBytes truncated_iend = original;
	truncated_iend.pop_back();
	requireRejected(std::move(truncated_iend));
}

// A PNG whose pixels all use one palette index, with a palette of
// palette_entries opaque colors. Raw and PNG modes match, so lodepng stores the
// packed indices as given, even when they exceed the palette.
// A zlib stream of zero bytes in one dynamic DEFLATE block that declares `litlen_codes`
// literal/length codes. DEFLATE allows at most 286: zlib refuses more, libdeflate does not.
vBytes zeroStream(std::size_t size, unsigned litlen_codes) {
	vBytes stream{0x78, 0x9C};
	unsigned used = 8;
	const auto bits = [&](unsigned value, unsigned count) {
		for (unsigned i = 0; i < count; ++i, ++used) {
			if (used == 8) {
				stream.push_back(0);
				used = 0;
			}
			stream.back() = static_cast<Byte>(stream.back() | (((value >> i) & 1u) << used));
		}
	};
	bits(1, 1); // final block
	bits(2, 2); // dynamic codes
	bits(litlen_codes - 257, 5);
	bits(0, 5);  // one distance code
	bits(14, 4); // 18 code-length code lengths, in DEFLATE's order
	for (const unsigned symbol : {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1}) {
		bits(symbol <= 2 || symbol == 18 ? 2 : 0, 3);
	}
	// Code lengths 0, 1 and 2 have the 2-bit codes 00, 01 and 10, sent high bit first.
	constexpr std::array<unsigned, 3> LENGTH_CODES{0b00, 0b10, 0b01};
	for (unsigned symbol = 0; symbol < litlen_codes; ++symbol) {
		bits(LENGTH_CODES[symbol == 0 ? 1 : symbol == 256 || symbol == 285 ? 2 : 0], 2);
	}
	bits(LENGTH_CODES[1], 2);
	// Literal 0 is code 0, end of block 10, and length 258 (symbol 285) 11.
	bits(0, 1);
	std::size_t remaining = size - 1;
	for (; remaining >= 258; remaining -= 258) {
		bits(0b11, 2);
		bits(0, 1); // distance 1
	}
	for (; remaining != 0; --remaining) bits(0, 1);
	bits(0b01, 2);
	const vBytes zeros(size);
	append32(stream, static_cast<std::uint32_t>(
		adler32(adler32(0, nullptr, 0), zeros.data(), static_cast<uInt>(zeros.size()))));
	return stream;
}

// A cover keeps its own IDAT when its header is already safe, so a stream that
// zlib-based viewers cannot read must be refused, not copied into the output.
void testStreamOnlyLibdeflateAccepts() {
	constexpr unsigned WIDTH = 80;
	const unsigned height = safeHeight(WIDTH, 8, 0);
	const std::size_t raw_size = static_cast<std::size_t>(WIDTH + 1) * height;
	const vBytes original = indexedPng(WIDTH, height, 8, 0);

	const vBytes valid_stream = zeroStream(raw_size, 286);
	vBytes valid = replaceChunk(original, "IDAT", &valid_stream);
	optimizeImage(valid);
	require(std::ranges::search(valid, valid_stream).size() == valid_stream.size(),
		"a valid hand-built stream was not kept");

	const vBytes malformed_stream = zeroStream(raw_size, 288);
	requireRejected(replaceChunk(original, "IDAT", &malformed_stream));
}

vBytes uniformIndexPng(unsigned depth, unsigned interlace, unsigned palette_entries, Byte index) {
	constexpr unsigned width = 69;
	const unsigned height = safeHeight(width, depth, interlace);
	image_processing_internal::ScopedLodePngState state;
	LodePNGColorMode& mode = state.info_png.color;
	mode.colortype = LCT_PALETTE;
	mode.bitdepth = depth;
	for (unsigned entry = 0; entry < palette_entries; ++entry) {
		checkLodepng(lodepng_palette_add(&mode, static_cast<Byte>(entry), 0, 0, 255));
	}
	Byte packed_byte = 0;
	for (unsigned shift = 0; shift < 8; shift += depth) packed_byte |= static_cast<Byte>(index << shift);
	vBytes packed((static_cast<std::size_t>(width) * height * depth + 7) / 8, packed_byte);
	return encodePng(state, packed, width, height, interlace != 0);
}

void testPaletteIndexBounds(unsigned depth, unsigned interlace) {
	// Every index below the palette size is accepted, even when the bit depth
	// could represent more entries than the palette holds.
	vBytes valid = uniformIndexPng(depth, interlace, 1, 0);
	optimizeImage(valid);
	// An index past the last palette entry is not a valid PNG.
	requireRejected(uniformIndexPng(depth, interlace, 1, static_cast<Byte>((1U << depth) - 1)));
	requireRejected(uniformIndexPng(depth, interlace, (1U << depth) - 1, static_cast<Byte>((1U << depth) - 1)));
}

// One out-of-palette index anywhere must be found, not only in the first
// bytes: here it is the last pixel (or one in the middle) of an otherwise
// valid image, and the largest valid index next to it is accepted.
void testSingleOutOfPaletteIndex(unsigned depth, unsigned interlace) {
	constexpr unsigned width = 69;
	const unsigned height = safeHeight(width, depth, interlace);
	const unsigned palette_entries = depth == 1 ? 1 : (1U << depth) - 3;
	const auto make = [&](std::size_t pixel, Byte index) {
		image_processing_internal::ScopedLodePngState state;
		LodePNGColorMode& mode = state.info_png.color;
		mode.colortype = LCT_PALETTE;
		mode.bitdepth = depth;
		for (unsigned entry = 0; entry < palette_entries; ++entry) {
			checkLodepng(lodepng_palette_add(&mode, static_cast<Byte>(entry), 0, 0, 255));
		}
		// LodePNG's raw indices are packed MSB first with no row padding.
		vBytes packed((static_cast<std::size_t>(width) * height * depth + 7) / 8, 0);
		const std::size_t bit = pixel * depth;
		packed[bit / 8] |= static_cast<Byte>(index << (8 - depth - bit % 8));
		return encodePng(state, packed, width, height, interlace != 0);
	};
	const std::size_t last = static_cast<std::size_t>(width) * height - 1;
	for (const std::size_t pixel : {last, last / 2 + 1}) {
		vBytes valid = make(pixel, static_cast<Byte>(palette_entries - 1));
		optimizeImage(valid);
		requireRejected(make(pixel, static_cast<Byte>(palette_entries)));
	}
}

// Copy png, inserting a chunk immediately before the first chunk of type `before`.
vBytes insertChunkBefore(const vBytes& png, std::string_view before, std::string_view type, const vBytes& data) {
	vBytes result(png.begin(), png.begin() + 8);
	bool inserted = false;
	for (std::size_t offset = 8; offset < png.size();) {
		const std::size_t size = readBe32(png, offset) + 12;
		const std::string_view chunk_type(reinterpret_cast<const char*>(png.data() + offset + 4), 4);
		if (!inserted && chunk_type == before) {
			appendChunk(result, type, data);
			inserted = true;
		}
		result.insert(result.end(), png.begin() + offset, png.begin() + offset + size);
		offset += size;
	}
	require(inserted, "fixture anchor chunk is absent");
	return result;
}

void testPaletteChunkStructure(unsigned interlace) {
	// LodePNG decodes all of these, but each is an invalid PNG that the
	// native indexed path would otherwise copy into the output unchanged.
	const vBytes original = uniformIndexPng(1, interlace, 2, 0);
	const vBytes two_entries{0, 0, 0, 1, 1, 1};
	const vBytes three_entries{0, 0, 0, 1, 1, 1, 2, 2, 2};
	const vBytes partial_entry{0, 0, 0, 1};
	requireRejected(replaceChunk(original, "PLTE", &three_entries));      // too many for 1-bit
	requireRejected(replaceChunk(original, "PLTE", &partial_entry));      // length not a multiple of 3
	requireRejected(insertChunkBefore(original, "IDAT", "PLTE", two_entries)); // duplicate PLTE
	requireRejected(insertChunkBefore(original, "IEND", "PLTE", two_entries)); // PLTE after IDAT
	requireRejected(insertChunkBefore(replaceChunk(original, "PLTE", nullptr), "IEND", "PLTE", two_entries));

	const vBytes alpha{128};
	vBytes with_trns = insertChunkBefore(original, "IDAT", "tRNS", alpha);
	requireRejected(insertChunkBefore(with_trns, "IDAT", "tRNS", alpha));  // duplicate tRNS
	requireRejected(insertChunkBefore(original, "IEND", "tRNS", alpha));   // tRNS after IDAT
	requireRejected(insertChunkBefore(original, "IDAT", "tRNS", vBytes{})); // empty tRNS
	requireRejected(insertChunkBefore(original, "IDAT", "tRNS", vBytes{1, 2, 3})); // tRNS > PLTE entries
	requireRejected(insertChunkBefore(original, "PLTE", "tRNS", alpha));   // tRNS before PLTE
	optimizeImage(with_trns);                                              // PLTE, tRNS, IDAT is valid
}

// A cover that must be re-encoded is decoded by libdeflate. Its own stream must not
// survive, and streams both decoders refuse keep their messages.
void testReencodedCoverStream() {
	constexpr unsigned WIDTH = 80;
	unsigned height = 69;
	while (linuxSafeHeader(header(WIDTH, height, 8, 0))) ++height;
	const std::size_t raw_size = static_cast<std::size_t>(WIDTH + 1) * height;
	const vBytes original = indexedPng(WIDTH, height, 8, 0);

	const vBytes malformed_stream = zeroStream(raw_size, 288);
	vBytes cover = replaceChunk(original, "IDAT", &malformed_stream);
	optimizeImage(cover);
	require(linuxSafeHeader(cover), "re-encoded cover has an unsafe header");
	require(std::ranges::search(cover, malformed_stream).empty(), "malformed stream survived re-encoding");
	const Decoded decoded(cover); // decodes with zlib
	require(std::ranges::all_of(decoded.pixels, [first = paletteColor(0), i = 0uz](Byte value) mutable {
		return value == first[i++ % 4];
	}), "re-encoded cover has the wrong pixels");

	const auto requireMessage = [&](const vBytes& stream, std::string_view expected) {
		vBytes png = replaceChunk(original, "IDAT", &stream);
		try {
			optimizeImage(png);
		} catch (const std::runtime_error& error) {
			require(std::string_view(error.what()).contains(expected), error.what());
			return;
		}
		throw std::runtime_error("bad stream was accepted");
	};
	vBytes stream = zeroStream(raw_size, 286);
	stream.push_back(0);
	requireMessage(stream, "IDAT data continues after the end of its zlib stream");
	stream.pop_back();
	stream.back() ^= 1;
	requireMessage(stream, "invalid ADLER32 checksum");
	requireMessage(zeroStream(raw_size + 1, 286), "invalid decompressed IDAT size");
	requireMessage(zeroStream(raw_size - 1, 286), "invalid decompressed IDAT size");
}

void testTruecolorTrnsValidation() {
	constexpr unsigned WIDTH = 68, HEIGHT = 68;
	const auto makeHighColorTruecolor = [](LodePNGColorType mode) {
		const unsigned channels = mode == LCT_RGBA ? 4 : 3;
		vBytes pixels(static_cast<std::size_t>(WIDTH) * HEIGHT * channels);
		for (unsigned y = 0; y < HEIGHT; ++y) {
			for (unsigned x = 0; x < WIDTH; ++x) {
				const std::size_t offset = (static_cast<std::size_t>(y) * WIDTH + x) * channels;
				pixels[offset] = static_cast<Byte>((x * 3 + y) & 0xFF);
				pixels[offset + 1] = static_cast<Byte>((y * 3 + x) & 0xFF);
				pixels[offset + 2] = static_cast<Byte>((x ^ y) & 0xFF);
				if (channels == 4) pixels[offset + 3] = 255;
			}
		}
		image_processing_internal::ScopedLodePngState state;
		state.info_png.color.colortype = mode;
		return encodePng(state, pixels, WIDTH, HEIGHT);
	};
	const vBytes rgb = makeHighColorTruecolor(LCT_RGB);
	const vBytes rgba = makeHighColorTruecolor(LCT_RGBA);
	requireRejected(insertChunkBefore(rgb, "IDAT", "tRNS", vBytes{0, 1, 0, 2}));        // wrong RGB tRNS length
	requireRejected(insertChunkBefore(rgba, "IDAT", "tRNS", vBytes{0, 0, 0, 0, 0, 0})); // tRNS forbidden on RGBA

	// PNG spec 11.3.1.1: unused upper bytes in 8-bit RGB tRNS must be masked away
	// when decoding and zeroed (with a recalculated CRC) when retaining the chunk.
	// Pixel (0, 0) in `rgb` is (0, 0, 0); key {1, 0, 2, 0, 255, 0} masks to (0, 0, 0).
	vBytes high_color_masked = insertChunkBefore(rgb, "IDAT", "tRNS", vBytes{1, 0, 2, 0, 255, 0});
	vBytes high_color_clean = insertChunkBefore(rgb, "IDAT", "tRNS", vBytes{0, 0, 0, 0, 0, 0});
	optimizeImage(high_color_masked);
	optimizeImage(high_color_clean);
	require(high_color_masked == high_color_clean,
		"preserved RGB tRNS did not zero unused upper bytes and update CRC");
	const Decoded decoded_masked(high_color_masked);
	const Decoded decoded_clean(high_color_clean);
	require(decoded_masked.pixels == decoded_clean.pixels,
		"RGB tRNS upper bytes were not masked identically to zero upper bytes");
	require(decoded_masked.pixels[3] == 0 && decoded_masked.pixels[7] == 255,
		"masked RGB tRNS key did not make only matching pixels transparent");

	// Non-zero low bytes must be preserved while only the upper bytes are zeroed.
	vBytes high_color_nz_masked = insertChunkBefore(rgb, "IDAT", "tRNS", vBytes{0x01, 0x34, 0x02, 0x56, 0xFF, 0x78});
	vBytes high_color_nz_clean = insertChunkBefore(rgb, "IDAT", "tRNS", vBytes{0x00, 0x34, 0x00, 0x56, 0x00, 0x78});
	optimizeImage(high_color_nz_masked);
	optimizeImage(high_color_nz_clean);
	require(high_color_nz_masked == high_color_nz_clean,
		"preserved RGB tRNS altered low bytes or failed to normalize upper bytes");

	// Low-color RGB cover with non-zero upper tRNS bytes converts to palette with
	// the matching color marked transparent (alpha 0).
	vBytes low_pixels(static_cast<std::size_t>(WIDTH) * HEIGHT * 3);
	for (std::size_t i = 0; i < static_cast<std::size_t>(WIDTH) * HEIGHT; ++i) {
		low_pixels[i * 3 + 0] = (i == 0) ? Byte{0x34} : Byte{0x12};
		low_pixels[i * 3 + 1] = (i == 0) ? Byte{0x56} : Byte{0x78};
		low_pixels[i * 3 + 2] = (i == 0) ? Byte{0x78} : Byte{0x9A};
	}
	image_processing_internal::ScopedLodePngState low_state;
	low_state.info_png.color.colortype = LCT_RGB;
	vBytes low_rgb = encodePng(low_state, low_pixels, WIDTH, HEIGHT);
	vBytes low_masked = insertChunkBefore(low_rgb, "IDAT", "tRNS", vBytes{0x01, 0x34, 0x02, 0x56, 0xFF, 0x78});
	optimizeImage(low_masked);
	const Decoded low_decoded(low_masked);
	require(low_decoded.state.info_png.color.colortype == LCT_PALETTE,
		"low-color RGB with masked tRNS did not convert to palette");
	require(low_decoded.pixels[3] == 0 && low_decoded.pixels[7] == 255,
		"low-color RGB masked tRNS transparency was lost during palette conversion");
}

void testDecoderMaxOutputSize() {
	constexpr unsigned WIDTH = 68, HEIGHT = 68;
	constexpr std::size_t EXPECTED_SIZE = static_cast<std::size_t>(HEIGHT) * (1U + WIDTH * 4U);
	vBytes pixels(static_cast<std::size_t>(WIDTH) * HEIGHT * 4, 0x5A);
	image_processing_internal::ScopedLodePngState enc_state;
	enc_state.info_png.color.colortype = LCT_RGBA;
	const vBytes png = encodePng(enc_state, pixels, WIDTH, HEIGHT);

	const std::string_view err109_text = lodepng_error_text(109);
	require(err109_text.find("max_output_size") != std::string_view::npos,
		"lodepng_error_text(109) does not describe max_output_size");

	for (bool fast_inflate : {false, true}) {
		const auto runLimit = [&](std::size_t limit) {
			image_processing_internal::ScopedLodePngState st;
			image_processing_internal::useSystemZlib(st);
			if (fast_inflate) image_processing_internal::useFastInflate(st);
			st.decoder.zlibsettings.max_output_size = limit;
			vBytes out;
			unsigned w = 0, h = 0;
			return decodePng(out, w, h, st, png);
		};
		require(runLimit(0) == 0, "max_output_size=0 should succeed");
		require(runLimit(100) == 109, "max_output_size=100 should return error 109");
		require(runLimit(EXPECTED_SIZE - 1) == 109, "max_output_size=expected-1 should return error 109");
		require(runLimit(EXPECTED_SIZE) == 0, "max_output_size=expected should succeed");
	}
}

void testIllegalFilterType() {
	constexpr unsigned WIDTH = 69, HEIGHT = 68;
	require(std::string_view(lodepng_error_text(36)) == "illegal PNG filter type",
		"lodepng_error_text(36) mismatch");

	struct Case {
		LodePNGColorType mode;
		unsigned depth;
		unsigned bpp;
	};
	constexpr std::array<Case, 4> CASES{{
		{LCT_PALETTE, 4, 4},
		{LCT_PALETTE, 8, 8},
		{LCT_RGB, 8, 24},
		{LCT_RGBA, 8, 32},
	}};
	struct Pass { unsigned x, y, dx, dy; };
	constexpr std::array<Pass, 7> PASSES{{
		{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
		{0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}
	}};

	for (const Case& c : CASES) {
		for (unsigned interlace : {0u, 1u}) {
			vBytes base;
			if (c.mode == LCT_PALETTE) {
				base = indexedPng(WIDTH, HEIGHT, c.depth, interlace);
			} else {
				image_processing_internal::ScopedLodePngState st;
				st.info_png.color.colortype = c.mode;
				st.info_png.color.bitdepth = c.depth;
				base = encodePng(st, vBytes(static_cast<std::size_t>(WIDTH) * HEIGHT * (c.bpp / 8), 0),
					WIDTH, HEIGHT, interlace != 0);
			}

			std::size_t raw_size = 0;
			std::size_t later_offset = 0;
			if (interlace == 0) {
				const std::size_t row_stride = 1 + (static_cast<std::size_t>(WIDTH) * c.bpp + 7) / 8;
				raw_size = static_cast<std::size_t>(HEIGHT) * row_stride;
				later_offset = row_stride;
			} else {
				for (const Pass& p : PASSES) {
					const unsigned pw = (WIDTH > p.x) ? (WIDTH + p.dx - 1 - p.x) / p.dx : 0;
					const unsigned ph = (HEIGHT > p.y) ? (HEIGHT + p.dy - 1 - p.y) / p.dy : 0;
					if (pw == 0 || ph == 0) continue;
					const std::size_t row_stride = 1 + (static_cast<std::size_t>(pw) * c.bpp + 7) / 8;
					later_offset = raw_size + static_cast<std::size_t>(ph - 1) * row_stride;
					raw_size += static_cast<std::size_t>(ph) * row_stride;
				}
			}

			for (const std::size_t offset : {std::size_t{0}, later_offset}) {
				for (const Byte bad_filter : {Byte{5}, Byte{255}}) {
					vBytes raw(raw_size, 0);
					raw[offset] = bad_filter;
					const vBytes idat = compressed(raw);
					const vBytes bad_png = replaceChunk(base, "IDAT", &idat);

					for (bool fast_inflate : {false, true}) {
						image_processing_internal::ScopedLodePngState st;
						image_processing_internal::useSystemZlib(st);
						if (fast_inflate) image_processing_internal::useFastInflate(st);
						vBytes out;
						unsigned w = 0, h = 0;
						require(decodePng(out, w, h, st, bad_png) == 36,
							"illegal filter byte did not return LodePNG error 36");
					}

					vBytes copy = bad_png;
					bool threw = false;
					try {
						optimizeImage(copy);
					} catch (const std::runtime_error& error) {
						require(std::string_view(error.what()).contains("illegal PNG filter type"),
							error.what());
						threw = true;
					}
					require(threw, "optimizeImage accepted an illegal PNG filter byte");
				}
			}
		}
	}
}

void testTruecolorConversion(LodePNGColorType mode) {
	constexpr unsigned width = 69;
	const unsigned height = safeHeight(width, 8, 0);
	const unsigned channels = mode == LCT_RGBA ? 4 : 3;
	image_processing_internal::ScopedLodePngState state;
	state.info_png.color.colortype = mode;
	vBytes pixels(static_cast<std::size_t>(width) * height * channels);
	vBytes expected(static_cast<std::size_t>(width) * height * 4);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned x = 0; x < width; ++x) {
			Pixel color = paletteColor(paletteIndex(x, y, 8));
			if (mode == LCT_RGB) color[3] = 255;
			const std::size_t offset = y * width + x;
			std::copy_n(color.begin(), channels, pixels.begin() + offset * channels);
			std::copy(color.begin(), color.end(), expected.begin() + offset * 4);
		}
	}
	vBytes png = encodePng(state, pixels, width, height);
	optimizeImage(png);
	const Decoded image(png);
	require(image.width == width && image.height == height, "converted image dimensions changed");
	require(image.state.info_png.color.colortype == LCT_PALETTE,
		"truecolor image with 256 colors no longer converts to a palette");
	require(image.pixels == expected, "truecolor-to-palette conversion changed RGBA pixels");
}

} // namespace

void testMaxDimensionLimit() {
	const auto make1Bit = [](unsigned w, unsigned h) {
		image_processing_internal::ScopedLodePngState state;
		state.info_png.color.colortype = LCT_PALETTE;
		state.info_png.color.bitdepth = 1;
		checkLodepng(lodepng_palette_add(&state.info_png.color, 0, 0, 0, 255));
		checkLodepng(lodepng_palette_add(&state.info_png.color, 255, 255, 255, 255));
		const std::size_t row_bytes = (static_cast<std::size_t>(w) + 7u) / 8u;
		vBytes packed(row_bytes * h, Byte{0x55});
		return encodePng(state, packed, w, h);
	};

	for (const auto& [w, h] : {std::pair{4096u, 68u}, std::pair{68u, 4096u}}) {
		vBytes ok = make1Bit(w, h);
		optimizeImage(ok);
		const Decoded decoded(ok);
		require(decoded.width <= w && decoded.height <= h && decoded.width >= 68 && decoded.height >= 68,
			"4096-pixel indexed cover did not optimize cleanly");
	}
	for (const auto& [w, h] : {std::pair{4097u, 68u}, std::pair{68u, 4097u}}) {
		vBytes over = make1Bit(w, h);
		bool rejected = false;
		try {
			optimizeImage(over);
		} catch (const std::runtime_error& error) {
			require(std::string_view(error.what()).contains("exceed the supported limit"), error.what());
			rejected = true;
		}
		require(rejected, "4097-pixel cover was not rejected");
	}
}

int main() {
	unsigned passed = 0;
	auto run = [&passed](const std::string& name, auto test) {
		try {
			test();
			++passed;
		} catch (const std::exception& error) {
			std::cerr << name << ": " << error.what() << '\n';
			throw;
		}
	};
	try {
		for (unsigned depth : {1, 2, 4, 8}) {
			for (unsigned interlace : {0, 1}) {
				const std::string label = std::to_string(depth) + "-bit, interlace " + std::to_string(interlace);
				run("preserve " + label, [&] { testPreserved(depth, interlace); });
				run("resize " + label, [&] { testSingleAxisResize(depth, interlace); });
			}
			run("raw indices " + std::to_string(depth), [depth] { testRawIndexResize(depth); });
			run("lossless de-interlace " + std::to_string(depth) + "-bit",
				[depth] { testLosslessIndexedDeinterlace(depth); });
		}
		for (unsigned interlace : {0, 1}) {
			run("malformed, interlace " + std::to_string(interlace), [&] { testMalformed(interlace); });
			run("palette chunk structure, interlace " + std::to_string(interlace),
				[&] { testPaletteChunkStructure(interlace); });
			for (unsigned depth : {1, 2, 4, 8}) {
				run("palette bounds " + std::to_string(depth) + "-bit, interlace " + std::to_string(interlace),
					[&] { testPaletteIndexBounds(depth, interlace); });
				run("single out-of-palette index " + std::to_string(depth) + "-bit, interlace " + std::to_string(interlace),
					[&] { testSingleOutOfPaletteIndex(depth, interlace); });
			}
		}
		for (unsigned depth : {1, 2, 4, 8}) {
			run("line-feed high-byte band resize " + std::to_string(depth) + "-bit",
				[depth] { testHighByteBandResize(depth, 0x0A); });
			run("carriage-return high-byte band resize " + std::to_string(depth) + "-bit",
				[depth] { testHighByteBandResize(depth, 0x0D); });
		}
		run("RGB palette conversion", [] { testTruecolorConversion(LCT_RGB); });
		run("RGBA palette conversion", [] { testTruecolorConversion(LCT_RGBA); });
		run("stream only libdeflate accepts", testStreamOnlyLibdeflateAccepts);
		run("re-encoded cover stream", testReencodedCoverStream);
		run("truecolor tRNS validation", testTruecolorTrnsValidation);
		run("decoder max_output_size limit", testDecoderMaxOutputSize);
		run("illegal PNG filter type", testIllegalFilterType);
		run("4096-pixel cover dimension limit", testMaxDimensionLimit);
	} catch (const std::exception&) {
		return 1;
	}
	std::cout << "All " << passed << " indexed-image regressions passed.\n";
}

// Check each direction independently. libpng uses padded rows, while LodePNG
// packs palette pixels continuously across row boundaries.
#include "png_fixtures.h"

#include <png.h>

#include <array>
#include <iostream>
#include <random>

namespace {

using namespace image_processing_internal;

void compare(std::mt19937& random, unsigned bits, int interlace, int filter, unsigned width) {
	constexpr unsigned height = 73;
	const unsigned row_bits = width * bits;
	const unsigned stride = (row_bits + 7) / 8;
	const int depth = static_cast<int>(std::min(bits, 8u));
	const int type = bits == 24 ? PNG_COLOR_TYPE_RGB :
		bits == 32 ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_PALETTE;

	vBytes pixels(height * stride);
	for (auto& byte : pixels) byte = static_cast<Byte>(random());
	std::array<png_bytep, height> rows;
	vBytes packed((height * row_bits + 7) / 8);
	for (unsigned y = 0; y < height; ++y) {
		rows[y] = pixels.data() + y * stride;
		for (unsigned bit = 0; bit < row_bits; ++bit) {
			const auto dest = y * row_bits + bit;
			const unsigned value = (rows[y][bit / 8] >> (7 - bit % 8)) & 1u;
			packed[dest / 8] |= static_cast<Byte>(value << (7 - dest % 8));
		}
	}

	vBytes file;
	auto writer = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	require(writer, "libpng writer allocation");
	auto header = png_create_info_struct(writer);
	require(header, "libpng write header allocation");
	png_set_write_fn(writer, &file, [](png_structp png, png_bytep data, size_t size) {
		auto& out = *static_cast<vBytes*>(png_get_io_ptr(png));
		out.insert(out.end(), data, data + size);
	}, nullptr);
	png_set_IHDR(writer, header, width, height, depth, type, interlace, 0, 0);
	png_color palette[256]{};
	if (type == PNG_COLOR_TYPE_PALETTE) {
		for (unsigned i = 0; i < 256; ++i) palette[i].red = static_cast<Byte>(i);
		png_set_PLTE(writer, header, palette, 1 << depth);
	}
	png_set_filter(writer, 0, filter);
	png_write_info(writer, header);
	png_write_image(writer, rows.data());
	png_write_end(writer, header);
	png_destroy_write_struct(&writer, &header);

	ScopedLodePngState state;
	useSystemZlib(state);
	if (width % 2) useFastInflate(state);
	unsigned w, h;
	vBytes decoded;
	checkLodepng(decodePng(decoded, w, h, state, file));
	require(w == width && h == height && decoded == packed, "LodePNG decode mismatch");

	state.info_png.interlace_method = 0;
	if (bits > 8) useTruecolorDeflate(state);
	checkLodepng(encodePngWithState(file, packed.data(), width, height, state));
	auto reader = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	require(reader, "libpng reader allocation");
	header = png_create_info_struct(reader);
	require(header, "libpng read header allocation");
	std::span<const Byte> remaining(file);
	png_set_read_fn(reader, &remaining, [](png_structp png, png_bytep data, size_t size) {
		auto& input = *static_cast<std::span<const Byte>*>(png_get_io_ptr(png));
		if (input.size() < size) png_error(png, "truncated encoded PNG");
		std::copy_n(input.data(), size, data);
		input = input.subspan(size);
	});
	png_read_info(reader, header);
	require(png_get_image_width(reader, header) == width && png_get_image_height(reader, header) == height
		&& png_get_rowbytes(reader, header) == stride && png_get_color_type(reader, header) == type
		&& png_get_bit_depth(reader, header) == depth, "LodePNG header mismatch");
	vBytes result(pixels.size());
	for (unsigned y = 0; y < height; ++y) rows[y] = result.data() + y * stride;
	png_read_image(reader, rows.data());
	png_read_end(reader, header);
	png_destroy_read_struct(&reader, &header, nullptr);
	for (unsigned y = 0; y < height; ++y) {
		for (unsigned bit = 0; bit < row_bits; ++bit) {
			const auto offset = y * stride + bit / 8;
			require(((pixels[offset] ^ result[offset]) & (128u >> (bit % 8))) == 0, "LodePNG encode mismatch");
		}
	}
}

} // namespace

int main() {
	std::mt19937 random(22);
	unsigned cases = 0;
	for (unsigned bits : {1u, 2u, 4u, 8u, 24u, 32u})
	for (int interlace : {PNG_INTERLACE_NONE, PNG_INTERLACE_ADAM7})
	for (int filter : {PNG_FILTER_NONE, PNG_FILTER_SUB, PNG_FILTER_UP, PNG_FILTER_AVG, PNG_FILTER_PAETH})
	for (unsigned width = 68; width < 84; ++width) {
		compare(random, bits, interlace, filter, width);
		++cases;
	}
	std::cout << cases << " libpng comparisons passed\n";
}

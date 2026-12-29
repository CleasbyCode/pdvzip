#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {

struct ResizeAxisSample {
	unsigned lower{};
	unsigned upper{};
	float lower_weight{};
	float upper_weight{};
};

[[nodiscard]] std::vector<ResizeAxisSample> buildResizeAxisSamples(unsigned source_size, unsigned target_size) {
	constexpr double SAMPLING_OFFSET = 0.5;

	std::vector<ResizeAxisSample> samples(target_size);
	const double ratio = static_cast<double>(source_size) / static_cast<double>(target_size);

	for (unsigned i = 0; i < target_size; ++i) {
		const double source_position = std::clamp(
			(i + SAMPLING_OFFSET) * ratio - SAMPLING_OFFSET,
			0.0,
			static_cast<double>(source_size - 1)
		);
		const unsigned lower = static_cast<unsigned>(source_position);
		const float upper_weight = static_cast<float>(source_position - static_cast<double>(lower));

		samples[i] = ResizeAxisSample{
			.lower = lower,
			.upper = std::min(lower + 1, source_size - 1),
			.lower_weight = 1.0f - upper_weight,
			.upper_weight = upper_weight
		};
	}

	return samples;
}

// Horizontally resampled scanline stored as 4 floats per destination pixel:
// [R, G, B, 0] for RGB, or premultiplied [R*A, G*A, B*A, A] for RGBA so the
// subsequent vertical pass is algebraically identical to 2D alpha-weighted
// bilinear filtering while filtering each source row at most once.
struct CachedHorizontalRow {
	unsigned source_y{std::numeric_limits<unsigned>::max()};
	bool all_opaque{true};
	std::unique_ptr<float[]> data{};
};

// Bit-exact match for std::clamp(std::round(value), 0.0f, 255.0f) across every
// representable IEEE-754 float without invoking libm roundf@PLT (widening to
// double avoids the single 0.49999997f + 0.5f == 1.0f float-rounding edge case).
[[nodiscard]] inline Byte roundClampedByte(float value) noexcept {
	return static_cast<Byte>(static_cast<double>(std::clamp(value, 0.0f, 255.0f)) + 0.5);
}

template <unsigned Channels>
void computeHorizontalRow(
	CachedHorizontalRow& out,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned source_y,
	const std::vector<ResizeAxisSample>& x_samples
) noexcept {
	const std::size_t source_row_stride = static_cast<std::size_t>(width) * Channels;
	const Byte* const source_row = pixels.data() + static_cast<std::size_t>(source_y) * source_row_stride;
	float* const dst = out.data.get();
	const unsigned new_width = static_cast<unsigned>(x_samples.size());

	out.source_y = source_y;
	unsigned alpha_and = 0xFFU;

	for (unsigned x = 0; x < new_width; ++x) {
		const ResizeAxisSample& x_sample = x_samples[x];
		const Byte* const left_px = source_row + static_cast<std::size_t>(x_sample.lower) * Channels;
		const Byte* const right_px = source_row + static_cast<std::size_t>(x_sample.upper) * Channels;
		float* const slot = dst + static_cast<std::size_t>(x) * 4;

		if constexpr (Channels == 4) {
			alpha_and &= static_cast<unsigned>(left_px[3]) & static_cast<unsigned>(right_px[3]);
			const float lw = x_sample.lower_weight * static_cast<float>(left_px[3]);
			const float rw = x_sample.upper_weight * static_cast<float>(right_px[3]);
			slot[0] = lw * static_cast<float>(left_px[0]) + rw * static_cast<float>(right_px[0]);
			slot[1] = lw * static_cast<float>(left_px[1]) + rw * static_cast<float>(right_px[1]);
			slot[2] = lw * static_cast<float>(left_px[2]) + rw * static_cast<float>(right_px[2]);
			slot[3] = lw + rw;
		} else {
			slot[0] = x_sample.lower_weight * static_cast<float>(left_px[0])
				+ x_sample.upper_weight * static_cast<float>(right_px[0]);
			slot[1] = x_sample.lower_weight * static_cast<float>(left_px[1])
				+ x_sample.upper_weight * static_cast<float>(right_px[1]);
			slot[2] = x_sample.lower_weight * static_cast<float>(left_px[2])
				+ x_sample.upper_weight * static_cast<float>(right_px[2]);
			slot[3] = 0.0f;
		}
	}
	out.all_opaque = (Channels != 4) || (alpha_and == 0xFFU);
}

template <unsigned Channels>
void blendVerticalRow(
	Byte* destination_row,
	const CachedHorizontalRow& top,
	const CachedHorizontalRow& bottom,
	unsigned new_width,
	float top_weight,
	float bottom_weight
) noexcept {
	constexpr float INV_255 = 1.0f / 255.0f;
	const float* const top_data = top.data.get();
	const float* const bottom_data = bottom.data.get();

	if constexpr (Channels == 3) {
		for (unsigned x = 0; x < new_width; ++x) {
			for (unsigned c = 0; c < 3; ++c) {
				const std::size_t at = static_cast<std::size_t>(x) * 4 + c;
				destination_row[static_cast<std::size_t>(x) * 3 + c] = roundClampedByte(
					top_weight * top_data[at] + bottom_weight * bottom_data[at]);
			}
		}
		return;
	}
	if (Channels == 4 && top.all_opaque && bottom.all_opaque) {
		for (unsigned x = 0; x < new_width; ++x) {
			const std::size_t offset = static_cast<std::size_t>(x) * 4;
			for (unsigned c = 0; c < 3; ++c) {
				destination_row[offset + c] = roundClampedByte(
					(top_weight * top_data[offset + c] + bottom_weight * bottom_data[offset + c]) * INV_255);
			}
			destination_row[offset + 3] = Byte{255};
		}
		return;
	}
	for (unsigned x = 0; x < new_width; ++x) {
		const std::size_t offset = static_cast<std::size_t>(x) * 4;
		const auto blend = [&](unsigned c) {
			return top_weight * top_data[offset + c] + bottom_weight * bottom_data[offset + c];
		};
		const float r = blend(0), g = blend(1), b = blend(2), a = blend(3);

		Byte* const dst = destination_row + offset;
		if (a < 0.5f) {
			std::fill_n(dst, 4, Byte{0});
			continue;
		}
		const float inv_alpha = 1.0f / a;
		dst[0] = roundClampedByte(r * inv_alpha);
		dst[1] = roundClampedByte(g * inv_alpha);
		dst[2] = roundClampedByte(b * inv_alpha);
		dst[3] = roundClampedByte(a);
	}
}

// Exact half-up pixel-centre rounding: floor((i + 0.5) * source / target),
// matching std::round((i + 0.5) * ratio - 0.5) without pulling in libm.
[[nodiscard]] std::vector<unsigned> nearestCoordinates(unsigned source, unsigned target) {
	std::vector<unsigned> result(target);
	const std::uint64_t denom = 2ULL * target;
	for (unsigned i = 0; i < target; ++i) {
		result[i] = static_cast<unsigned>(
			((2ULL * i + 1ULL) * static_cast<std::uint64_t>(source)) / denom);
	}
	return result;
}

// LodePNG raw rows share bytes. Carry a partial byte across row boundaries
// and zero only the unused low bits of the last byte. Keep duplicate indices.
template<unsigned Depth>
void resizePackedIndices(Byte* dst, const Byte* src, unsigned width,
	std::span<const unsigned> xs, std::span<const unsigned> ys) {
	constexpr unsigned per_byte = 8 / Depth;
	constexpr unsigned mask = (1u << Depth) - 1;
	unsigned pending = 0;
	unsigned bits = 0;
	for (unsigned y : ys) {
		const std::size_t row = static_cast<std::size_t>(y) * width;
		for (unsigned x : xs) {
			const std::size_t pixel = row + x;
			const unsigned shift = 8 - Depth - static_cast<unsigned>(pixel % per_byte) * Depth;
			const unsigned index = (src[pixel / per_byte] >> shift) & mask;
			pending = (pending << Depth) | index;
			bits += Depth;
			if (bits == 8) {
				*dst++ = static_cast<Byte>(pending);
				pending = bits = 0;
			}
		}
	}
	if (bits) *dst = static_cast<Byte>(pending << (8 - bits));
}

[[nodiscard]] ByteBuffer resizePaletteImage(std::span<const Byte> source, unsigned width,
	unsigned height, unsigned new_width, unsigned new_height, unsigned depth) {
	const auto ys = nearestCoordinates(height, new_height);
	const std::size_t count = checkedMultiply(new_width, new_height, "Image Error: Resized image dimensions overflow.");
	const auto bits = checkedMultiply(count, depth, "Image Error: Packed image size overflow.");
	ByteBuffer output(bits / 8 + (bits % 8 != 0));
	// When only the height changes and each packed row starts on a byte boundary,
	// copy full rows directly instead of unpacking and repacking every bit.
	if (width == new_width && (static_cast<std::size_t>(width) * depth) % 8 == 0) {
		const std::size_t row_bytes = (static_cast<std::size_t>(width) * depth) / 8;
		Byte* dst = output.data();
		for (unsigned y : ys) {
			std::memcpy(dst, source.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes);
			dst += row_bytes;
		}
		return output;
	}

	const auto xs = nearestCoordinates(width, new_width);
	// A small width reduction removes isolated columns. Each missing
	// column can start at most one new run. Keep the gather loop for
	// fragmented rows where many tiny memcpy calls would cost more.
	if (depth == 8 && width - new_width + 1 <= new_width / 8) {
		struct Run { unsigned start, length; };
		std::vector<Run> runs;
		runs.reserve(width - new_width + 1);
		for (unsigned x : xs) {
			if (!runs.empty() && x == runs.back().start + runs.back().length) {
				++runs.back().length;
			} else {
				runs.push_back({x, 1});
			}
		}
		Byte* dst = output.data();
		for (unsigned y : ys) {
			const Byte* row = source.data() + static_cast<std::size_t>(y) * width;
			for (const auto& run : runs) {
				std::memcpy(dst, row + run.start, run.length);
				dst += run.length;
			}
		}
		return output;
	}
	switch (depth) {
		case 1: resizePackedIndices<1>(output.data(), source.data(), width, xs, ys); break;
		case 2: resizePackedIndices<2>(output.data(), source.data(), width, xs, ys); break;
		case 4: resizePackedIndices<4>(output.data(), source.data(), width, xs, ys); break;
		case 8: resizePackedIndices<8>(output.data(), source.data(), width, xs, ys); break;
		default: throw std::runtime_error("Image Error: Unsupported palette bit depth.");
	}
	return output;
}

// Separable 2-pass truecolor bilinear resampler using a 2-row horizontal cache
// so each source scanline is horizontally filtered at most once. IHDR Linux
// safety depends only on dimensions/bit-depth/color-type, never pixel values.
template <unsigned Channels>
void resizeTruecolorImage(
	std::span<Byte> resized,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned new_width,
	unsigned new_height,
	const std::vector<ResizeAxisSample>& x_samples,
	const std::vector<ResizeAxisSample>& y_samples
) {
	const std::size_t destination_row_stride = static_cast<std::size_t>(new_width) * Channels;
	const std::size_t row_floats = static_cast<std::size_t>(new_width) * 4;

	std::array<CachedHorizontalRow, 2> row_cache{{
		{ .data = std::make_unique_for_overwrite<float[]>(row_floats) },
		{ .data = std::make_unique_for_overwrite<float[]>(row_floats) }
	}};

	auto ensureRow = [&](unsigned target_y, unsigned keep_y) -> const CachedHorizontalRow& {
		if (row_cache[0].source_y == target_y) {
			return row_cache[0];
		}
		if (row_cache[1].source_y == target_y) {
			return row_cache[1];
		}
		CachedHorizontalRow& slot = (row_cache[0].source_y == keep_y) ? row_cache[1] : row_cache[0];
		computeHorizontalRow<Channels>(slot, pixels, width, target_y, x_samples);
		return slot;
	};

	for (unsigned y = 0; y < new_height; ++y) {
		const ResizeAxisSample& y_sample = y_samples[y];
		Byte* const destination_row = resized.data() + static_cast<std::size_t>(y) * destination_row_stride;

		if (y_sample.upper_weight == 0.0f || y_sample.lower == y_sample.upper) {
			const CachedHorizontalRow& top = ensureRow(y_sample.lower, y_sample.lower);
			blendVerticalRow<Channels>(destination_row, top, top, new_width, 1.0f, 0.0f);
		} else {
			const CachedHorizontalRow& top = ensureRow(y_sample.lower, y_sample.upper);
			const CachedHorizontalRow& bottom = ensureRow(y_sample.upper, y_sample.lower);
			blendVerticalRow<Channels>(
				destination_row, top, bottom, new_width,
				y_sample.lower_weight, y_sample.upper_weight);
		}
	}
}

void validateResizeTarget(unsigned new_width, unsigned new_height, unsigned width, unsigned height) {
	using image_processing_internal::MIN_IMAGE_DIMENSION;

	if (new_width < MIN_IMAGE_DIMENSION || new_height < MIN_IMAGE_DIMENSION) {
		throw std::runtime_error("Image Error: Resize target dimensions are below the minimum.");
	}
	if (new_width > width || new_height > height) {
		throw std::runtime_error("Image Error: Resize target must not exceed source dimensions.");
	}
}

void validateSourceBufferSize(std::span<const Byte> pixels, unsigned width, unsigned height, std::size_t bytes_per_pixel) {
	const std::size_t source_pixel_count = checkedMultiply(
		static_cast<std::size_t>(width),
		static_cast<std::size_t>(height),
		"Image Error: Source image dimensions overflow.");
	const std::size_t source_byte_count = checkedMultiply(
		source_pixel_count,
		bytes_per_pixel,
		"Image Error: Source image buffer size overflow.");
	if (pixels.size() < source_byte_count) {
		throw std::runtime_error("Image Error: Decoded image buffer is truncated.");
	}
}

[[nodiscard]] ByteBuffer makeResizedPixelBuffer(unsigned new_width, unsigned new_height, std::size_t bytes_per_pixel) {
	const std::size_t resized_pixel_count = checkedMultiply(
		static_cast<std::size_t>(new_width),
		static_cast<std::size_t>(new_height),
		"Image Error: Resized image dimensions overflow.");
	return ByteBuffer(checkedMultiply(
		resized_pixel_count,
		bytes_per_pixel,
		"Image Error: Resized image buffer size overflow."));
}

void initEncodeState(
	LodePNGState& encode_state,
	const LodePNGColorMode& png_color,
	bool is_palette) {

	image_processing_internal::useSystemZlib(encode_state);
	if (!is_palette) {
		image_processing_internal::useTruecolorDeflate(encode_state);
	}

	// A color key cannot represent the partial coverage created by filtering.
	const auto output_color_type = png_color.colortype == LCT_RGB && png_color.key_defined
		? LCT_RGBA : png_color.colortype;
	encode_state.info_png.color.colortype = output_color_type;
	encode_state.info_png.color.bitdepth = png_color.bitdepth;

	if (is_palette) {
		image_processing_internal::copyPalette(png_color.palette, png_color.palettesize, encode_state.info_png.color);
	}
}

// RGB with a transparent color key to RGBA.
void expandColorKey(std::span<Byte> dst, std::span<const Byte> src, const LodePNGColorMode& color) {
	const Byte* s = src.data();
	for (std::size_t i = 0; i < dst.size(); i += 4, s += 3) {
		dst[i] = s[0];
		dst[i + 1] = s[1];
		dst[i + 2] = s[2];
		dst[i + 3] = (s[0] == color.key_r && s[1] == color.key_g && s[2] == color.key_b) ? Byte{0} : Byte{255};
	}
}

}  // namespace

namespace image_processing_internal {

void resizeDecodedImage(
	vBytes& image_file_vec,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned height,
	const LodePNGColorMode& color,
	unsigned new_width,
	unsigned new_height,
	PixelReleaseHook release_source) {

	validateResizeTarget(new_width, new_height, width, height);

	const bool is_palette = color.colortype == LCT_PALETTE;
	unsigned channels = lodepng_get_channels(&color);

	const bool same_dimensions = (new_width == width && new_height == height);

	// Only an RGB color key needs a converted copy of the pixels.
	ByteBuffer owned_pixels;
	std::span<const Byte> source_pixels = pixels;
	if (is_palette) {
		(void)checkedPaletteIndexCount(source_pixels, width, height, color.bitdepth);
	} else {
		validateSourceBufferSize(source_pixels, width, height, channels);
	}

	ScopedLodePngState encode_state;
	initEncodeState(encode_state, color, is_palette);
	if (!is_palette && color.key_defined) {
		channels = 4;
		owned_pixels = makeResizedPixelBuffer(width, height, channels);
		expandColorKey(owned_pixels, source_pixels, color);
		source_pixels = owned_pixels;
		release_source.release();
	}

	ByteBuffer resized;
	const Byte* encode_input = source_pixels.data();
	if (!same_dimensions) {
		if (is_palette) {
			resized = resizePaletteImage(source_pixels, width, height, new_width, new_height, color.bitdepth);
		} else {
			const auto x_samples = buildResizeAxisSamples(width, new_width);
			const auto y_samples = buildResizeAxisSamples(height, new_height);
			resized = makeResizedPixelBuffer(new_width, new_height, channels);
			if (channels == 4) {
				resizeTruecolorImage<4>(resized, source_pixels, width, new_width, new_height, x_samples, y_samples);
			} else {
				resizeTruecolorImage<3>(resized, source_pixels, width, new_width, new_height, x_samples, y_samples);
			}
		}
		owned_pixels.reset();
		release_source.release();
		encode_input = resized.data();
	}

	// Keep the source format, except RGB color keys now use an alpha channel.
	const unsigned error = encodePngWithState(image_file_vec, encode_input, new_width, new_height, encode_state);
	throwLodepngError("LodePNG encode error", error);
}

}  // namespace image_processing_internal

#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

// Permit the portable path to be exercised on x86 builds as well.
#ifndef PDVZIP_HAS_X86_SIMD
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define PDVZIP_HAS_X86_SIMD 1
#else
#define PDVZIP_HAS_X86_SIMD 0
#endif
#endif

#if PDVZIP_HAS_X86_SIMD
#include <immintrin.h>
#endif

namespace {

struct ResizeAxisSample {
	unsigned lower{};
	unsigned upper{};
	unsigned nearest{};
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
			.nearest = static_cast<unsigned>(std::round(source_position)),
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

#if PDVZIP_HAS_X86_SIMD

[[nodiscard]] inline __m128 unpackU32BytesToFloat(std::uint32_t packed) noexcept {
	const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(packed));
	const __m128i words = _mm_unpacklo_epi8(bytes, _mm_setzero_si128());
	const __m128i dwords = _mm_unpacklo_epi16(words, _mm_setzero_si128());
	return _mm_cvtepi32_ps(dwords);
}

[[nodiscard]] inline __m128 loadRgbaAsFloat(const Byte* source) noexcept {
	std::uint32_t packed = 0;
	std::memcpy(&packed, source, 4);
	return unpackU32BytesToFloat(packed);
}

// Guard the final 3-byte RGB pixel of the source buffer against a 4-byte load.
[[nodiscard]] inline __m128 loadRgbAsFloat(const Byte* source, std::size_t bytes_available) noexcept {
	std::uint32_t packed = 0;
	if (bytes_available >= 4) {
		std::memcpy(&packed, source, 4);
	} else {
		packed = static_cast<std::uint32_t>(source[0])
			| (static_cast<std::uint32_t>(source[1]) << 8U)
			| (static_cast<std::uint32_t>(source[2]) << 16U);
	}
	return unpackU32BytesToFloat(packed);
}

// Given [a, a, a, a] and [1, 1, 1, 1], returns [a, a, a, 1] using pure SSE2.
[[nodiscard]] inline __m128 makeRgbFactorAlphaOne(__m128 a_broadcast, __m128 ones) noexcept {
	const __m128 a_then_ones = _mm_move_ss(ones, a_broadcast);
	return _mm_shuffle_ps(a_broadcast, a_then_ones, _MM_SHUFFLE(1, 0, 0, 0));
}

[[nodiscard]] inline __m128 premultiplyRgbaSimd(__m128 rgba, __m128 ones) noexcept {
	const __m128 alpha = _mm_shuffle_ps(rgba, rgba, _MM_SHUFFLE(3, 3, 3, 3));
	return _mm_mul_ps(rgba, makeRgbFactorAlphaOne(alpha, ones));
}

template <unsigned Channels>
inline void storeRoundedPixelSimd(Byte* destination, __m128 value) noexcept {
	const __m128 clamped = _mm_min_ps(_mm_max_ps(value, _mm_setzero_ps()), _mm_set1_ps(255.0f));
	const __m128 biased = _mm_add_ps(clamped, _mm_set1_ps(0.5f));
	const __m128i i32 = _mm_cvttps_epi32(biased);
	const __m128i i16 = _mm_packs_epi32(i32, i32);
	const __m128i u8 = _mm_packus_epi16(i16, i16);
	const std::uint32_t packed = static_cast<std::uint32_t>(_mm_cvtsi128_si32(u8));

	if constexpr (Channels == 4) {
		std::memcpy(destination, &packed, 4);
	} else {
		destination[0] = static_cast<Byte>(packed & 0xFFU);
		destination[1] = static_cast<Byte>((packed >> 8U) & 0xFFU);
		destination[2] = static_cast<Byte>((packed >> 16U) & 0xFFU);
	}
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
	const std::size_t row_byte_offset = static_cast<std::size_t>(source_y) * source_row_stride;
	const Byte* const source_row = pixels.data() + row_byte_offset;
	const std::size_t row_bytes_to_end = pixels.size() - row_byte_offset;
	float* const dst = out.data.get();
	const unsigned new_width = static_cast<unsigned>(x_samples.size());
	const __m128 ones = _mm_set1_ps(1.0f);

	out.source_y = source_y;
	unsigned alpha_and = 0xFFU;

	if (new_width == width) {
		for (unsigned x = 0; x < new_width; ++x) {
			const std::size_t px_offset = static_cast<std::size_t>(x) * Channels;
			const Byte* const px = source_row + px_offset;
			__m128 v;
			if constexpr (Channels == 4) {
				alpha_and &= static_cast<unsigned>(px[3]);
				v = premultiplyRgbaSimd(loadRgbaAsFloat(px), ones);
			} else {
				v = loadRgbAsFloat(px, row_bytes_to_end - px_offset);
			}
			_mm_storeu_ps(dst + static_cast<std::size_t>(x) * 4, v);
		}
		out.all_opaque = (Channels != 4) || (alpha_and == 0xFFU);
		return;
	}

	for (unsigned x = 0; x < new_width; ++x) {
		const ResizeAxisSample& x_sample = x_samples[x];
		const std::size_t left_offset = static_cast<std::size_t>(x_sample.lower) * Channels;
		const std::size_t right_offset = static_cast<std::size_t>(x_sample.upper) * Channels;
		const Byte* const left_px = source_row + left_offset;
		const Byte* const right_px = source_row + right_offset;

		__m128 left;
		__m128 right;
		if constexpr (Channels == 4) {
			alpha_and &= static_cast<unsigned>(left_px[3]) & static_cast<unsigned>(right_px[3]);
			left = premultiplyRgbaSimd(loadRgbaAsFloat(left_px), ones);
			right = premultiplyRgbaSimd(loadRgbaAsFloat(right_px), ones);
		} else {
			left = loadRgbAsFloat(left_px, row_bytes_to_end - left_offset);
			right = loadRgbAsFloat(right_px, row_bytes_to_end - right_offset);
		}

		const __m128 blended = _mm_add_ps(
			_mm_mul_ps(left, _mm_set1_ps(x_sample.lower_weight)),
			_mm_mul_ps(right, _mm_set1_ps(x_sample.upper_weight)));
		_mm_storeu_ps(dst + static_cast<std::size_t>(x) * 4, blended);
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
	float bottom_weight,
	bool single_row
) noexcept {
	const float* const top_data = top.data.get();
	const float* const bottom_data = bottom.data.get();
	const __m128 top_w = _mm_set1_ps(top_weight);
	const __m128 bottom_w = _mm_set1_ps(bottom_weight);
	const __m128 ones = _mm_set1_ps(1.0f);
	const __m128 opaque_unpremul = _mm_setr_ps(1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f);
	const bool row_opaque = top.all_opaque && (single_row || bottom.all_opaque);

	for (unsigned x = 0; x < new_width; ++x) {
		const std::size_t offset = static_cast<std::size_t>(x) * 4;
		__m128 sum = _mm_loadu_ps(top_data + offset);
		if (!single_row) {
			sum = _mm_add_ps(
				_mm_mul_ps(sum, top_w),
				_mm_mul_ps(_mm_loadu_ps(bottom_data + offset), bottom_w));
		}

		Byte* const dst = destination_row + static_cast<std::size_t>(x) * Channels;
		if constexpr (Channels == 4) {
			if (row_opaque) {
				sum = _mm_mul_ps(sum, opaque_unpremul);
			} else {
				const __m128 alpha_vec = _mm_shuffle_ps(sum, sum, _MM_SHUFFLE(3, 3, 3, 3));
				if (_mm_cvtss_f32(alpha_vec) < 0.5f) {
					std::fill_n(dst, 4, Byte{0});
					continue;
				}
				sum = _mm_div_ps(sum, makeRgbFactorAlphaOne(alpha_vec, ones));
			}
		}

		storeRoundedPixelSimd<Channels>(dst, sum);
	}
}

#else

[[nodiscard]] inline Byte roundClampedByte(float value) noexcept {
	return static_cast<Byte>(std::clamp(std::round(value), 0.0f, 255.0f));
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

	if (new_width == width) {
		for (unsigned x = 0; x < new_width; ++x) {
			const Byte* const px = source_row + static_cast<std::size_t>(x) * Channels;
			float* const slot = dst + static_cast<std::size_t>(x) * 4;
			if constexpr (Channels == 4) {
				const float a = static_cast<float>(px[3]);
				alpha_and &= static_cast<unsigned>(px[3]);
				slot[0] = static_cast<float>(px[0]) * a;
				slot[1] = static_cast<float>(px[1]) * a;
				slot[2] = static_cast<float>(px[2]) * a;
				slot[3] = a;
			} else {
				slot[0] = static_cast<float>(px[0]);
				slot[1] = static_cast<float>(px[1]);
				slot[2] = static_cast<float>(px[2]);
				slot[3] = 0.0f;
			}
		}
		out.all_opaque = (Channels != 4) || (alpha_and == 0xFFU);
		return;
	}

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
	float bottom_weight,
	bool single_row
) noexcept {
	constexpr float INV_255 = 1.0f / 255.0f;
	const float* const top_data = top.data.get();
	const float* const bottom_data = bottom.data.get();
	const bool row_opaque = top.all_opaque && (single_row || bottom.all_opaque);

	for (unsigned x = 0; x < new_width; ++x) {
		const std::size_t offset = static_cast<std::size_t>(x) * 4;
		float r = top_data[offset];
		float g = top_data[offset + 1];
		float b = top_data[offset + 2];
		float a = top_data[offset + 3];
		if (!single_row) {
			r = top_weight * r + bottom_weight * bottom_data[offset];
			g = top_weight * g + bottom_weight * bottom_data[offset + 1];
			b = top_weight * b + bottom_weight * bottom_data[offset + 2];
			if constexpr (Channels == 4) {
				a = top_weight * a + bottom_weight * bottom_data[offset + 3];
			}
		}

		Byte* const dst = destination_row + static_cast<std::size_t>(x) * Channels;
		if constexpr (Channels == 4) {
			if (row_opaque) {
				dst[0] = roundClampedByte(r * INV_255);
				dst[1] = roundClampedByte(g * INV_255);
				dst[2] = roundClampedByte(b * INV_255);
				dst[3] = Byte{255};
			} else {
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
		} else {
			dst[0] = roundClampedByte(r);
			dst[1] = roundClampedByte(g);
			dst[2] = roundClampedByte(b);
		}
	}
}

#endif

void resizePaletteImage(
	std::span<Byte> resized,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned new_width,
	unsigned new_height,
	const std::vector<ResizeAxisSample>& x_samples,
	const std::vector<ResizeAxisSample>& y_samples
) {
	if (new_width == width) {
		for (unsigned y = 0; y < new_height; ++y) {
			const std::size_t source_row = static_cast<std::size_t>(y_samples[y].nearest) * width;
			Byte* const destination_row = resized.data() + static_cast<std::size_t>(y) * new_width;
			std::memcpy(destination_row, pixels.data() + source_row, width);
		}
		return;
	}

	for (unsigned y = 0; y < new_height; ++y) {
		const std::size_t source_row = static_cast<std::size_t>(y_samples[y].nearest) * width;
		Byte* const destination_row = resized.data() + static_cast<std::size_t>(y) * new_width;

		for (unsigned x = 0; x < new_width; ++x) {
			destination_row[x] = pixels[source_row + x_samples[x].nearest];
		}
	}
}

// Directly sample LodePNG's packed 1/2/4-bit indexed pixel buffer (MSB-first,
// no padding between scanlines) into one unpacked byte per output pixel,
// avoiding an intermediate full-image unpacked source buffer.
void resizePackedPaletteImage(
	std::span<Byte> resized,
	std::span<const Byte> packed,
	unsigned width,
	unsigned new_width,
	unsigned new_height,
	unsigned bitdepth,
	const std::vector<ResizeAxisSample>& x_samples,
	const std::vector<ResizeAxisSample>& y_samples
) {
	const Byte mask = static_cast<Byte>((1u << bitdepth) - 1u);
	const unsigned shift_base = 8u - bitdepth;
	const std::size_t row_bits = static_cast<std::size_t>(width) * bitdepth;

	std::vector<std::size_t> x_bit_offsets(new_width);
	if (new_width == width) {
		for (unsigned x = 0; x < new_width; ++x) {
			x_bit_offsets[x] = static_cast<std::size_t>(x) * bitdepth;
		}
	} else {
		for (unsigned x = 0; x < new_width; ++x) {
			x_bit_offsets[x] = static_cast<std::size_t>(x_samples[x].nearest) * bitdepth;
		}
	}

	const Byte* const src = packed.data();
	for (unsigned y = 0; y < new_height; ++y) {
		const std::size_t row_bit_start = static_cast<std::size_t>(y_samples[y].nearest) * row_bits;
		Byte* const destination_row = resized.data() + static_cast<std::size_t>(y) * new_width;

		for (unsigned x = 0; x < new_width; ++x) {
			const std::size_t bit = row_bit_start + x_bit_offsets[x];
			const unsigned shift = shift_base - static_cast<unsigned>(bit & 7u);
			destination_row[x] = static_cast<Byte>((src[bit >> 3] >> shift) & mask);
		}
	}
}

// Separable 2-pass truecolor bilinear resampler using a 2-row horizontal cache
// so each source scanline is horizontally filtered at most once. The scalar
// path rounds with std::round(); the SIMD path adds 0.5 then truncates. For
// non-negative [0,255]-clamped values they agree within +/-1; IHDR Linux safety
// depends only on dimensions/bit-depth/color-type, never pixel values.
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
	constexpr unsigned INVALID_ROW = std::numeric_limits<unsigned>::max();
	const std::size_t destination_row_stride = static_cast<std::size_t>(new_width) * Channels;
	const std::size_t row_floats = static_cast<std::size_t>(new_width) * 4;

	std::array<CachedHorizontalRow, 2> row_cache{{
		{ .source_y = INVALID_ROW, .all_opaque = true, .data = std::make_unique_for_overwrite<float[]>(row_floats) },
		{ .source_y = INVALID_ROW, .all_opaque = true, .data = std::make_unique_for_overwrite<float[]>(row_floats) }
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
			blendVerticalRow<Channels>(destination_row, top, top, new_width, 1.0f, 0.0f, true);
		} else {
			const CachedHorizontalRow& top = ensureRow(y_sample.lower, y_sample.upper);
			const CachedHorizontalRow& bottom = ensureRow(y_sample.upper, y_sample.lower);
			blendVerticalRow<Channels>(
				destination_row, top, bottom, new_width,
				y_sample.lower_weight, y_sample.upper_weight, false);
		}
	}
}

void validateResizeTarget(unsigned new_width, unsigned new_height, unsigned width, unsigned height) {
	constexpr unsigned MIN_DIMENSION = 68;

	if (new_width < MIN_DIMENSION || new_height < MIN_DIMENSION) {
		throw std::runtime_error("Image Error: Resize target dimensions are below the minimum.");
	}
	if (new_width > width || new_height > height) {
		throw std::runtime_error("Image Error: Resize target must not exceed source dimensions.");
	}
}

void validateDecodedResizeFormat(bool is_palette, unsigned channels, unsigned bitdepth) {
	if (channels == 0) {
		throw std::runtime_error("Image Error: Decoded image reports 0 channels.");
	}
	if (!is_palette && bitdepth != 8) {
		throw std::runtime_error("Image Error: Only 8-bit truecolor PNGs are supported.");
	}
	if (!is_palette && channels != 3 && channels != 4) {
		throw std::runtime_error("Image Error: Resize only supports RGB/RGBA truecolor PNGs.");
	}
}

[[nodiscard]] std::size_t bytesPerPixel(bool is_palette, unsigned channels) {
	return is_palette ? 1 : channels;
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

void resizePixels(
	std::span<Byte> resized,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned new_width,
	unsigned new_height,
	bool is_palette,
	unsigned channels,
	const std::vector<ResizeAxisSample>& x_samples,
	const std::vector<ResizeAxisSample>& y_samples) {

	if (is_palette) {
		resizePaletteImage(resized, pixels, width, new_width, new_height, x_samples, y_samples);
	} else if (channels == 4) {
		resizeTruecolorImage<4>(resized, pixels, width, new_width, new_height, x_samples, y_samples);
	} else {
		resizeTruecolorImage<3>(resized, pixels, width, new_width, new_height, x_samples, y_samples);
	}
}

void initEncodeState(
	LodePNGState& encode_state,
	const LodePNGColorMode& png_color,
	bool is_palette) {

	image_processing_internal::useSystemZlib(encode_state);

	// A color key cannot represent the partial coverage created by filtering.
	const auto output_color_type = png_color.colortype == LCT_RGB && png_color.key_defined
		? LCT_RGBA : png_color.colortype;
	encode_state.info_raw.colortype = output_color_type;
	// Resampling uses one unpacked byte per palette index. LodePNG can convert
	// that raw 8-bit representation back to the original 1/2/4-bit PNG mode.
	encode_state.info_raw.bitdepth = is_palette ? 8 : png_color.bitdepth;
	encode_state.info_png.color.colortype = output_color_type;
	encode_state.info_png.color.bitdepth = png_color.bitdepth;
	encode_state.encoder.auto_convert = 0;

	if (is_palette) {
		image_processing_internal::copyPalette(png_color.palette, png_color.palettesize, encode_state.info_png.color);
		image_processing_internal::copyPalette(png_color.palette, png_color.palettesize, encode_state.info_raw);
	}
}

}  // namespace

namespace image_processing_internal {

void resizeDecodedImage(
	vBytes& image_file_vec,
	std::span<const Byte> pixels,
	unsigned width,
	unsigned height,
	const LodePNGColorMode& pixel_mode,
	const LodePNGColorMode& png_color,
	unsigned new_width,
	unsigned new_height,
	PixelReleaseHook release_source) {

	validateResizeTarget(new_width, new_height, width, height);

	unsigned channels = lodepng_get_channels(&pixel_mode);
	const unsigned bitdepth = pixel_mode.bitdepth;

	const bool is_palette = (pixel_mode.colortype == LCT_PALETTE);
	validateDecodedResizeFormat(is_palette, channels, bitdepth);

	const bool is_packed_palette = is_palette && bitdepth < 8;
	const bool same_dimensions = (new_width == width && new_height == height);

	// Only allocate an owned intermediate buffer when converting truecolor
	// formats (e.g. RGB+tRNS -> RGBA). Sub-byte palette images are sampled
	// directly from their packed representation (or encoded directly when
	// dimensions are unchanged).
	std::optional<ByteBuffer> owned_pixels;
	std::span<const Byte> source_pixels = pixels;
	if (is_packed_palette) {
		(void)checkedPaletteIndexCount(source_pixels, width, height, bitdepth);
	} else {
		validateSourceBufferSize(source_pixels, width, height, bytesPerPixel(is_palette, channels));
	}

	ScopedLodePngState encode_state;
	initEncodeState(encode_state, png_color, is_palette);
	if (is_packed_palette && same_dimensions) {
		encode_state.info_raw.bitdepth = bitdepth;
	}
	// Bring truecolor pixels to the encoder's raw format: RGB color keys become
	// RGBA, and RGBA decoded from a key-free RGB PNG drops its (opaque) alpha.
	if (!is_palette && pixel_mode.colortype != encode_state.info_raw.colortype) {
		const unsigned target_channels = lodepng_get_channels(&encode_state.info_raw);
		ByteBuffer converted = makeResizedPixelBuffer(width, height, target_channels);
		const unsigned error = lodepng_convert(
			converted.data(), source_pixels.data(), &encode_state.info_raw, &pixel_mode, width, height);
		throwLodepngError("LodePNG truecolor conversion error", error);
		owned_pixels = std::move(converted);
		source_pixels = *owned_pixels;
		release_source.release();
		channels = target_channels;
	}

	// Palette images use 1 byte per pixel index; truecolor uses `channels`.
	const std::size_t pixel_size = bytesPerPixel(is_palette, channels);
	ByteBuffer resized;
	const Byte* encode_input = nullptr;
	if (same_dimensions) {
		encode_input = source_pixels.data();
	} else {
		const std::vector<ResizeAxisSample> x_samples = buildResizeAxisSamples(width, new_width);
		const std::vector<ResizeAxisSample> y_samples = buildResizeAxisSamples(height, new_height);

		resized = makeResizedPixelBuffer(new_width, new_height, pixel_size);
		if (is_packed_palette) {
			resizePackedPaletteImage(resized, source_pixels, width, new_width, new_height, bitdepth, x_samples, y_samples);
		} else {
			resizePixels(resized, source_pixels, width, new_width, new_height, is_palette, channels, x_samples, y_samples);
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

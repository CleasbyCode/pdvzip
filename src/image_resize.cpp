#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace {

struct ResizeAxisSample {
	unsigned lower{}, upper{};
	float lower_weight{}, upper_weight{};
};

[[nodiscard]] std::vector<ResizeAxisSample> buildResizeAxisSamples(unsigned src, unsigned dst) {
	std::vector<ResizeAxisSample> samples(dst);
	const double ratio = static_cast<double>(src) / static_cast<double>(dst);
	for (unsigned i = 0; i < dst; ++i) {
		const double pos = std::clamp((i + 0.5) * ratio - 0.5, 0.0, static_cast<double>(src - 1));
		const unsigned lo = static_cast<unsigned>(pos);
		const float hi_w = static_cast<float>(pos - static_cast<double>(lo));
		samples[i] = {lo, std::min(lo + 1, src - 1), 1.0f - hi_w, hi_w};
	}
	return samples;
}

struct CachedHorizontalRow {
	unsigned source_y{std::numeric_limits<unsigned>::max()};
	bool all_opaque{true};
	std::unique_ptr<float[]> data{};
};

[[nodiscard]] inline Byte roundClampedByte(float value) noexcept {
	return static_cast<Byte>(static_cast<double>(std::clamp(value, 0.0f, 255.0f)) + 0.5);
}

template <unsigned Channels>
void computeHorizontalRow(
	CachedHorizontalRow& out, std::span<const Byte> pixels, unsigned width,
	unsigned source_y, const std::vector<ResizeAxisSample>& xs) noexcept {
	const Byte* const row = pixels.data() + static_cast<std::size_t>(source_y) * width * Channels;
	float* const dst = out.data.get();
	out.source_y = source_y;
	unsigned alpha_and = 0xFFU;

	for (unsigned x = 0; x < xs.size(); ++x) {
		const ResizeAxisSample& s = xs[x];
		const Byte* const lp = row + static_cast<std::size_t>(s.lower) * Channels;
		const Byte* const rp = row + static_cast<std::size_t>(s.upper) * Channels;
		float* const slot = dst + static_cast<std::size_t>(x) * 4;
		if constexpr (Channels == 4) {
			alpha_and &= static_cast<unsigned>(lp[3]) & static_cast<unsigned>(rp[3]);
			const float lw = s.lower_weight * static_cast<float>(lp[3]);
			const float rw = s.upper_weight * static_cast<float>(rp[3]);
			for (unsigned c = 0; c < 3; ++c) slot[c] = lw * static_cast<float>(lp[c]) + rw * static_cast<float>(rp[c]);
			slot[3] = lw + rw;
		} else {
			for (unsigned c = 0; c < 3; ++c) {
				slot[c] = s.lower_weight * static_cast<float>(lp[c]) + s.upper_weight * static_cast<float>(rp[c]);
			}
			slot[3] = 0.0f;
		}
	}
	out.all_opaque = (Channels != 4) || (alpha_and == 0xFFU);
}

template <unsigned Channels>
void blendVerticalRow(
	Byte* dst_row, const CachedHorizontalRow& top, const CachedHorizontalRow& bot,
	unsigned new_width, float tw, float bw) noexcept {
	constexpr float INV_255 = 1.0f / 255.0f;
	const float* const td = top.data.get();
	const float* const bd = bot.data.get();

	if constexpr (Channels == 3) {
		for (unsigned x = 0; x < new_width; ++x) {
			for (unsigned c = 0; c < 3; ++c) {
				const std::size_t at = static_cast<std::size_t>(x) * 4 + c;
				dst_row[static_cast<std::size_t>(x) * 3 + c] = roundClampedByte(tw * td[at] + bw * bd[at]);
			}
		}
		return;
	}
	if (Channels == 4 && top.all_opaque && bot.all_opaque) {
		for (unsigned x = 0; x < new_width; ++x) {
			const std::size_t off = static_cast<std::size_t>(x) * 4;
			for (unsigned c = 0; c < 3; ++c) dst_row[off + c] = roundClampedByte((tw * td[off + c] + bw * bd[off + c]) * INV_255);
			dst_row[off + 3] = Byte{255};
		}
		return;
	}
	for (unsigned x = 0; x < new_width; ++x) {
		const std::size_t off = static_cast<std::size_t>(x) * 4;
		const auto blend = [&](unsigned c) { return tw * td[off + c] + bw * bd[off + c]; };
		const float r = blend(0), g = blend(1), b = blend(2), a = blend(3);
		Byte* const dst = dst_row + off;
		if (a < 0.5f) {
			std::fill_n(dst, 4, Byte{0});
			continue;
		}
		const float inv_a = 1.0f / a;
		dst[0] = roundClampedByte(r * inv_a);
		dst[1] = roundClampedByte(g * inv_a);
		dst[2] = roundClampedByte(b * inv_a);
		dst[3] = roundClampedByte(a);
	}
}

[[nodiscard]] std::vector<unsigned> nearestCoordinates(unsigned src, unsigned dst) {
	std::vector<unsigned> result(dst);
	const std::uint64_t denom = 2ULL * dst;
	for (unsigned i = 0; i < dst; ++i) {
		result[i] = static_cast<unsigned>(((2ULL * i + 1ULL) * static_cast<std::uint64_t>(src)) / denom);
	}
	return result;
}

template <unsigned Depth>
void resizePackedIndices(
	Byte* dst, const Byte* src, unsigned width, std::span<const unsigned> xs, std::span<const unsigned> ys) {
	constexpr unsigned per_byte = 8 / Depth, mask = (1u << Depth) - 1;
	unsigned pending = 0, bits = 0;
	for (unsigned y : ys) {
		const std::size_t row = static_cast<std::size_t>(y) * width;
		for (unsigned x : xs) {
			const std::size_t px = row + x;
			const unsigned shift = 8 - Depth - static_cast<unsigned>(px % per_byte) * Depth;
			pending = (pending << Depth) | ((src[px / per_byte] >> shift) & mask);
			bits += Depth;
			if (bits == 8) { *dst++ = static_cast<Byte>(pending); pending = bits = 0; }
		}
	}
	if (bits) *dst = static_cast<Byte>(pending << (8 - bits));
}

[[nodiscard]] ByteBuffer resizePaletteImage(
	std::span<const Byte> source, unsigned width, unsigned height,
	unsigned new_width, unsigned new_height, unsigned depth) {
	const auto ys = nearestCoordinates(height, new_height);
	const std::size_t count = checkedMultiply(new_width, new_height, "Image Error: Resized image dimensions overflow.");
	const std::size_t bits = checkedMultiply(count, depth, "Image Error: Packed image size overflow.");
	ByteBuffer output(bits / 8 + (bits % 8 != 0));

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
	if (depth == 8 && width - new_width + 1 <= new_width / 8) {
		struct Run { unsigned start, length; };
		std::vector<Run> runs;
		runs.reserve(width - new_width + 1);
		for (unsigned x : xs) {
			if (!runs.empty() && x == runs.back().start + runs.back().length) ++runs.back().length;
			else runs.push_back({x, 1});
		}
		Byte* dst = output.data();
		for (unsigned y : ys) {
			const Byte* row = source.data() + static_cast<std::size_t>(y) * width;
			for (const auto& r : runs) { std::memcpy(dst, row + r.start, r.length); dst += r.length; }
		}
		return output;
	}

	switch (depth) {
		case 1: resizePackedIndices<1>(output.data(), source.data(), width, xs, ys); break;
		case 2: resizePackedIndices<2>(output.data(), source.data(), width, xs, ys); break;
		case 4: resizePackedIndices<4>(output.data(), source.data(), width, xs, ys); break;
		case 8: resizePackedIndices<8>(output.data(), source.data(), width, xs, ys); break;
		default: fail("Image Error: Unsupported palette bit depth.");
	}
	return output;
}

template <unsigned Channels>
void resizeTruecolorImage(
	std::span<Byte> resized, std::span<const Byte> pixels, unsigned width,
	unsigned new_width, unsigned new_height,
	const std::vector<ResizeAxisSample>& xs, const std::vector<ResizeAxisSample>& ys) {
	const std::size_t dst_stride = static_cast<std::size_t>(new_width) * Channels;
	const std::size_t row_floats = static_cast<std::size_t>(new_width) * 4;
	std::array<CachedHorizontalRow, 2> cache{{
		{.data = std::make_unique_for_overwrite<float[]>(row_floats)},
		{.data = std::make_unique_for_overwrite<float[]>(row_floats)},
	}};
	const auto ensureRow = [&](unsigned ty, unsigned ky) -> const CachedHorizontalRow& {
		if (cache[0].source_y == ty) return cache[0];
		if (cache[1].source_y == ty) return cache[1];
		CachedHorizontalRow& slot = (cache[0].source_y == ky) ? cache[1] : cache[0];
		computeHorizontalRow<Channels>(slot, pixels, width, ty, xs);
		return slot;
	};
	for (unsigned y = 0; y < new_height; ++y) {
		const ResizeAxisSample& sy = ys[y];
		Byte* const dst_row = resized.data() + static_cast<std::size_t>(y) * dst_stride;
		if (sy.upper_weight == 0.0f || sy.lower == sy.upper) {
			const auto& top = ensureRow(sy.lower, sy.lower);
			blendVerticalRow<Channels>(dst_row, top, top, new_width, 1.0f, 0.0f);
		} else {
			const auto& top = ensureRow(sy.lower, sy.upper);
			const auto& bot = ensureRow(sy.upper, sy.lower);
			blendVerticalRow<Channels>(dst_row, top, bot, new_width, sy.lower_weight, sy.upper_weight);
		}
	}
}

[[nodiscard]] std::size_t checkedPixelBytes(
	unsigned w, unsigned h, std::size_t bpp, std::string_view dim_err, std::string_view buf_err) {
	return checkedMultiply(checkedMultiply(w, h, dim_err), bpp, buf_err);
}

}  // namespace

namespace image_processing_internal {

void resizeDecodedImage(
	vBytes& image_file_vec, std::span<const Byte> pixels, unsigned width, unsigned height,
	const LodePNGColorMode& color, unsigned new_width, unsigned new_height,
	PixelReleaseHook release_source) {
	if (new_width < MIN_IMAGE_DIMENSION || new_height < MIN_IMAGE_DIMENSION) {
		fail("Image Error: Resize target dimensions are below the minimum.");
	}
	if (new_width > width || new_height > height) {
		fail("Image Error: Resize target must not exceed source dimensions.");
	}

	const bool is_palette = color.colortype == LCT_PALETTE;
	unsigned channels = lodepng_get_channels(&color);
	ByteBuffer owned_pixels;
	std::span<const Byte> src = pixels;
	if (is_palette) {
		(void)checkedPaletteIndexCount(src, width, height, color.bitdepth);
	} else if (src.size() < checkedPixelBytes(width, height, channels,
			"Image Error: Source image dimensions overflow.",
			"Image Error: Source image buffer size overflow.")) {
		fail("Image Error: Decoded image buffer is truncated.");
	}

	ScopedLodePngState encode_state;
	useSystemZlib(encode_state);
	if (!is_palette) useTruecolorDeflate(encode_state);
	encode_state.info_png.color.colortype =
		(color.colortype == LCT_RGB && color.key_defined) ? LCT_RGBA : color.colortype;
	encode_state.info_png.color.bitdepth = color.bitdepth;
	if (is_palette) copyPalette(color.palette, color.palettesize, encode_state.info_png.color);

	if (!is_palette && color.key_defined) {
		channels = 4;
		owned_pixels = ByteBuffer(checkedPixelBytes(width, height, channels,
			"Image Error: Resized image dimensions overflow.",
			"Image Error: Resized image buffer size overflow."));
		const Byte* s = src.data();
		for (std::size_t i = 0; i < owned_pixels.size(); i += 4, s += 3) {
			owned_pixels[i] = s[0];
			owned_pixels[i + 1] = s[1];
			owned_pixels[i + 2] = s[2];
			owned_pixels[i + 3] = (s[0] == color.key_r && s[1] == color.key_g && s[2] == color.key_b) ? Byte{0} : Byte{255};
		}
		src = owned_pixels;
		release_source.release();
	}

	ByteBuffer resized;
	const Byte* encode_input = src.data();
	if (new_width != width || new_height != height) {
		if (is_palette) {
			resized = resizePaletteImage(src, width, height, new_width, new_height, color.bitdepth);
		} else {
			const auto xs = buildResizeAxisSamples(width, new_width);
			const auto ys = buildResizeAxisSamples(height, new_height);
			resized = ByteBuffer(checkedPixelBytes(new_width, new_height, channels,
				"Image Error: Resized image dimensions overflow.",
				"Image Error: Resized image buffer size overflow."));
			if (channels == 4) resizeTruecolorImage<4>(resized, src, width, new_width, new_height, xs, ys);
			else resizeTruecolorImage<3>(resized, src, width, new_width, new_height, xs, ys);
		}
		owned_pixels.reset();
		release_source.release();
		encode_input = resized.data();
	}

	throwLodepngError("LodePNG encode error",
		encodePngWithState(image_file_vec, encode_input, new_width, new_height, encode_state));
}

}  // namespace image_processing_internal

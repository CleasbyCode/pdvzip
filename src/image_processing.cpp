#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

using image_processing_internal::PixelReleaseHook;
using image_processing_internal::PngBufferPtr;
using image_processing_internal::RGBA_COMPONENTS;
using image_processing_internal::copyPalette;
using image_processing_internal::MAX_PALETTE_ENTRIES;
using image_processing_internal::MIN_IMAGE_DIMENSION;
using image_processing_internal::resizeDecodedImage;
using image_processing_internal::throwLodepngError;

namespace {

template <typename Owner>
[[nodiscard]] PixelReleaseHook makeReleaseHook(Owner& owner) noexcept {
	return PixelReleaseHook{
		.context = &owner,
		.release_fn = [](void* ptr) noexcept {
			static_cast<Owner*>(ptr)->reset();
		}
	};
}

[[nodiscard]] constexpr std::uint32_t pngChunkType(char a, char b, char c, char d) {
	return (static_cast<std::uint32_t>(static_cast<Byte>(a)) << 24)
		| (static_cast<std::uint32_t>(static_cast<Byte>(b)) << 16)
		| (static_cast<std::uint32_t>(static_cast<Byte>(c)) << 8)
		| static_cast<std::uint32_t>(static_cast<Byte>(d));
}

[[nodiscard]] constexpr std::uint32_t packRgbaKey(Byte red, Byte green, Byte blue, Byte alpha) {
	return (static_cast<std::uint32_t>(red) << 24) | (static_cast<std::uint32_t>(green) << 16)
		| (static_cast<std::uint32_t>(blue) << 8) | static_cast<std::uint32_t>(alpha);
}

struct PngIhdr {
	std::size_t width;
	std::size_t height;
	Byte bit_depth;
	Byte color_type;
};

constexpr uint16_t
	MAX_PLTE_DIMENSION      = 4096,
	MAX_RGB_DIMENSION       = 900,
	// A problem byte in a dimension's high byte makes a whole 256-value band
	// of that dimension unsafe (0x0A and 0x0D are the only such bytes
	// reachable, giving the bands 2560-2815 and 3328-3583 for indexed covers up
	// to 4096). Crossing a band takes a delta of up to 256, so the budget must
	// exceed it; the bands are far enough apart that one crossing is enough.
	MAX_RESIZE_DELTA        = 260;

constexpr std::size_t
	IHDR_WIDTH_START = 0x10,
	IHDR_HEIGHT_END  = 0x18,  // Exclusive: covers width (0x10..0x13) + height (0x14..0x17).
	IHDR_CRC_START   = 0x1D,
	IHDR_CRC_END     = 0x21;  // Exclusive.

class PaletteIndexTable {
	static constexpr std::size_t TABLE_SIZE = 512;
	static_assert(TABLE_SIZE > MAX_PALETTE_ENTRIES && (TABLE_SIZE & (TABLE_SIZE - 1)) == 0);
	static constexpr std::size_t TABLE_MASK = TABLE_SIZE - 1;

	std::array<std::uint32_t, TABLE_SIZE> keys_{};
	std::array<Byte, TABLE_SIZE> values_{};
	std::array<bool, TABLE_SIZE> occupied_{};
	std::uint32_t hash_salt_ = 0;
	std::uint32_t hash_mul_ = 1;

	// Per-instance random salt and odd multiplier prevent offline collision DoS.
	[[nodiscard]] std::size_t hash(std::uint32_t key) const noexcept {
		key ^= hash_salt_;
		key *= hash_mul_;
		key ^= key >> 16;
		key *= 0x7feb352dU;
		key ^= key >> 15;
		key *= 0x846ca68bU;
		key ^= key >> 16;
		return static_cast<std::size_t>(key) & TABLE_MASK;
	}

public:
	PaletteIndexTable() {
		const std::uint64_t seed = randomUint64();
		hash_salt_ = static_cast<std::uint32_t>(seed);
		hash_mul_ = static_cast<std::uint32_t>(seed >> 32) | 1U;
	}
	// Assign indices in insertion order. A new color beyond the palette limit
	// keeps the image in truecolor.
	[[nodiscard]] std::optional<Byte> findOrInsert(std::uint32_t key, std::size_t& count) {
		std::size_t slot = hash(key);
		for (;;) { // The table is larger than the palette, so a free slot exists.
			if (!occupied_[slot]) {
				if (count == MAX_PALETTE_ENTRIES) {
					return std::nullopt;
				}
				occupied_[slot] = true;
				keys_[slot] = key;
				values_[slot] = static_cast<Byte>(count++);
				return values_[slot];
			}
			if (keys_[slot] == key) {
				return values_[slot];
			}
			slot = (slot + 1) & TABLE_MASK;
		}
	}
};

[[nodiscard]] PngIhdr readPngIhdr(std::span<const Byte> png_data) {
	constexpr auto PNG_SIG = std::to_array<Byte>({
		0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
	});

	constexpr std::size_t
		MIN_IHDR_TOTAL_SIZE = 33,
		IHDR_LENGTH_INDEX   = 8,
		IHDR_NAME_INDEX     = 12,
		WIDTH_INDEX         = 16,
		HEIGHT_INDEX        = 20,
		BIT_DEPTH_INDEX     = 24,
		COLOR_TYPE_INDEX    = 25;

	if (png_data.size() < MIN_IHDR_TOTAL_SIZE) {
		throw std::runtime_error("PNG Error: File too small to contain a valid IHDR chunk.");
	}

	if (!std::equal(PNG_SIG.begin(), PNG_SIG.end(), png_data.begin())) {
		throw std::runtime_error("PNG Error: Invalid signature.");
	}

	if (readBe32(png_data, IHDR_NAME_INDEX) != pngChunkType('I', 'H', 'D', 'R')) {
		throw std::runtime_error("PNG Error: First chunk is not IHDR.");
	}
	if (readBe32(png_data, IHDR_LENGTH_INDEX) != 13) {
		throw std::runtime_error("PNG Error: IHDR chunk length is invalid.");
	}

	return PngIhdr{
		.width      = readBe32(png_data, WIDTH_INDEX),
		.height     = readBe32(png_data, HEIGHT_INDEX),
		.bit_depth  = png_data[BIT_DEPTH_INDEX],
		.color_type = png_data[COLOR_TYPE_INDEX]
	};
}

void validateInputPngForDecode(const PngIhdr& ihdr) {
	const bool supported_color_type =
		ihdr.color_type == INDEXED_PLTE
		|| ihdr.color_type == TRUECOLOR_RGB
		|| ihdr.color_type == TRUECOLOR_RGBA;
	if (!supported_color_type) {
		throw std::runtime_error("Image File Error: Unsupported PNG color type.");
	}

	const bool supported_bit_depth =
		(ihdr.color_type == INDEXED_PLTE && (ihdr.bit_depth == 1 || ihdr.bit_depth == 2 || ihdr.bit_depth == 4 || ihdr.bit_depth == 8))
		|| ((ihdr.color_type == TRUECOLOR_RGB || ihdr.color_type == TRUECOLOR_RGBA) && ihdr.bit_depth == 8);
	if (!supported_bit_depth) {
		throw std::runtime_error("Image File Error: Unsupported PNG bit depth.");
	}

	if (ihdr.width < MIN_IMAGE_DIMENSION || ihdr.height < MIN_IMAGE_DIMENSION) {
		throw std::runtime_error("Image File Error: Cover image dimensions are too small.");
	}
	if (ihdr.width > MAX_PLTE_DIMENSION || ihdr.height > MAX_PLTE_DIMENSION) {
		throw std::runtime_error("Image File Error: Cover image dimensions exceed the supported limit.");
	}
}

// PNG eXIf starts with the TIFF header. Only IFD0 describes the cover itself.
// Ignore unrelated metadata and never follow offsets to thumbnails or sub-IFDs.
[[nodiscard]] bool needsOrientationTransform(std::span<const Byte> exif) {
	if (exif.size() < 8) return false;
	const bool little = exif[0] == 'I' && exif[1] == 'I';
	if (!little && !(exif[0] == 'M' && exif[1] == 'M')) return false;
	const auto word = [&](std::size_t offset) {
		const auto value = readLe16(exif, offset);
		return little ? value : std::byteswap(value);
	};
	const auto dword = [&](std::size_t offset) {
		return little ? readLe32(exif, offset) : readBe32(exif, offset);
	};
	if (word(2) != 42) return false;
	const std::size_t directory = dword(4);
	if (directory < 8 || directory > exif.size() - 2) return false;
	const std::size_t entries = word(directory);
	std::size_t pos = directory + 2;
	for (std::size_t i = 0; i < entries && exif.size() - pos >= 12; ++i, pos += 12) {
		// Orientation tag, one inline SHORT.
		if (word(pos) == 0x0112 && word(pos + 2) == 3 && dword(pos + 4) == 1) {
			const auto orientation = word(pos + 8);
			return orientation >= 2 && orientation <= 8;
		}
	}
	return false;
}

// Returns the size of the PNG through its IEND chunk; anything after that is
// not part of the image.
[[nodiscard]] std::size_t validatePngChunkStream(
	std::span<const Byte> png_data, const PngIhdr& ihdr, CoverWarnings& warnings) {
	constexpr std::uint32_t
		IHDR_TYPE = pngChunkType('I', 'H', 'D', 'R'),
		PLTE_TYPE = pngChunkType('P', 'L', 'T', 'E'),
		TRNS_TYPE = pngChunkType('t', 'R', 'N', 'S'),
		IDAT_TYPE = pngChunkType('I', 'D', 'A', 'T'),
		IEND_TYPE = pngChunkType('I', 'E', 'N', 'D');

	constexpr std::size_t
		PNG_SIGNATURE_SIZE = 8,
		CHUNK_OVERHEAD     = 12,
		LENGTH_FIELD_SIZE  = 4,
		TYPE_FIELD_SIZE    = 4;

	std::size_t chunk_start = PNG_SIGNATURE_SIZE;
	bool saw_plte = false;
	std::size_t plte_entries = 0;
	bool saw_trns = false;
	bool saw_idat = false;
	bool idat_sequence_ended = false;

	while (chunk_start < png_data.size()) {
		if (CHUNK_OVERHEAD > png_data.size() - chunk_start) {
			throw std::runtime_error("PNG Error: Truncated chunk header.");
		}

		const std::size_t data_length = readBe32(png_data, chunk_start);
		if (data_length > png_data.size() - chunk_start - CHUNK_OVERHEAD) {
			throw std::runtime_error(concatText(
				"PNG Error: Chunk at offset 0x", toHex(chunk_start, 1, true), " exceeds file size."));
		}

		const std::size_t name_start = chunk_start + LENGTH_FIELD_SIZE;
		const std::size_t data_start = name_start + TYPE_FIELD_SIZE;
		const std::size_t data_end = data_start + data_length;
		const std::size_t chunk_end = data_end + LENGTH_FIELD_SIZE;

		const auto chunk_name = png_data.subspan(name_start, TYPE_FIELD_SIZE);
		const bool valid_name = std::ranges::all_of(chunk_name, [](Byte b) static {
			return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z');
		});
		if (!valid_name) {
			throw std::runtime_error(concatText(
				"PNG Error: Invalid chunk type at offset 0x", toHex(chunk_start, 1, true), "."));
		}

		const std::uint32_t computed_crc = crc32Update(
			0, png_data.subspan(name_start, TYPE_FIELD_SIZE + data_length));
		const std::uint32_t stored_crc = readBe32(png_data, data_end);
		if (computed_crc != stored_crc) {
			const std::string_view type_text(
				reinterpret_cast<const char*>(chunk_name.data()), TYPE_FIELD_SIZE);
			throw std::runtime_error(concatText(
				"PNG Error: CRC mismatch for ", type_text, " chunk."));
		}

		const std::uint32_t chunk_type = readBe32(png_data, name_start);
		if (chunk_type == pngChunkType('a', 'c', 'T', 'L')) {
			warnings.animation = true;
		} else if (chunk_type == pngChunkType('e', 'X', 'I', 'f')) {
			warnings.orientation |= needsOrientationTransform(png_data.subspan(data_start, data_length));
		}
		if (chunk_type == IHDR_TYPE) {
			if (chunk_start != PNG_SIGNATURE_SIZE || data_length != 13) {
				throw std::runtime_error("PNG Error: IHDR must be the first and only IHDR chunk.");
			}
		} else if (chunk_type == PLTE_TYPE) {
			const std::size_t max_entries = ihdr.color_type == INDEXED_PLTE
				? std::min(MAX_PALETTE_ENTRIES, std::size_t{1} << ihdr.bit_depth)
				: MAX_PALETTE_ENTRIES;
			if (saw_plte) {
				throw std::runtime_error("PNG Error: Duplicate PLTE chunk.");
			}
			if (saw_idat || saw_trns) {
				throw std::runtime_error("PNG Error: PLTE must precede tRNS and IDAT.");
			}
			if (data_length == 0 || data_length % 3 != 0 || data_length / 3 > max_entries) {
				throw std::runtime_error("PNG Error: PLTE has an invalid length for the image bit depth.");
			}
			plte_entries = data_length / 3;
			saw_plte = true;
		} else if (chunk_type == TRNS_TYPE) {
			if (saw_trns) {
				throw std::runtime_error("PNG Error: Duplicate tRNS chunk.");
			}
			if (saw_idat) {
				throw std::runtime_error("PNG Error: tRNS must precede IDAT.");
			}
			if (ihdr.color_type == INDEXED_PLTE) {
				if (!saw_plte) {
					throw std::runtime_error("PNG Error: Indexed tRNS must follow PLTE.");
				}
				if (data_length == 0 || data_length > plte_entries) {
					throw std::runtime_error("PNG Error: Indexed tRNS has an invalid length.");
				}
			} else if (ihdr.color_type == TRUECOLOR_RGB) {
				if (data_length != 6) {
					throw std::runtime_error("PNG Error: RGB tRNS must contain exactly one color key.");
				}
			} else {
				throw std::runtime_error("PNG Error: tRNS is not permitted for RGBA images.");
			}
			saw_trns = true;
		} else if (chunk_type == IDAT_TYPE) {
			if (idat_sequence_ended) {
				throw std::runtime_error("PNG Error: IDAT chunks must be consecutive.");
			}
			if (ihdr.color_type == INDEXED_PLTE && !saw_plte) {
				throw std::runtime_error("PNG Error: Indexed image is missing PLTE before IDAT.");
			}
			saw_idat = true;
		} else if (chunk_type == IEND_TYPE) {
			if (data_length != 0) {
				throw std::runtime_error("PNG Error: IEND chunk must have zero length.");
			}
			if (!saw_idat) {
				throw std::runtime_error("PNG Error: IEND encountered before IDAT.");
			}
			return chunk_end;
		} else if (saw_idat) {
			idat_sequence_ended = true;
		}

		chunk_start = chunk_end;
	}

	if (!saw_idat) {
		throw std::runtime_error("PNG Error: No IDAT chunk found.");
	}
	throw std::runtime_error("PNG Error: Missing IEND chunk.");
}

// ============================================================================
// Internal: Convert truecolor image to indexed palette
// ============================================================================

// Owns a LodePNG color mode (and so its palette allocation).
class OwnedColorMode {
public:
	OwnedColorMode() { lodepng_color_mode_init(&mode_); }
	~OwnedColorMode() { lodepng_color_mode_cleanup(&mode_); }
	OwnedColorMode(const OwnedColorMode&) = delete;
	OwnedColorMode& operator=(const OwnedColorMode&) = delete;

	[[nodiscard]] LodePNGColorMode& get() { return mode_; }

private:
	LodePNGColorMode mode_;
};

// Map a natively decoded 8-bit RGB or RGBA image to 8-bit palette indices in
// one pass, numbering colors (alpha included; an RGB color key reads as alpha 0,
// as LodePNG's RGBA conversion gives) in order of first appearance. Stops at
// the first color past 256 and returns false: such an image stays truecolor.
// On success the caller encodes the indices, so a safety resize can run on
// them before the only encode.
[[nodiscard]] bool convertToPalette(
	ByteBuffer& indexed_image,
	LodePNGColorMode& palette_mode,
	std::span<const Byte> image,
	unsigned width,
	unsigned height,
	const LodePNGColorMode& pixel_mode) {

	constexpr unsigned PALETTE_BIT_DEPTH = 8;
	constexpr Byte
		ALPHA_OPAQUE      = 255,
		ALPHA_TRANSPARENT = 0;
	constexpr std::size_t RGB_COMPONENTS = 3;

	const bool has_alpha = pixel_mode.colortype == LCT_RGBA;
	const std::size_t channels = has_alpha ? RGBA_COMPONENTS : RGB_COMPONENTS;
	const bool has_color_key = !has_alpha && pixel_mode.key_defined != 0;

	const std::size_t pixel_count = checkedMultiply(
		static_cast<std::size_t>(width),
		static_cast<std::size_t>(height),
		"Image Error: Indexed image dimensions overflow.");
	const std::size_t image_span = checkedMultiply(
		pixel_count,
		channels,
		"Image Error: Indexed image byte span overflow.");
	if (image.size() < image_span) {
		throw std::runtime_error("Image Error: Decoded image buffer is truncated.");
	}

	PaletteIndexTable color_to_index;
	std::array<Byte, MAX_PALETTE_ENTRIES * RGBA_COMPONENTS> palette{};
	std::size_t palette_size = 0;

	indexed_image = ByteBuffer(pixel_count);
	Byte* const dst = indexed_image.data();

	const std::size_t row_width = static_cast<std::size_t>(width);
	const std::size_t row_bytes = row_width * channels;
	std::uint32_t previous_key = 0;
	Byte previous_index = 0;
	bool have_previous_key = false;

	auto convertRow = [&]<bool HasAlpha, bool HasColorKey>(
		const Byte* row,
		std::size_t row_start) -> bool {
		const Byte* pixel = row;
		for (std::size_t x = 0; x < row_width; ++x, pixel += channels) {
			const std::size_t i = row_start + x;
			std::uint32_t key = 0;
			Byte alpha = ALPHA_OPAQUE;
			if constexpr (HasAlpha) {
				std::memcpy(&key, pixel, RGBA_COMPONENTS);
				alpha = pixel[3];
			} else {
				if constexpr (HasColorKey) {
					if (pixel[0] == pixel_mode.key_r && pixel[1] == pixel_mode.key_g
						&& pixel[2] == pixel_mode.key_b) {
						alpha = ALPHA_TRANSPARENT;
					}
				}
				key = packRgbaKey(pixel[0], pixel[1], pixel[2], alpha);
			}

			// Runs of one color are common in images with few colors.
			if (!have_previous_key || key != previous_key) {
				const std::size_t before = palette_size;
				const auto index = color_to_index.findOrInsert(key, palette_size);
				if (!index) {
					return false;
				}
				if (palette_size != before) {
					const std::size_t palette_offset = before * RGBA_COMPONENTS;
					palette[palette_offset]     = pixel[0];
					palette[palette_offset + 1] = pixel[1];
					palette[palette_offset + 2] = pixel[2];
					palette[palette_offset + 3] = alpha;
				}
				previous_key = key;
				previous_index = *index;
				have_previous_key = true;
			}
			dst[i] = previous_index;
		}
		return true;
	};

	const Byte* prev_row = nullptr;
	for (std::size_t y = 0; y < height; ++y) {
		const std::size_t row_start = y * row_width;
		const Byte* const row = image.data() + y * row_bytes;

		// Reuse already-computed palette indices when a scanline repeats the
		// previous one verbatim (common in screenshots, logos, diagrams, and
		// flat-color illustrations).
		if (prev_row != nullptr && std::memcmp(row, prev_row, row_bytes) == 0) {
			std::memcpy(dst + row_start, dst + (row_start - row_width), row_width);
			prev_row = row;
			continue;
		}

		const bool ok = has_alpha ? convertRow.template operator()<true, false>(row, row_start)
			: has_color_key ? convertRow.template operator()<false, true>(row, row_start)
			: convertRow.template operator()<false, false>(row, row_start);
		if (!ok) {
			indexed_image.reset();
			return false;
		}
		prev_row = row;
	}

	palette_mode.colortype = LCT_PALETTE;
	palette_mode.bitdepth  = PALETTE_BIT_DEPTH;
	copyPalette(palette.data(), palette_size, palette_mode);
	return true;
}

// ============================================================================
// Internal: Strip non-essential chunks, keeping only IHDR, PLTE, tRNS, IDAT, IEND
// ============================================================================

// Compacts a PNG chunk stream that has already passed validatePngChunkStream(),
// keeping only IHDR, PLTE (for indexed images), tRNS, IDAT, and IEND.
// Normalizes any RGB tRNS chunk by zeroing its three unused upper bytes so
// third-party decoders that do not mask them still match the 8-bit key.
void stripAndCopyChunks(vBytes& image_file_vec, const PngIhdr& ihdr) {
	constexpr std::size_t PNG_SIGNATURE_SIZE = 8;
	constexpr std::size_t CHUNK_OVERHEAD = 12;

	std::size_t write_pos = PNG_SIGNATURE_SIZE;
	for (std::size_t read_pos = PNG_SIGNATURE_SIZE; read_pos < image_file_vec.size();) {
		const std::size_t data_length = readBe32(image_file_vec, read_pos);
		const std::size_t chunk_size = CHUNK_OVERHEAD + data_length;
		const std::uint32_t type = readBe32(image_file_vec, read_pos + 4);
		if (type == pngChunkType('I', 'H', 'D', 'R') || type == pngChunkType('I', 'D', 'A', 'T')
			|| type == pngChunkType('I', 'E', 'N', 'D') || type == pngChunkType('t', 'R', 'N', 'S')
			|| (ihdr.color_type == INDEXED_PLTE && type == pngChunkType('P', 'L', 'T', 'E'))) {
			if (write_pos != read_pos) {
				std::memmove(image_file_vec.data() + write_pos, image_file_vec.data() + read_pos, chunk_size);
			}
			if (type == pngChunkType('t', 'R', 'N', 'S') && ihdr.color_type == TRUECOLOR_RGB && data_length == 6) {
				Byte* const data = image_file_vec.data() + write_pos + 8;
				if (data[0] != 0 || data[2] != 0 || data[4] != 0) {
					data[0] = 0;
					data[2] = 0;
					data[4] = 0;
					const std::uint32_t crc = crc32Update(
						0, std::span<const Byte>(image_file_vec).subspan(write_pos + 4, 4 + data_length));
					writeBe32(image_file_vec, write_pos + 8 + data_length, crc);
				}
			}
			write_pos += chunk_size;
		}
		read_pos += chunk_size;
	}
	image_file_vec.resize(write_pos);
}

[[nodiscard]] bool pngRangeHasProblemCharacter(std::span<const Byte> png_data, std::size_t start, std::size_t end) {
	const auto bytes = png_data.subspan(start, end - start);
	return std::ranges::any_of(bytes, isLinuxProblemMetacharacter);
}

[[nodiscard]] bool ihdrHasLinuxProblemCharacter(std::span<const Byte> png_data) {
	if (png_data.size() < IHDR_CRC_END) {
		throw std::runtime_error("PNG Error: IHDR chunk is truncated after optimization.");
	}

	return pngRangeHasProblemCharacter(png_data, IHDR_WIDTH_START, IHDR_HEIGHT_END)
		|| pngRangeHasProblemCharacter(png_data, IHDR_CRC_START, IHDR_CRC_END);
}

[[nodiscard]] bool be32IsLinuxSafe(std::uint32_t value) {
	std::array<Byte, 4> bytes;
	writeBe32(bytes, 0, value);
	return std::ranges::none_of(bytes, isLinuxProblemMetacharacter);
}

[[nodiscard]] bool candidateIhdrCrcIsLinuxSafe(unsigned width, unsigned height, Byte bit_depth, Byte color_type) {
	// Compression, filter and interlace are 0, as LodePNG writes them.
	std::array<Byte, 17> ihdr{'I', 'H', 'D', 'R'};
	writeBe32(ihdr, 4, width);
	writeBe32(ihdr, 8, height);
	ihdr[12] = bit_depth;
	ihdr[13] = color_type;
	return be32IsLinuxSafe(crc32Update(0, ihdr));
}

[[nodiscard]] bool candidateIhdrIsLinuxSafe(unsigned width, unsigned height, Byte bit_depth, Byte color_type) {
	return be32IsLinuxSafe(width)
		&& be32IsLinuxSafe(height)
		&& candidateIhdrCrcIsLinuxSafe(width, height, bit_depth, color_type);
}

[[nodiscard]] std::optional<std::pair<unsigned, unsigned>> findLinuxSafeResizeTarget(const PngIhdr& current) {
	const unsigned width = static_cast<unsigned>(current.width);
	const unsigned height = static_cast<unsigned>(current.height);
	// Try re-encoding without resampling before searching smaller dimensions.
	if (candidateIhdrIsLinuxSafe(width, height, current.bit_depth, current.color_type)) {
		return std::pair{width, height};
	}
	const unsigned max_width_delta = std::min<unsigned>(MAX_RESIZE_DELTA, width - MIN_IMAGE_DIMENSION);
	const unsigned max_height_delta = std::min<unsigned>(MAX_RESIZE_DELTA, height - MIN_IMAGE_DIMENSION);

	// Pre-filter each axis independently so double-band cases (e.g. 2815x2815,
	// where 0x0A in the high byte disqualifies 256 consecutive values per axis)
	// jump straight to the first total_delta that can reach safe dimensions on
	// both axes instead of checking O(MAX_RESIZE_DELTA^2) impossible pairs.
	std::array<bool, MAX_RESIZE_DELTA + 1> safe_width_delta{};
	std::array<bool, MAX_RESIZE_DELTA + 1> safe_height_delta{};
	std::optional<unsigned> min_safe_width_delta;
	std::optional<unsigned> min_safe_height_delta;

	for (unsigned d = 0; d <= max_width_delta; ++d) {
		if (be32IsLinuxSafe(width - d)) {
			safe_width_delta[d] = true;
			if (!min_safe_width_delta) {
				min_safe_width_delta = d;
			}
		}
	}
	if (!min_safe_width_delta) {
		return std::nullopt;
	}

	for (unsigned d = 0; d <= max_height_delta; ++d) {
		if (be32IsLinuxSafe(height - d)) {
			safe_height_delta[d] = true;
			if (!min_safe_height_delta) {
				min_safe_height_delta = d;
			}
		}
	}
	if (!min_safe_height_delta) {
		return std::nullopt;
	}

	// Search by the total number of removed rows/columns, so the first result
	// changes the dimensions as little as possible.
	// For a given total, prefer the candidate that best preserves the original
	// aspect ratio. A zero delta on either axis is intentional: an image already
	// at the 68-pixel minimum on one axis can still be made safe by reducing
	// only the other axis.
	for (unsigned total_delta = std::max(1U, *min_safe_width_delta + *min_safe_height_delta);
		total_delta <= max_width_delta + max_height_delta;
		++total_delta) {

		std::optional<std::pair<unsigned, unsigned>> best;
		std::uint64_t best_aspect_distortion = std::numeric_limits<std::uint64_t>::max();
		const unsigned first_width_delta = std::max(
			*min_safe_width_delta,
			total_delta > max_height_delta ? total_delta - max_height_delta : 0U);
		const unsigned last_width_delta = std::min(total_delta - *min_safe_height_delta, max_width_delta);

		for (unsigned width_delta = first_width_delta;
			width_delta <= last_width_delta;
			++width_delta) {

			const unsigned height_delta = total_delta - width_delta;
			if (!safe_width_delta[width_delta] || !safe_height_delta[height_delta]) {
				continue;
			}
			const unsigned candidate_width = width - width_delta;
			const unsigned candidate_height = height - height_delta;
			if (!candidateIhdrCrcIsLinuxSafe(
				candidate_width, candidate_height, current.bit_depth, current.color_type)) {
				continue;
			}

			const std::uint64_t width_scale = static_cast<std::uint64_t>(width_delta) * height;
			const std::uint64_t height_scale = static_cast<std::uint64_t>(height_delta) * width;
			const std::uint64_t aspect_distortion = width_scale > height_scale
				? width_scale - height_scale
				: height_scale - width_scale;
			if (!best || aspect_distortion < best_aspect_distortion) {
				best = std::make_pair(candidate_width, candidate_height);
				best_aspect_distortion = aspect_distortion;
			}
		}

		if (best) {
			return best;
		}
	}

	return std::nullopt;
}

// Dimensions whose IHDR (width/height and CRC) avoids every problem byte.
[[nodiscard]] std::pair<unsigned, unsigned> linuxSafeResizeTarget(PngIhdr current, bool has_rgb_color_key) {
	if (current.color_type == TRUECOLOR_RGB && has_rgb_color_key) {
		// Resizing a color key produces RGBA. Predict its CRC using that output
		// format; the RGB CRC could select dimensions unsafe for the actual PNG.
		current.color_type = TRUECOLOR_RGBA;
	}
	const auto target = findLinuxSafeResizeTarget(current);
	if (!target) {
		throw std::runtime_error(
			"Image Error: Could not eliminate problem characters from IHDR "
			"within the resize iteration limit.");
	}
	return *target;
}

// Sanity-check that the encoder produced the IHDR we predicted.
void requireLinuxSafeIhdr(std::span<const Byte> png_data) {
	if (ihdrHasLinuxProblemCharacter(png_data)) {
		throw std::runtime_error(
			"Image Error: Post-resize IHDR still contains problem characters. "
			"Encoder produced an unexpected IHDR layout.");
	}
}

// Native indexed decoding does not check pixels against the palette, so an
// image could reference entries that do not exist. Reject it here rather than
// carrying an invalid PNG into the output.
void validatePaletteIndices(std::span<const Byte> packed, unsigned width, unsigned height, const LodePNGColorMode& color) {
	if ((std::size_t{1} << color.bitdepth) <= color.palettesize) {
		return; // every representable index has a palette entry
	}
	const std::size_t pixel_count = image_processing_internal::checkedPaletteIndexCount(
		packed, width, height, color.bitdepth);

	const unsigned per_byte = 8 / color.bitdepth;
	const std::size_t full_bytes = pixel_count / per_byte;
	unsigned highest = 0;
	for (unsigned slot = 0; slot < per_byte; ++slot) {
		const unsigned shift = 8 - color.bitdepth * (slot + 1);
		const auto mask = static_cast<Byte>(((1u << color.bitdepth) - 1) << shift);
		Byte slot_highest = 0; // max of masked bytes, which vectorizes
		for (const Byte packed_byte : packed.first(full_bytes)) {
			slot_highest = std::max(slot_highest, static_cast<Byte>(packed_byte & mask));
		}
		if (slot < pixel_count % per_byte) {
			slot_highest = std::max(slot_highest, static_cast<Byte>(packed[full_bytes] & mask));
		}
		highest = std::max<unsigned>(highest, slot_highest >> shift);
	}
	if (highest >= color.palettesize) {
		throw std::runtime_error(
			"Image File Error: Indexed PNG references a palette entry that does not exist.");
	}
}

// validateInputPngForDecode has already enforced [MIN_IMAGE_DIMENSION, MAX_PLTE_DIMENSION]
// and accepted only indexed, RGB and RGBA color types. Only images that stay
// truecolor after the palette-conversion attempt have the tighter 900x900 cap.
[[nodiscard]] bool fitsWithoutPaletteConversion(const PngIhdr& ihdr) {
	return ihdr.color_type == INDEXED_PLTE
		|| (ihdr.width <= MAX_RGB_DIMENSION && ihdr.height <= MAX_RGB_DIMENSION);
}

void validateTruecolorDimensionLimit(const PngIhdr& ihdr) {
	if (fitsWithoutPaletteConversion(ihdr)) {
		return;
	}

	throw std::runtime_error(
		"Image File Error: Dimensions of cover image are not within the supported range.\n\n"
		"Supported ranges:\n"
		" - PNG-32/24 Truecolor: [68 x 68] to [900 x 900]\n"
		" - PNG-8 Indexed-Color: [68 x 68] to [4096 x 4096]\n"
		"Incompatible image. Aborting.");
}

} // anonymous namespace

// ============================================================================
// Public: Optimize image for polyglot embedding
// ============================================================================

std::string trailingDataNote(std::size_t removed_bytes) {
	std::string count = std::to_string(removed_bytes);
	for (std::size_t pos = count.size(); pos > 3;) {
		pos -= 3;
		count.insert(pos, 1, ',');
	}
	return concatText("\nNote: Removed ", count, removed_bytes == 1 ? " byte" : " bytes",
		" of trailing data from the cover image.\n");
}

std::size_t optimizeImage(vBytes& image_file_vec, CoverWarnings* warnings) {
	const PngIhdr input_ihdr = readPngIhdr(image_file_vec);
	validateInputPngForDecode(input_ihdr);
	CoverWarnings detected;
	const std::size_t png_size = validatePngChunkStream(image_file_vec, input_ihdr, detected);
	if (warnings) *warnings = detected;
	const std::size_t trailing_bytes = image_file_vec.size() - png_size;
	image_file_vec.resize(png_size);

	image_processing_internal::ScopedLodePngState state;
	image_processing_internal::useSystemZlib(state);
	// The cover's own encoding is kept only when its IHDR is already shell-safe
	// and it fits as it is. Any other cover is re-encoded or refused.
	const bool ihdr_is_safe = !ihdrHasLinuxProblemCharacter(image_file_vec);
	if (!ihdr_is_safe || !fitsWithoutPaletteConversion(input_ihdr)) {
		image_processing_internal::useFastInflate(state);
	}
	// Pixels are decoded in the cover's own format: indexed images are validated
	// as packed indices, and truecolor is counted for palette conversion.
	// validatePngChunkStream() already verified every chunk CRC on this
	// unchanged buffer, so skip LodePNG's duplicate CRC pass here.
	state.decoder.ignore_crc = 1;

	// Use LodePNG's C decode entry point directly so the raw pixel buffer is
	// owned via unique_ptr/free without an extra full-image copy.
	unsigned char* raw_image = nullptr;
	unsigned width = 0;
	unsigned height = 0;
	const unsigned error = lodepng_decode(
		&raw_image, &width, &height, &state, image_file_vec.data(), image_file_vec.size());
	PngBufferPtr decoded_owner(raw_image);
	throwLodepngError("LodePNG decode error", error, true);
	const std::size_t decoded_size = lodepng_get_raw_size(width, height, &state.info_png.color);
	const std::span<const Byte> decoded_pixels(decoded_owner.get(), decoded_size);

	// Each path below checks the final color class's size limit before any
	// safety resize. That resize only shrinks, never below the minimum, and
	// keeps the truecolor or indexed class, so it can neither rescue an
	// oversized cover (a 901-pixel truecolor image whose header happens to need
	// a resize would otherwise be accepted, while one that needs none is
	// refused) nor make a valid one invalid; and a truecolor cover too big to
	// accept is not resampled first.
	//
	// Problem metacharacters can appear in IHDR width/height bytes or the IHDR
	// CRC and break the Linux extraction script. Safe dimensions are computed
	// analytically over a 17-byte scratch buffer, and the pixels decoded above
	// are resized at most once, so no path decodes or encodes the PNG twice.
	// Checked ranges: width+height at 0x10..0x17 and CRC at 0x1D..0x20.
	if (input_ihdr.color_type != INDEXED_PLTE) {
		ByteBuffer indexed_image;
		OwnedColorMode palette_mode;
		if (convertToPalette(indexed_image, palette_mode.get(), decoded_pixels, width, height, state.info_png.color)) {
			decoded_owner.reset();

			// LodePNG writes zero compression, filter and interlace fields, so
			// the output IHDR is known before encoding. Dimensions are already
			// validated within the indexed [68, 4096] range.
			const PngIhdr palette_ihdr{
				.width = width, .height = height, .bit_depth = 8, .color_type = INDEXED_PLTE };
			const auto [new_width, new_height] = linuxSafeResizeTarget(palette_ihdr, false);
			resizeDecodedImage(image_file_vec, indexed_image, width, height,
				palette_mode.get(), new_width, new_height,
				makeReleaseHook(indexed_image));
			requireLinuxSafeIhdr(image_file_vec);
			return trailing_bytes;
		}
	} else {
		validatePaletteIndices(decoded_pixels, width, height, state.info_png.color);
	}

	validateTruecolorDimensionLimit(input_ihdr);

	// Keep the cover's own encoding when its IHDR is already shell-safe. Its
	// IHDR may carry an interlace flag, so check the actual header bytes rather
	// than a predicted one; stripAndCopyChunks preserves IHDR verbatim and only
	// needs to run on the path that keeps the original encoding.
	if (ihdr_is_safe) {
		decoded_owner.reset();
		stripAndCopyChunks(image_file_vec, input_ihdr);
		return trailing_bytes;
	}

	const bool has_rgb_color_key =
		input_ihdr.color_type == TRUECOLOR_RGB && state.info_png.color.key_defined != 0;
	const auto [new_width, new_height] = linuxSafeResizeTarget(input_ihdr, has_rgb_color_key);
	resizeDecodedImage(image_file_vec, decoded_pixels, width, height,
		state.info_png.color, new_width, new_height,
		makeReleaseHook(decoded_owner));
	requireLinuxSafeIhdr(image_file_vec);
	return trailing_bytes;
}

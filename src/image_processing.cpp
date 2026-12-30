#include "image_processing_internal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

using namespace image_processing_internal;

namespace {

template <typename Owner>
[[nodiscard]] PixelReleaseHook makeReleaseHook(Owner& owner) noexcept {
	return {&owner, [](void* ptr) noexcept { static_cast<Owner*>(ptr)->reset(); }};
}

[[nodiscard]] constexpr std::uint32_t pngChunkType(char a, char b, char c, char d) noexcept {
	return (static_cast<std::uint32_t>(static_cast<Byte>(a)) << 24)
		| (static_cast<std::uint32_t>(static_cast<Byte>(b)) << 16)
		| (static_cast<std::uint32_t>(static_cast<Byte>(c)) << 8)
		| static_cast<std::uint32_t>(static_cast<Byte>(d));
}

[[nodiscard]] constexpr std::uint32_t packRgbaKey(Byte r, Byte g, Byte b, Byte a) noexcept {
	return (static_cast<std::uint32_t>(r) << 24) | (static_cast<std::uint32_t>(g) << 16)
		| (static_cast<std::uint32_t>(b) << 8) | static_cast<std::uint32_t>(a);
}

constexpr std::uint32_t
	IHDR_TYPE = pngChunkType('I', 'H', 'D', 'R'),
	PLTE_TYPE = pngChunkType('P', 'L', 'T', 'E'),
	TRNS_TYPE = pngChunkType('t', 'R', 'N', 'S'),
	IDAT_TYPE = pngChunkType('I', 'D', 'A', 'T'),
	IEND_TYPE = pngChunkType('I', 'E', 'N', 'D');

constexpr std::size_t
	PNG_SIGNATURE_SIZE = 8,
	CHUNK_OVERHEAD     = 12,
	IHDR_WIDTH_START   = 0x10,
	IHDR_HEIGHT_END    = 0x18,
	IHDR_CRC_START     = 0x1D,
	IHDR_CRC_END       = 0x21;

constexpr uint16_t
	MAX_PLTE_DIMENSION = 4096,
	MAX_RGB_DIMENSION  = 900,
	MAX_RESIZE_DELTA   = 260;

struct PngIhdr {
	std::size_t width, height;
	Byte bit_depth, color_type;
};

class PaletteIndexTable {
	static constexpr std::size_t TABLE_SIZE = 512, TABLE_MASK = TABLE_SIZE - 1;
	static_assert(TABLE_SIZE > MAX_PALETTE_ENTRIES && (TABLE_SIZE & TABLE_MASK) == 0);

	std::array<std::uint32_t, TABLE_SIZE> keys_{};
	std::array<Byte, TABLE_SIZE> values_{};
	std::array<bool, TABLE_SIZE> occupied_{};
	std::uint32_t hash_salt_ = 0, hash_mul_ = 1;

	[[nodiscard]] std::size_t hash(std::uint32_t key) const noexcept {
		key = (key ^ hash_salt_) * hash_mul_;
		key = (key ^ (key >> 16)) * 0x7feb352dU;
		key = (key ^ (key >> 15)) * 0x846ca68bU;
		return static_cast<std::size_t>(key ^ (key >> 16)) & TABLE_MASK;
	}

public:
	PaletteIndexTable() {
		const std::uint64_t seed = randomUint64();
		hash_salt_ = static_cast<std::uint32_t>(seed);
		hash_mul_ = static_cast<std::uint32_t>(seed >> 32) | 1U;
	}

	[[nodiscard]] std::optional<Byte> findOrInsert(std::uint32_t key, std::size_t& count) noexcept {
		for (std::size_t slot = hash(key);; slot = (slot + 1) & TABLE_MASK) {
			if (!occupied_[slot]) {
				if (count == MAX_PALETTE_ENTRIES) return std::nullopt;
				occupied_[slot] = true;
				keys_[slot] = key;
				values_[slot] = static_cast<Byte>(count++);
				return values_[slot];
			}
			if (keys_[slot] == key) return values_[slot];
		}
	}
};

[[nodiscard]] PngIhdr readPngIhdr(std::span<const Byte> png) {
	constexpr auto PNG_SIG = std::to_array<Byte>({0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A});
	if (png.size() < 33) fail("PNG Error: File too small to contain a valid IHDR chunk.");
	if (!std::ranges::equal(PNG_SIG, png.first(8))) fail("PNG Error: Invalid signature.");
	if (readBe32(png, 12) != IHDR_TYPE) fail("PNG Error: First chunk is not IHDR.");
	if (readBe32(png, 8) != 13) fail("PNG Error: IHDR chunk length is invalid.");
	return {readBe32(png, 16), readBe32(png, 20), png[24], png[25]};
}

void validateInputPngForDecode(const PngIhdr& ihdr) {
	if (ihdr.color_type != INDEXED_PLTE && ihdr.color_type != TRUECOLOR_RGB && ihdr.color_type != TRUECOLOR_RGBA) {
		fail("Image File Error: Unsupported PNG color type.");
	}
	const bool ok_depth = ihdr.color_type == INDEXED_PLTE
		? (ihdr.bit_depth == 1 || ihdr.bit_depth == 2 || ihdr.bit_depth == 4 || ihdr.bit_depth == 8)
		: (ihdr.bit_depth == 8);
	if (!ok_depth) fail("Image File Error: Unsupported PNG bit depth.");
	if (ihdr.width < MIN_IMAGE_DIMENSION || ihdr.height < MIN_IMAGE_DIMENSION) {
		fail("Image File Error: Cover image dimensions are too small.");
	}
	if (ihdr.width > MAX_PLTE_DIMENSION || ihdr.height > MAX_PLTE_DIMENSION) {
		fail("Image File Error: Cover image dimensions exceed the supported limit.");
	}
}

[[nodiscard]] bool needsOrientationTransform(std::span<const Byte> exif) {
	if (exif.size() < 8) return false;
	const bool little = exif[0] == 'I' && exif[1] == 'I';
	if (!little && !(exif[0] == 'M' && exif[1] == 'M')) return false;
	const auto word = [&](std::size_t off) {
		const auto v = readLe16(exif, off);
		return little ? v : std::byteswap(v);
	};
	const auto dword = [&](std::size_t off) { return little ? readLe32(exif, off) : readBe32(exif, off); };
	if (word(2) != 42) return false;
	const std::size_t dir = dword(4);
	if (dir < 8 || dir > exif.size() - 2) return false;
	const std::size_t entries = word(dir);
	for (std::size_t i = 0, pos = dir + 2; i < entries && exif.size() - pos >= 12; ++i, pos += 12) {
		if (word(pos) == 0x0112 && word(pos + 2) == 3 && dword(pos + 4) == 1) {
			const auto orient = word(pos + 8);
			return orient >= 2 && orient <= 8;
		}
	}
	return false;
}

[[nodiscard]] std::size_t validatePngChunkStream(
	std::span<const Byte> png, const PngIhdr& ihdr, CoverWarnings& warnings) {
	bool saw_plte = false, saw_trns = false, saw_idat = false, idat_ended = false;
	std::size_t plte_entries = 0;

	for (std::size_t cs = PNG_SIGNATURE_SIZE; cs < png.size();) {
		if (CHUNK_OVERHEAD > png.size() - cs) fail("PNG Error: Truncated chunk header.");
		const std::size_t len = readBe32(png, cs);
		if (len > png.size() - cs - CHUNK_OVERHEAD) {
			failText("PNG Error: Chunk at offset 0x", toHex(cs, 1, true), " exceeds file size.");
		}
		const std::size_t ns = cs + 4, ds = cs + 8, de = ds + len, ce = de + 4;
		const auto cname = png.subspan(ns, 4);
		if (!std::ranges::all_of(cname, [](Byte b) static noexcept {
				return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z');
			})) {
			failText("PNG Error: Invalid chunk type at offset 0x", toHex(cs, 1, true), ".");
		}
		if (crc32Update(0, png.subspan(ns, 4 + len)) != readBe32(png, de)) {
			failText("PNG Error: CRC mismatch for ",
				std::string_view(reinterpret_cast<const char*>(cname.data()), 4), " chunk.");
		}

		const std::uint32_t type = readBe32(png, ns);
		if (type == pngChunkType('a', 'c', 'T', 'L')) warnings.animation = true;
		else if (type == pngChunkType('e', 'X', 'I', 'f')) warnings.orientation |= needsOrientationTransform(png.subspan(ds, len));

		if (type == IHDR_TYPE) {
			if (cs != PNG_SIGNATURE_SIZE || len != 13) fail("PNG Error: IHDR must be the first and only IHDR chunk.");
		} else if (type == PLTE_TYPE) {
			const std::size_t max_e = ihdr.color_type == INDEXED_PLTE
				? std::min(MAX_PALETTE_ENTRIES, std::size_t{1} << ihdr.bit_depth) : MAX_PALETTE_ENTRIES;
			if (saw_plte) fail("PNG Error: Duplicate PLTE chunk.");
			if (saw_idat || saw_trns) fail("PNG Error: PLTE must precede tRNS and IDAT.");
			if (len == 0 || len % 3 != 0 || len / 3 > max_e) {
				fail("PNG Error: PLTE has an invalid length for the image bit depth.");
			}
			plte_entries = len / 3;
			saw_plte = true;
		} else if (type == TRNS_TYPE) {
			if (saw_trns) fail("PNG Error: Duplicate tRNS chunk.");
			if (saw_idat) fail("PNG Error: tRNS must precede IDAT.");
			if (ihdr.color_type == INDEXED_PLTE) {
				if (!saw_plte) fail("PNG Error: Indexed tRNS must follow PLTE.");
				if (len == 0 || len > plte_entries) fail("PNG Error: Indexed tRNS has an invalid length.");
			} else if (ihdr.color_type == TRUECOLOR_RGB) {
				if (len != 6) fail("PNG Error: RGB tRNS must contain exactly one color key.");
			} else {
				fail("PNG Error: tRNS is not permitted for RGBA images.");
			}
			saw_trns = true;
		} else if (type == IDAT_TYPE) {
			if (idat_ended) fail("PNG Error: IDAT chunks must be consecutive.");
			if (ihdr.color_type == INDEXED_PLTE && !saw_plte) fail("PNG Error: Indexed image is missing PLTE before IDAT.");
			saw_idat = true;
		} else if (type == IEND_TYPE) {
			if (len != 0) fail("PNG Error: IEND chunk must have zero length.");
			if (!saw_idat) fail("PNG Error: IEND encountered before IDAT.");
			return ce;
		} else if (saw_idat) {
			idat_ended = true;
		}
		cs = ce;
	}
	fail(saw_idat ? "PNG Error: Missing IEND chunk." : "PNG Error: No IDAT chunk found.");
}

struct OwnedColorMode {
	LodePNGColorMode mode{};
	OwnedColorMode() noexcept { lodepng_color_mode_init(&mode); }
	~OwnedColorMode() { lodepng_color_mode_cleanup(&mode); }
	OwnedColorMode(const OwnedColorMode&) = delete;
	OwnedColorMode& operator=(const OwnedColorMode&) = delete;
};

[[nodiscard]] bool convertToPalette(
	ByteBuffer& indexed_image, LodePNGColorMode& palette_mode, std::span<const Byte> image,
	unsigned width, unsigned height, const LodePNGColorMode& pixel_mode) {
	const bool has_alpha = pixel_mode.colortype == LCT_RGBA;
	const std::size_t channels = has_alpha ? RGBA_COMPONENTS : 3;
	const bool has_key = !has_alpha && pixel_mode.key_defined != 0;

	const std::size_t pixel_count = checkedMultiply(width, height, "Image Error: Indexed image dimensions overflow.");
	if (image.size() < checkedMultiply(pixel_count, channels, "Image Error: Indexed image byte span overflow.")) {
		fail("Image Error: Decoded image buffer is truncated.");
	}

	PaletteIndexTable table;
	std::array<Byte, MAX_PALETTE_ENTRIES * RGBA_COMPONENTS> palette{};
	std::size_t palette_size = 0;
	indexed_image = ByteBuffer(pixel_count);
	Byte* const dst = indexed_image.data();

	const std::size_t row_w = width, row_bytes = row_w * channels;
	std::uint32_t prev_key = 0;
	Byte prev_idx = 0;
	bool have_prev = false;

	const auto convertRow = [&]<bool HasAlpha, bool HasKey>(const Byte* row, std::size_t row_start) -> bool {
		constexpr std::size_t stride = HasAlpha ? RGBA_COMPONENTS : 3;
		const Byte* px = row;
		for (std::size_t x = 0; x < row_w; ++x, px += stride) {
			std::uint32_t key = 0;
			Byte alpha = 255;
			if constexpr (HasAlpha) {
				std::memcpy(&key, px, RGBA_COMPONENTS);
				alpha = px[3];
			} else {
				if constexpr (HasKey) {
					if (px[0] == pixel_mode.key_r && px[1] == pixel_mode.key_g && px[2] == pixel_mode.key_b) alpha = 0;
				}
				key = packRgbaKey(px[0], px[1], px[2], alpha);
			}
			if (!have_prev || key != prev_key) {
				const std::size_t before = palette_size;
				const auto idx = table.findOrInsert(key, palette_size);
				if (!idx) return false;
				if (palette_size != before) {
					Byte* p = palette.data() + before * RGBA_COMPONENTS;
					p[0] = px[0]; p[1] = px[1]; p[2] = px[2]; p[3] = alpha;
				}
				prev_key = key;
				prev_idx = *idx;
				have_prev = true;
			}
			dst[row_start + x] = prev_idx;
		}
		return true;
	};

	const Byte* prev_row = nullptr;
	for (std::size_t y = 0; y < height; ++y) {
		const std::size_t rs = y * row_w;
		const Byte* const row = image.data() + y * row_bytes;
		if (prev_row && std::memcmp(row, prev_row, row_bytes) == 0) {
			std::memcpy(dst + rs, dst + (rs - row_w), row_w);
		} else {
			const bool ok = has_alpha ? convertRow.template operator()<true, false>(row, rs)
				: has_key ? convertRow.template operator()<false, true>(row, rs)
				: convertRow.template operator()<false, false>(row, rs);
			if (!ok) { indexed_image.reset(); return false; }
		}
		prev_row = row;
	}

	palette_mode.colortype = LCT_PALETTE;
	palette_mode.bitdepth = 8;
	copyPalette(palette.data(), palette_size, palette_mode);
	return true;
}

void stripAndCopyChunks(vBytes& png, const PngIhdr& ihdr) {
	std::size_t wp = PNG_SIGNATURE_SIZE;
	for (std::size_t rp = PNG_SIGNATURE_SIZE; rp < png.size();) {
		const std::size_t len = readBe32(png, rp), csize = CHUNK_OVERHEAD + len;
		const std::uint32_t type = readBe32(png, rp + 4);
		if (type == IHDR_TYPE || type == IDAT_TYPE || type == IEND_TYPE || type == TRNS_TYPE
			|| (ihdr.color_type == INDEXED_PLTE && type == PLTE_TYPE)) {
			if (wp != rp) std::memmove(png.data() + wp, png.data() + rp, csize);
			if (type == TRNS_TYPE && ihdr.color_type == TRUECOLOR_RGB && len == 6) {
				Byte* d = png.data() + wp + 8;
				if (d[0] || d[2] || d[4]) {
					d[0] = d[2] = d[4] = 0;
					writeBe32(png, wp + 8 + len, crc32Update(0, std::span<const Byte>(png).subspan(wp + 4, 4 + len)));
				}
			}
			wp += csize;
		}
		rp += csize;
	}
	png.resize(wp);
}

[[nodiscard]] bool ihdrHasLinuxProblemCharacter(std::span<const Byte> png) {
	if (png.size() < IHDR_CRC_END) fail("PNG Error: IHDR chunk is truncated after optimization.");
	return std::ranges::any_of(png.subspan(IHDR_WIDTH_START, IHDR_HEIGHT_END - IHDR_WIDTH_START), isLinuxProblemMetacharacter)
		|| std::ranges::any_of(png.subspan(IHDR_CRC_START, IHDR_CRC_END - IHDR_CRC_START), isLinuxProblemMetacharacter);
}

[[nodiscard]] bool be32IsLinuxSafe(std::uint32_t value) noexcept {
	for (unsigned shift = 0; shift < 32; shift += 8) {
		if (isLinuxProblemMetacharacter(static_cast<Byte>((value >> shift) & 0xFFu))) return false;
	}
	return true;
}

[[nodiscard]] bool candidateIhdrCrcIsLinuxSafe(unsigned w, unsigned h, Byte depth, Byte color_type) {
	std::array<Byte, 17> ihdr{'I', 'H', 'D', 'R'};
	writeBe32(ihdr, 4, w);
	writeBe32(ihdr, 8, h);
	ihdr[12] = depth;
	ihdr[13] = color_type;
	return be32IsLinuxSafe(crc32Update(0, ihdr));
}

[[nodiscard]] std::pair<unsigned, unsigned> linuxSafeResizeTarget(PngIhdr cur, bool has_rgb_key) {
	if (cur.color_type == TRUECOLOR_RGB && has_rgb_key) cur.color_type = TRUECOLOR_RGBA;
	const auto w = static_cast<unsigned>(cur.width), h = static_cast<unsigned>(cur.height);
	if (be32IsLinuxSafe(w) && be32IsLinuxSafe(h) && candidateIhdrCrcIsLinuxSafe(w, h, cur.bit_depth, cur.color_type)) {
		return {w, h};
	}

	const unsigned max_wd = std::min<unsigned>(MAX_RESIZE_DELTA, w - MIN_IMAGE_DIMENSION);
	const unsigned max_hd = std::min<unsigned>(MAX_RESIZE_DELTA, h - MIN_IMAGE_DIMENSION);
	std::array<bool, MAX_RESIZE_DELTA + 1> safe_w{}, safe_h{};
	const auto scanSafe = [](unsigned dim, unsigned max_d, auto& safe) -> std::optional<unsigned> {
		std::optional<unsigned> first;
		for (unsigned d = 0; d <= max_d; ++d) {
			if (be32IsLinuxSafe(dim - d)) {
				safe[d] = true;
				if (!first) first = d;
			}
		}
		return first;
	};
	const auto min_wd = scanSafe(w, max_wd, safe_w);
	const auto min_hd = scanSafe(h, max_hd, safe_h);
	if (min_wd && min_hd) {
		for (unsigned td = std::max(1U, *min_wd + *min_hd); td <= max_wd + max_hd; ++td) {
			std::optional<std::pair<unsigned, unsigned>> best;
			std::uint64_t best_dist = std::numeric_limits<std::uint64_t>::max();
			const unsigned lo = std::max(*min_wd, td > max_hd ? td - max_hd : 0U);
			const unsigned hi = std::min(td - *min_hd, max_wd);
			for (unsigned wd = lo; wd <= hi; ++wd) {
				const unsigned hd = td - wd;
				if (!safe_w[wd] || !safe_h[hd] || !candidateIhdrCrcIsLinuxSafe(w - wd, h - hd, cur.bit_depth, cur.color_type)) {
					continue;
				}
				const std::uint64_t ws = static_cast<std::uint64_t>(wd) * h;
				const std::uint64_t hs = static_cast<std::uint64_t>(hd) * w;
				const std::uint64_t dist = ws > hs ? ws - hs : hs - ws;
				if (!best || dist < best_dist) { best = {w - wd, h - hd}; best_dist = dist; }
			}
			if (best) return *best;
		}
	}
	fail("Image Error: Could not eliminate problem characters from IHDR within the resize iteration limit.");
}

void requireLinuxSafeIhdr(std::span<const Byte> png) {
	if (ihdrHasLinuxProblemCharacter(png)) {
		fail("Image Error: Post-resize IHDR still contains problem characters. Encoder produced an unexpected IHDR layout.");
	}
}

void validatePaletteIndices(std::span<const Byte> packed, unsigned w, unsigned h, const LodePNGColorMode& color) {
	if ((std::size_t{1} << color.bitdepth) <= color.palettesize) return;
	const std::size_t pixels = checkedPaletteIndexCount(packed, w, h, color.bitdepth);
	const unsigned per_byte = 8 / color.bitdepth;
	const std::size_t full_bytes = pixels / per_byte;
	unsigned highest = 0;
	for (unsigned slot = 0; slot < per_byte; ++slot) {
		const unsigned shift = 8 - color.bitdepth * (slot + 1);
		const auto mask = static_cast<Byte>(((1u << color.bitdepth) - 1) << shift);
		Byte slot_hi = 0;
		for (const Byte b : packed.first(full_bytes)) slot_hi = std::max(slot_hi, static_cast<Byte>(b & mask));
		if (slot < pixels % per_byte) slot_hi = std::max(slot_hi, static_cast<Byte>(packed[full_bytes] & mask));
		highest = std::max<unsigned>(highest, slot_hi >> shift);
	}
	if (highest >= color.palettesize) {
		fail("Image File Error: Indexed PNG references a palette entry that does not exist.");
	}
}

[[nodiscard]] bool fitsWithoutPaletteConversion(const PngIhdr& ihdr) noexcept {
	return ihdr.color_type == INDEXED_PLTE || (ihdr.width <= MAX_RGB_DIMENSION && ihdr.height <= MAX_RGB_DIMENSION);
}

} // anonymous namespace

std::string trailingDataNote(std::size_t removed_bytes) {
	std::string count = std::to_string(removed_bytes);
	for (std::size_t pos = count.size(); pos > 3; pos -= 3) count.insert(pos - 3, 1, ',');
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

	ScopedLodePngState state;
	useSystemZlib(state);
	const bool ihdr_is_safe = !ihdrHasLinuxProblemCharacter(image_file_vec);
	if (!ihdr_is_safe || !fitsWithoutPaletteConversion(input_ihdr)) useFastInflate(state);
	state.decoder.ignore_crc = 1;

	unsigned char* raw = nullptr;
	unsigned width = 0, height = 0;
	const unsigned err = lodepng_decode(&raw, &width, &height, &state, image_file_vec.data(), image_file_vec.size());
	PngBufferPtr decoded_owner(raw);
	throwLodepngError("LodePNG decode error", err, true);
	const std::span<const Byte> decoded(decoded_owner.get(), lodepng_get_raw_size(width, height, &state.info_png.color));

	if (input_ihdr.color_type != INDEXED_PLTE) {
		ByteBuffer indexed;
		OwnedColorMode palette;
		if (convertToPalette(indexed, palette.mode, decoded, width, height, state.info_png.color)) {
			decoded_owner.reset();
			const auto [nw, nh] = linuxSafeResizeTarget({width, height, 8, INDEXED_PLTE}, false);
			resizeDecodedImage(image_file_vec, indexed, width, height, palette.mode, nw, nh, makeReleaseHook(indexed));
			requireLinuxSafeIhdr(image_file_vec);
			return trailing_bytes;
		}
	} else {
		validatePaletteIndices(decoded, width, height, state.info_png.color);
	}

	if (!fitsWithoutPaletteConversion(input_ihdr)) {
		fail("Image File Error: Dimensions of cover image are not within the supported range.\n\n"
			 "Supported ranges:\n"
			 " - PNG-32/24 Truecolor: [68 x 68] to [900 x 900]\n"
			 " - PNG-8 Indexed-Color: [68 x 68] to [4096 x 4096]\n"
			 "Incompatible image. Aborting.");
	}
	if (ihdr_is_safe) {
		decoded_owner.reset();
		stripAndCopyChunks(image_file_vec, input_ihdr);
		return trailing_bytes;
	}

	const bool has_key = input_ihdr.color_type == TRUECOLOR_RGB && state.info_png.color.key_defined != 0;
	const auto [nw, nh] = linuxSafeResizeTarget(input_ihdr, has_key);
	resizeDecodedImage(image_file_vec, decoded, width, height, state.info_png.color, nw, nh, makeReleaseHook(decoded_owner));
	requireLinuxSafeIhdr(image_file_vec);
	return trailing_bytes;
}

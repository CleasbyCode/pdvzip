// LodePNG's zlib hooks: the system zlib that pdvzip already links for archive
// verification, plus libdeflate for compressing truecolor covers and for decoding
// covers whose own stream is never kept. The trimmed LodePNG has no
// deflate/inflate of its own, so every LodePNGState must be configured here.

#include "image_processing_internal.h"
#include "scoped_thread.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

// LodePNG error codes, passed through unchanged to the caller (and to its
// error text).
constexpr unsigned LODEPNG_ALLOC_FAILED = 83;
constexpr unsigned LODEPNG_OVER_MAX_OUTPUT_SIZE = 109;
constexpr unsigned LODEPNG_BAD_HEADER_CHECK = 24;
constexpr unsigned LODEPNG_BAD_METHOD_OR_WINDOW = 25;
constexpr unsigned LODEPNG_PRESET_DICTIONARY = 26;
constexpr unsigned LODEPNG_BAD_ADLER32 = 58;
constexpr unsigned LODEPNG_INFLATE_FAILED = 110;
constexpr unsigned LODEPNG_DEFLATE_FAILED = 111;

// zlib's defaults (level 6). Against LodePNG's built-in deflate this makes
// re-encoded covers smaller in total at about the same speed; level 9 saved
// only a further ~0.2% and was up to four times slower on photographic covers.
// Truecolor covers use libdeflate instead: see TRUECOLOR_DEFLATE_LEVEL.
constexpr int PNG_ZLIB_LEVEL = Z_DEFAULT_COMPRESSION;

// On photographic truecolor covers libdeflate's level 6 is three times faster
// than zlib's and 2-3% smaller. Repetitive indexed-color covers came out up to
// three times larger with it, so those stay with zlib.
constexpr int TRUECOLOR_DEFLATE_LEVEL = 6;

// The LodePNG code for an inflate failure, so the common cases keep the
// messages LodePNG's own decoder gave. zlib's messages for these have not
// changed since zlib 1.0 (and zlib-ng keeps them).
[[nodiscard]] unsigned inflateError(int status, const z_stream& stream) {
	if (status == Z_NEED_DICT) return LODEPNG_PRESET_DICTIONARY;
	if (status == Z_DATA_ERROR && stream.msg) {
		const std::string_view message = stream.msg;
		if (message == "incorrect data check") return LODEPNG_BAD_ADLER32;
		if (message == "incorrect header check") return LODEPNG_BAD_HEADER_CHECK;
		if (message == "unknown compression method" || message == "invalid window size") {
			return LODEPNG_BAD_METHOD_OR_WINDOW;
		}
	}
	return LODEPNG_INFLATE_FAILED;
}

// LodePNG calls this with no existing output and sets max_output_size to the
// size the PNG header implies, so one buffer and one inflate call do the whole
// decode.
//
// Do not swap in libdeflate here, although it is faster: it accepts malformed
// code tables that zlib refuses, and a cover whose header is already safe keeps
// its own IDAT, so the output would carry a stream many viewers cannot open.
// Covers that cannot be kept use inflateWithLibdeflate below.
unsigned inflateWithSystemZlib(
	unsigned char** out,
	std::size_t* outsize,
	const unsigned char* in,
	std::size_t insize,
	const LodePNGDecompressSettings* settings) {

	*out = nullptr;
	*outsize = 0;
	const std::size_t limit = settings->max_output_size;
	// Covers are at most 4 MiB and 4096 x 4096, far below what one zlib call takes.
	if (limit == 0 || limit >= std::numeric_limits<uInt>::max() || insize > std::numeric_limits<uInt>::max()) {
		return LODEPNG_ALLOC_FAILED;
	}
	*out = static_cast<unsigned char*>(std::malloc(limit + 1)); // LodePNG frees it, on failure too.
	if (!*out) return LODEPNG_ALLOC_FAILED;

	z_stream stream{};
	if (inflateInit(&stream) != Z_OK) return LODEPNG_ALLOC_FAILED;
	stream.next_in = const_cast<Bytef*>(in);
	stream.avail_in = static_cast<uInt>(insize);
	stream.next_out = *out;
	stream.avail_out = static_cast<uInt>(limit + 1);
	const int status = inflate(&stream, Z_FINISH);
	*outsize = stream.total_out;
	const unsigned error = *outsize > limit ? LODEPNG_OVER_MAX_OUTPUT_SIZE
		: status != Z_STREAM_END ? inflateError(status, stream)
		// A pdvzip output given as the cover ends up here.
		: stream.avail_in != 0 ? image_processing_internal::PNG_ZLIB_TRAILING_DATA_ERROR
		: 0;
	inflateEnd(&stream);
	return error;
}

// For covers that are re-encoded or refused whatever they decode to, so a stream
// only libdeflate accepts never reaches the output. Up to eight times faster than
// zlib on large covers. Any failure is decoded again by zlib for its error code.
unsigned inflateWithLibdeflate(
	unsigned char** out,
	std::size_t* outsize,
	const unsigned char* in,
	std::size_t insize,
	const LodePNGDecompressSettings* settings) {

	struct DecompressorDeleter {
		void operator()(libdeflate_decompressor* decompressor) const noexcept {
			libdeflate_free_decompressor(decompressor);
		}
	};
	const std::size_t limit = settings->max_output_size;
	const std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> decompressor(
		libdeflate_alloc_decompressor());
	image_processing_internal::PngBufferPtr buffer(
		limit != 0 ? static_cast<unsigned char*>(std::malloc(limit)) : nullptr);
	if (decompressor && buffer) {
		std::size_t actual_in = 0;
		std::size_t actual_out = 0;
		// Trailing data is also left to zlib, which reports it.
		if (libdeflate_zlib_decompress_ex(decompressor.get(), in, insize, buffer.get(), limit,
				&actual_in, &actual_out) == LIBDEFLATE_SUCCESS && actual_in == insize) {
			*out = buffer.release(); // LodePNG frees it.
			*outsize = actual_out;
			return 0;
		}
	}
	buffer.reset();
	return inflateWithSystemZlib(out, outsize, in, insize, settings);
}

// Large images are deflated as independent blocks on several threads, each
// primed with the 32 KiB before it and ending on a byte boundary, so the blocks
// join into one ordinary zlib stream about 0.05% larger. Block boundaries depend
// only on the input size: the output is the same for any number of threads.
constexpr std::size_t PARALLEL_DEFLATE_THRESHOLD = 4 * 1024 * 1024;
constexpr std::size_t DEFLATE_BLOCK_SIZE         = 2 * 1024 * 1024;
constexpr std::size_t DEFLATE_WINDOW_SIZE        = 32 * 1024;

struct DeflatedBlock {
	ByteBuffer data;
	std::size_t size = 0;
	uLong adler = 0;
};

// Raw DEFLATE for input[offset, offset + length). Throws std::bad_alloc.
[[nodiscard]] unsigned deflateBlock(DeflatedBlock& block, std::span<const unsigned char> input,
	std::size_t offset, std::size_t length) {

	z_stream stream{};
	if (deflateInit2(&stream, PNG_ZLIB_LEVEL, Z_DEFLATED, -MAX_WBITS, MAX_MEM_LEVEL - 1, Z_DEFAULT_STRATEGY) != Z_OK) {
		return LODEPNG_ALLOC_FAILED;
	}
	struct StreamEnd {
		z_stream& stream;
		~StreamEnd() { deflateEnd(&stream); }
	} const stream_end{stream};

	if (offset != 0) {
		const std::size_t window = std::min(offset, DEFLATE_WINDOW_SIZE);
		if (deflateSetDictionary(&stream, input.data() + offset - window, static_cast<uInt>(window)) != Z_OK) {
			return LODEPNG_DEFLATE_FAILED;
		}
	}
	// deflateBound() does not count the few bytes a sync flush adds.
	constexpr std::size_t SYNC_FLUSH_ALLOWANCE = 64;
	block.data = ByteBuffer(deflateBound(&stream, static_cast<uLong>(length)) + SYNC_FLUSH_ALLOWANCE);
	stream.next_in = const_cast<Bytef*>(input.data() + offset);
	stream.avail_in = static_cast<uInt>(length);
	stream.next_out = block.data.data();
	stream.avail_out = static_cast<uInt>(block.data.size());

	const bool is_last = offset + length == input.size();
	const int status = deflate(&stream, is_last ? Z_FINISH : Z_SYNC_FLUSH);
	// A flush is complete only if it left output space unused.
	if (status != (is_last ? Z_STREAM_END : Z_OK) || stream.avail_in != 0 || stream.avail_out == 0) {
		return LODEPNG_DEFLATE_FAILED;
	}
	block.size = stream.total_out;
	block.adler = adler32(adler32(0, nullptr, 0), input.data() + offset, static_cast<uInt>(length));
	return 0;
}

[[nodiscard]] unsigned deflateInBlocks(
	unsigned char** out, std::size_t* outsize, std::span<const unsigned char> input) {

	constexpr std::size_t MAX_THREADS = 8;
	constexpr std::array<Byte, 2> ZLIB_HEADER{0x78, 0x9C}; // 32 KiB window, default level
	constexpr std::size_t ADLER_SIZE = 4;

	std::vector<DeflatedBlock> blocks((input.size() + DEFLATE_BLOCK_SIZE - 1) / DEFLATE_BLOCK_SIZE);
	const auto blockLength = [&](std::size_t index) {
		return std::min(DEFLATE_BLOCK_SIZE, input.size() - index * DEFLATE_BLOCK_SIZE);
	};
	std::atomic<std::size_t> next{0};
	std::atomic<unsigned> failure{0};
	const auto work = [&]() noexcept {
		for (std::size_t index; failure == 0 && (index = next.fetch_add(1)) < blocks.size();) {
			try {
				if (const unsigned error = deflateBlock(
						blocks[index], input, index * DEFLATE_BLOCK_SIZE, blockLength(index))) {
					failure = error;
				}
			} catch (const std::bad_alloc&) {
				failure = LODEPNG_ALLOC_FAILED;
			}
		}
	};
	{
		const std::size_t thread_count = std::min<std::size_t>(
			{MAX_THREADS, std::max(1U, std::thread::hardware_concurrency()), blocks.size()});
		std::array<ScopedThread, MAX_THREADS - 1> workers{};
		try {
			for (std::size_t t = 1; t < thread_count; ++t) workers[t - 1] = ScopedThread(work);
		} catch (const std::system_error&) {
			// The threads that did start share the work with this one.
		} catch (const std::bad_alloc&) {
			// Likewise.
		}
		work();
	}
	if (failure != 0) return failure;

	std::size_t total = ZLIB_HEADER.size() + ADLER_SIZE;
	for (const DeflatedBlock& block : blocks) total += block.size;
	*out = static_cast<unsigned char*>(std::malloc(total)); // LodePNG frees it.
	if (!*out) return LODEPNG_ALLOC_FAILED;

	unsigned char* dst = std::ranges::copy(ZLIB_HEADER, *out).out;
	uLong adler = adler32(0, nullptr, 0);
	for (std::size_t index = 0; index < blocks.size(); ++index) {
		std::memcpy(dst, blocks[index].data.data(), blocks[index].size);
		dst += blocks[index].size;
		adler = adler32_combine(adler, blocks[index].adler, static_cast<z_off_t>(blockLength(index)));
	}
	writeBe32(std::span<Byte>(dst, ADLER_SIZE), 0, adler);
	*outsize = total;
	return 0;
}

unsigned deflateWithSystemZlib(
	unsigned char** out,
	std::size_t* outsize,
	const unsigned char* in,
	std::size_t insize,
	const LodePNGCompressSettings*) {

	*out = nullptr;
	*outsize = 0;
	if (insize >= PARALLEL_DEFLATE_THRESHOLD) {
		try {
			return deflateInBlocks(out, outsize, std::span(in, insize));
		} catch (const std::bad_alloc&) {
			return LODEPNG_ALLOC_FAILED;
		}
	}
	uLongf size = compressBound(static_cast<uLong>(insize));
	*out = static_cast<unsigned char*>(std::malloc(size)); // LodePNG frees it, on failure too.
	if (!*out) return LODEPNG_ALLOC_FAILED;
	if (compress2(*out, &size, in, static_cast<uLong>(insize), PNG_ZLIB_LEVEL) != Z_OK) return LODEPNG_DEFLATE_FAILED;
	*outsize = size;
	return 0;
}

unsigned deflateWithLibdeflate(
	unsigned char** out,
	std::size_t* outsize,
	const unsigned char* in,
	std::size_t insize,
	const LodePNGCompressSettings*) {

	*out = nullptr;
	*outsize = 0;

	struct CompressorDeleter {
		void operator()(libdeflate_compressor* compressor) const noexcept {
			libdeflate_free_compressor(compressor);
		}
	};
	const std::unique_ptr<libdeflate_compressor, CompressorDeleter> compressor(
		libdeflate_alloc_compressor(TRUECOLOR_DEFLATE_LEVEL));
	if (!compressor) return LODEPNG_ALLOC_FAILED;

	const std::size_t bound = libdeflate_zlib_compress_bound(compressor.get(), insize);
	auto* buffer = static_cast<unsigned char*>(std::malloc(bound)); // LodePNG frees it.
	if (!buffer) return LODEPNG_ALLOC_FAILED;
	const std::size_t size = libdeflate_zlib_compress(compressor.get(), in, insize, buffer, bound);
	if (size == 0) {
		std::free(buffer);
		return LODEPNG_DEFLATE_FAILED;
	}
	*out = buffer;
	*outsize = size;
	return 0;
}

}  // namespace

namespace image_processing_internal {

void useSystemZlib(LodePNGState& state) {
	state.decoder.zlibsettings.custom_zlib = inflateWithSystemZlib;
	state.encoder.zlibsettings.custom_zlib = deflateWithSystemZlib;
}

void useFastInflate(LodePNGState& state) {
	state.decoder.zlibsettings.custom_zlib = inflateWithLibdeflate;
}

void useTruecolorDeflate(LodePNGState& state) {
	state.encoder.zlibsettings.custom_zlib = deflateWithLibdeflate;
}

}  // namespace image_processing_internal

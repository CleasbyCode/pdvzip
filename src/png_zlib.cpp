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

constexpr unsigned
	LODEPNG_BAD_HEADER_CHECK      = 24,
	LODEPNG_BAD_METHOD_OR_WINDOW  = 25,
	LODEPNG_PRESET_DICTIONARY     = 26,
	LODEPNG_BAD_ADLER32           = 58,
	LODEPNG_ALLOC_FAILED          = 83,
	LODEPNG_OVER_MAX_OUTPUT_SIZE  = 109,
	LODEPNG_INFLATE_FAILED        = 110,
	LODEPNG_DEFLATE_FAILED        = 111;

constexpr int PNG_ZLIB_LEVEL = Z_DEFAULT_COMPRESSION;
constexpr int TRUECOLOR_DEFLATE_LEVEL = 6;
constexpr std::size_t
	PARALLEL_DEFLATE_THRESHOLD = 4 * 1024 * 1024,
	DEFLATE_BLOCK_SIZE         = 2 * 1024 * 1024,
	DEFLATE_WINDOW_SIZE        = 32 * 1024;

[[nodiscard]] unsigned inflateError(int status, const z_stream& stream) noexcept {
	if (status == Z_NEED_DICT) return LODEPNG_PRESET_DICTIONARY;
	if (status == Z_DATA_ERROR && stream.msg) {
		const std::string_view m = stream.msg;
		if (m == "incorrect data check") return LODEPNG_BAD_ADLER32;
		if (m == "incorrect header check") return LODEPNG_BAD_HEADER_CHECK;
		if (m == "unknown compression method" || m == "invalid window size") return LODEPNG_BAD_METHOD_OR_WINDOW;
	}
	return LODEPNG_INFLATE_FAILED;
}

unsigned inflateWithSystemZlib(
	unsigned char** out, std::size_t* outsize,
	const unsigned char* in, std::size_t insize, const LodePNGDecompressSettings* settings) {
	*out = nullptr;
	*outsize = 0;
	const std::size_t limit = settings->max_output_size;
	if (limit == 0 || limit >= std::numeric_limits<uInt>::max() || insize > std::numeric_limits<uInt>::max()) {
		return LODEPNG_ALLOC_FAILED;
	}
	*out = static_cast<unsigned char*>(std::malloc(limit + 1));
	if (!*out) return LODEPNG_ALLOC_FAILED;

	z_stream stream{};
	if (inflateInit(&stream) != Z_OK) return LODEPNG_ALLOC_FAILED;
	stream.next_in = const_cast<Bytef*>(in);
	stream.avail_in = static_cast<uInt>(insize);
	stream.next_out = *out;
	stream.avail_out = static_cast<uInt>(limit + 1);
	const int status = inflate(&stream, Z_FINISH);
	*outsize = stream.total_out;
	const unsigned err = *outsize > limit ? LODEPNG_OVER_MAX_OUTPUT_SIZE
		: status != Z_STREAM_END ? inflateError(status, stream)
		: stream.avail_in != 0 ? image_processing_internal::PNG_ZLIB_TRAILING_DATA_ERROR
		: 0;
	inflateEnd(&stream);
	return err;
}

unsigned inflateWithLibdeflate(
	unsigned char** out, std::size_t* outsize,
	const unsigned char* in, std::size_t insize, const LodePNGDecompressSettings* settings) {
	struct Deleter {
		void operator()(libdeflate_decompressor* d) const noexcept { libdeflate_free_decompressor(d); }
	};
	const std::size_t limit = settings->max_output_size;
	const std::unique_ptr<libdeflate_decompressor, Deleter> dec(libdeflate_alloc_decompressor());
	image_processing_internal::PngBufferPtr buf(limit ? static_cast<unsigned char*>(std::malloc(limit)) : nullptr);
	if (dec && buf) {
		std::size_t actual_in = 0, actual_out = 0;
		if (libdeflate_zlib_decompress_ex(dec.get(), in, insize, buf.get(), limit,
				&actual_in, &actual_out) == LIBDEFLATE_SUCCESS && actual_in == insize) {
			*out = buf.release();
			*outsize = actual_out;
			return 0;
		}
	}
	buf.reset();
	return inflateWithSystemZlib(out, outsize, in, insize, settings);
}

struct DeflatedBlock {
	ByteBuffer data;
	std::size_t size = 0;
	uLong adler = 0;
};

[[nodiscard]] unsigned deflateBlock(
	DeflatedBlock& block, std::span<const unsigned char> input, std::size_t offset, std::size_t length) {
	z_stream stream{};
	if (deflateInit2(&stream, PNG_ZLIB_LEVEL, Z_DEFLATED, -MAX_WBITS, MAX_MEM_LEVEL - 1, Z_DEFAULT_STRATEGY) != Z_OK) {
		return LODEPNG_ALLOC_FAILED;
	}
	struct End { z_stream& s; ~End() { deflateEnd(&s); } } const end{stream};

	if (offset != 0) {
		const std::size_t win = std::min(offset, DEFLATE_WINDOW_SIZE);
		if (deflateSetDictionary(&stream, input.data() + offset - win, static_cast<uInt>(win)) != Z_OK) {
			return LODEPNG_DEFLATE_FAILED;
		}
	}
	block.data = ByteBuffer(deflateBound(&stream, static_cast<uLong>(length)) + 64);
	stream.next_in = const_cast<Bytef*>(input.data() + offset);
	stream.avail_in = static_cast<uInt>(length);
	stream.next_out = block.data.data();
	stream.avail_out = static_cast<uInt>(block.data.size());

	const bool last = offset + length == input.size();
	const int status = deflate(&stream, last ? Z_FINISH : Z_SYNC_FLUSH);
	if (status != (last ? Z_STREAM_END : Z_OK) || stream.avail_in != 0 || stream.avail_out == 0) {
		return LODEPNG_DEFLATE_FAILED;
	}
	block.size = stream.total_out;
	block.adler = adler32(adler32(0, nullptr, 0), input.data() + offset, static_cast<uInt>(length));
	return 0;
}

[[nodiscard]] unsigned deflateInBlocks(
	unsigned char** out, std::size_t* outsize, std::span<const unsigned char> input) {
	constexpr std::size_t MAX_THREADS = 8, ADLER_SIZE = 4;
	constexpr std::array<Byte, 2> ZLIB_HEADER{0x78, 0x9C};

	std::vector<DeflatedBlock> blocks((input.size() + DEFLATE_BLOCK_SIZE - 1) / DEFLATE_BLOCK_SIZE);
	const auto blockLen = [&](std::size_t i) { return std::min(DEFLATE_BLOCK_SIZE, input.size() - i * DEFLATE_BLOCK_SIZE); };
	std::atomic<std::size_t> next{0};
	std::atomic<unsigned> failure{0};
	const auto work = [&]() noexcept {
		for (std::size_t i; failure == 0 && (i = next.fetch_add(1)) < blocks.size();) {
			try {
				if (const unsigned e = deflateBlock(blocks[i], input, i * DEFLATE_BLOCK_SIZE, blockLen(i))) failure = e;
			} catch (const std::bad_alloc&) {
				failure = LODEPNG_ALLOC_FAILED;
			}
		}
	};
	{
		const std::size_t threads = std::min<std::size_t>(
			{MAX_THREADS, std::max(1U, std::thread::hardware_concurrency()), blocks.size()});
		std::array<ScopedThread, MAX_THREADS - 1> workers{};
		try {
			for (std::size_t t = 1; t < threads; ++t) workers[t - 1] = ScopedThread(work);
		} catch (const std::system_error&) {} catch (const std::bad_alloc&) {}
		work();
	}
	if (failure != 0) return failure;

	std::size_t total = ZLIB_HEADER.size() + ADLER_SIZE;
	for (const DeflatedBlock& b : blocks) total += b.size;
	*out = static_cast<unsigned char*>(std::malloc(total));
	if (!*out) return LODEPNG_ALLOC_FAILED;

	unsigned char* dst = std::ranges::copy(ZLIB_HEADER, *out).out;
	uLong adler = adler32(0, nullptr, 0);
	for (std::size_t i = 0; i < blocks.size(); ++i) {
		std::memcpy(dst, blocks[i].data.data(), blocks[i].size);
		dst += blocks[i].size;
		adler = adler32_combine(adler, blocks[i].adler, static_cast<z_off_t>(blockLen(i)));
	}
	writeBe32(std::span<Byte>(dst, ADLER_SIZE), 0, adler);
	*outsize = total;
	return 0;
}

unsigned deflateWithSystemZlib(
	unsigned char** out, std::size_t* outsize,
	const unsigned char* in, std::size_t insize, const LodePNGCompressSettings*) {
	*out = nullptr;
	*outsize = 0;
	if (insize >= PARALLEL_DEFLATE_THRESHOLD) {
		try { return deflateInBlocks(out, outsize, std::span(in, insize)); }
		catch (const std::bad_alloc&) { return LODEPNG_ALLOC_FAILED; }
	}
	uLongf size = compressBound(static_cast<uLong>(insize));
	*out = static_cast<unsigned char*>(std::malloc(size));
	if (!*out) return LODEPNG_ALLOC_FAILED;
	if (compress2(*out, &size, in, static_cast<uLong>(insize), PNG_ZLIB_LEVEL) != Z_OK) return LODEPNG_DEFLATE_FAILED;
	*outsize = size;
	return 0;
}

unsigned deflateWithLibdeflate(
	unsigned char** out, std::size_t* outsize,
	const unsigned char* in, std::size_t insize, const LodePNGCompressSettings*) {
	*out = nullptr;
	*outsize = 0;
	struct Deleter {
		void operator()(libdeflate_compressor* c) const noexcept { libdeflate_free_compressor(c); }
	};
	const std::unique_ptr<libdeflate_compressor, Deleter> comp(libdeflate_alloc_compressor(TRUECOLOR_DEFLATE_LEVEL));
	if (!comp) return LODEPNG_ALLOC_FAILED;
	const std::size_t bound = libdeflate_zlib_compress_bound(comp.get(), insize);
	auto* buf = static_cast<unsigned char*>(std::malloc(bound));
	if (!buf) return LODEPNG_ALLOC_FAILED;
	const std::size_t size = libdeflate_zlib_compress(comp.get(), in, insize, buf, bound);
	if (size == 0) {
		std::free(buf);
		return LODEPNG_DEFLATE_FAILED;
	}
	*out = buf;
	*outsize = size;
	return 0;
}

}  // namespace

namespace image_processing_internal {

void useSystemZlib(LodePNGState& state) {
	state.decoder.zlibsettings.custom_zlib = inflateWithSystemZlib;
	state.encoder.zlibsettings.custom_zlib = deflateWithSystemZlib;
}
void useFastInflate(LodePNGState& state) { state.decoder.zlibsettings.custom_zlib = inflateWithLibdeflate; }
void useTruecolorDeflate(LodePNGState& state) { state.encoder.zlibsettings.custom_zlib = deflateWithLibdeflate; }

}  // namespace image_processing_internal

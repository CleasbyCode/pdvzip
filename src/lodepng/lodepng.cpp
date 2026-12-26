/*
LodePNG version 20261102 (trimmed subset for pdvzip)

Copyright (c) 2005-2026 Lode Vandevenne

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

    1. The origin of this software must not be misrepresented; you must not
    claim that you wrote the original software. If you use this software
    in a product, an acknowledgment in the product documentation would be
    appreciated but is not required.

    2. Altered source versions must be plainly marked as such, and must not be
    misrepresented as being the original software.

    3. This notice may not be removed or altered from any source
    distribution.
*/

/*
Altered/trimmed source version for pdvzip: retains only the PNG chunk/scanline
codec paths required by pdvzip (custom zlib/libdeflate hooks, external CRC-32,
SSE2 scanline unfiltering and min-sum filtering, in-place unfiltering, and
single-IDAT zero-copy). Only the color types and depths pdvzip accepts are left
(8-bit RGB and RGBA, and indexed). Pixels are decoded to and encoded from the
PNG's own format, and the encoder does not interlace.
*/

#include "lodepng.h"

#include <stdlib.h>
#include <string.h>

#if !defined(LODEPNG_FORCE_SCALAR) && (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define LODEPNG_PDVZIP_SSE2 1
#else
#define LODEPNG_PDVZIP_SSE2 0
#endif

namespace {

#define CERROR_BREAK(errorvar, code) { errorvar = code; break; }
#define CERROR_RETURN_ERROR(errorvar, code) { errorvar = code; return code; }
#define CERROR_RETURN(errorvar, code) { errorvar = code; return; }
#define CERROR_TRY_RETURN(call) { unsigned error_ = (call); if(error_) return error_; }

static int lodepng_addofl(size_t a, size_t b, size_t* result) {
  *result = a + b;
  return *result < a;
}

static int lodepng_addofls(size_t a, size_t b) {
  size_t result = a + b;
  return result < a;
}

static int lodepng_mulofl(size_t a, size_t b, size_t* result) {
  *result = a * b;
  return (a != 0 && *result / a != b);
}

typedef struct ucvector {
  unsigned char* data;
  size_t size;
  size_t allocsize;
} ucvector;

static unsigned ucvector_reserve(ucvector* p, size_t size) {
  if(size > p->allocsize) {
    size_t newsize;
    void* data;
    if(lodepng_addofl(size, p->allocsize >> 1u, &newsize)) return 0;
    data = realloc(p->data, newsize);
    if(!data) return 0;
    p->allocsize = newsize;
    p->data = (unsigned char*)data;
  }
  return 1;
}

static unsigned ucvector_resize(ucvector* p, size_t size) {
  if(!ucvector_reserve(p, size)) return 0;
  p->size = size;
  return 1;
}

static unsigned lodepng_read32bitInt(const unsigned char* buffer) {
  return (((unsigned)buffer[0] << 24u) | ((unsigned)buffer[1] << 16u) |
          ((unsigned)buffer[2] << 8u) | (unsigned)buffer[3]);
}

static void lodepng_set32bitInt(unsigned char* buffer, unsigned value) {
  buffer[0] = (unsigned char)((value >> 24) & 0xff);
  buffer[1] = (unsigned char)((value >> 16) & 0xff);
  buffer[2] = (unsigned char)((value >>  8) & 0xff);
  buffer[3] = (unsigned char)((value      ) & 0xff);
}

static unsigned char readBitFromReversedStream(size_t* bitpointer, const unsigned char* bitstream) {
  unsigned char result = (unsigned char)((bitstream[(*bitpointer) >> 3] >> (7 - ((*bitpointer) & 0x7))) & 1);
  ++(*bitpointer);
  return result;
}

static void setBitOfReversedStream(size_t* bitpointer, unsigned char* bitstream, unsigned char bit) {
  if(bit == 0) bitstream[(*bitpointer) >> 3] &= (unsigned char)(~(1u << (7 - ((*bitpointer) & 0x7))));
  else         bitstream[(*bitpointer) >> 3] |= (unsigned char)(1u << (7 - ((*bitpointer) & 0x7)));
  ++(*bitpointer);
}

static unsigned zlib_decompress(unsigned char** out, size_t* outsize,
                                const unsigned char* in, size_t insize,
                                const LodePNGDecompressSettings* settings) {
  if(settings->custom_zlib) {
    return settings->custom_zlib(out, outsize, in, insize, settings);
  }
  return 87;
}

static unsigned zlib_compress(unsigned char** out, size_t* outsize,
                              const unsigned char* in, size_t insize,
                              const LodePNGCompressSettings* settings) {
  if(settings->custom_zlib) {
    return settings->custom_zlib(out, outsize, in, insize, settings);
  }
  return 87;
}

/* ////////////////////////////////////////////////////////////////////////// */
/* / Chunks                                                                 / */
/* ////////////////////////////////////////////////////////////////////////// */

static unsigned lodepng_chunk_length(const unsigned char* chunk) {
  return lodepng_read32bitInt(chunk);
}

static int lodepng_chunk_type_equals(const unsigned char* chunk, const char* type) {
  return chunk[4] == type[0] && chunk[5] == type[1]
      && chunk[6] == type[2] && chunk[7] == type[3];
}

static unsigned char lodepng_chunk_type_name_valid(const unsigned char* chunk) {
  unsigned i;
  for(i = 0; i != 4; ++i) {
    char c = (char)chunk[4 + i];
    if(!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return 0;
  }
  return 1;
}

static unsigned char lodepng_chunk_ancillary(const unsigned char* chunk) {
  return (chunk[4] & 32) != 0;
}

static unsigned char lodepng_chunk_reserved(const unsigned char* chunk) {
  return (chunk[6] & 32) != 0;
}

static const unsigned char* lodepng_chunk_data_const(const unsigned char* chunk) {
  return &chunk[8];
}

static unsigned lodepng_chunk_check_crc(const unsigned char* chunk) {
  unsigned length = lodepng_chunk_length(chunk);
  unsigned crc = lodepng_read32bitInt(&chunk[length + 8]);
  unsigned checksum = lodepng_crc32(&chunk[4], length + 4);
  return crc != checksum ? 1u : 0u;
}

static void lodepng_chunk_generate_crc(unsigned char* chunk) {
  unsigned length = lodepng_chunk_length(chunk);
  unsigned crc = lodepng_crc32(&chunk[4], length + 4);
  lodepng_set32bitInt(chunk + 8 + length, crc);
}

static const unsigned char* lodepng_chunk_next_const(const unsigned char* chunk, const unsigned char* end) {
  size_t available_size = (size_t)(end - chunk);
  size_t total_chunk_length;
  if(chunk >= end || available_size < 12) return end;
  if(lodepng_addofl(lodepng_chunk_length(chunk), 12, &total_chunk_length)) return end;
  if(total_chunk_length > available_size) return end;
  return chunk + total_chunk_length;
}

static unsigned lodepng_chunk_init(unsigned char** chunk, ucvector* out,
                                   size_t length, const char* type) {
  size_t new_length = out->size;
  if(lodepng_addofl(new_length, length, &new_length)) return 77;
  if(lodepng_addofl(new_length, 12, &new_length)) return 77;
  if(!ucvector_resize(out, new_length)) return 83;
  *chunk = out->data + new_length - length - 12u;
  lodepng_set32bitInt(*chunk, (unsigned)length);
  memcpy(*chunk + 4, type, 4);
  return 0;
}

static unsigned lodepng_chunk_createv(ucvector* out, size_t length,
                                      const char* type, const unsigned char* data) {
  unsigned char* chunk;
  CERROR_TRY_RETURN(lodepng_chunk_init(&chunk, out, length, type));
  if(length != 0) memcpy(chunk + 8, data, length);
  lodepng_chunk_generate_crc(chunk);
  return 0;
}

/* ////////////////////////////////////////////////////////////////////////// */
/* / Color types, channels, bits                                            / */
/* ////////////////////////////////////////////////////////////////////////// */

static unsigned checkColorValidity(LodePNGColorType colortype, unsigned bd) {
  switch(colortype) {
    case LCT_RGB:
    case LCT_RGBA:    if(bd != 8) return 37; break;
    case LCT_PALETTE: if(!(bd == 1 || bd == 2 || bd == 4 || bd == 8)) return 37; break;
    default: return 31;
  }
  return 0;
}

static unsigned getNumColorChannels(LodePNGColorType colortype) {
  switch(colortype) {
    case LCT_RGB: return 3;
    case LCT_PALETTE: return 1;
    case LCT_RGBA: return 4;
    default: return 0;
  }
}

static void lodepng_color_mode_alloc_palette(LodePNGColorMode* info) {
  size_t i;
  if(!info->palette) info->palette = (unsigned char*)malloc(1024);
  if(!info->palette) return;
  for(i = 0; i != 256; ++i) {
    info->palette[i * 4 + 0] = 0;
    info->palette[i * 4 + 1] = 0;
    info->palette[i * 4 + 2] = 0;
    info->palette[i * 4 + 3] = 255;
  }
}

static size_t lodepng_get_raw_size_idat(unsigned w, unsigned h, unsigned bpp) {
  size_t line = ((size_t)(w / 8u) * bpp) + 1u + ((w & 7u) * bpp + 7u) / 8u;
  return (size_t)h * line;
}

static int lodepng_pixel_overflow(unsigned w, unsigned h, const LodePNGColorMode* color) {
  size_t bpp = lodepng_get_bpp(color);
  size_t numpixels, total, line;

  if(lodepng_mulofl((size_t)w, (size_t)h, &numpixels)) return 1;
  if(lodepng_mulofl(numpixels, 8, &total)) return 1;
  if(lodepng_mulofl((size_t)(w / 8u), bpp, &line)) return 1;
  if(lodepng_addofl(line, ((w & 7u) * bpp + 7u) / 8u, &line)) return 1;
  if(lodepng_addofl(line, 5, &line)) return 1;
  if(lodepng_mulofl(line, h, &total)) return 1;
  return 0;
}

static void lodepng_info_init(LodePNGInfo* info) {
  lodepng_color_mode_init(&info->color);
  info->interlace_method = 0;
}

static void lodepng_info_cleanup(LodePNGInfo* info) {
  lodepng_color_mode_cleanup(&info->color);
}

/* ////////////////////////////////////////////////////////////////////////// */
/* / Paeth & Adam7                                                          / */
/* ////////////////////////////////////////////////////////////////////////// */

static unsigned char paethPredictor(unsigned char a, unsigned char b, unsigned char c) {
  short pa = (b - c) < 0 ? -(b - c) : (b - c);
  short pb = (a - c) < 0 ? -(a - c) : (a - c);
  short pc = (a + b - c - c) < 0 ? -(a + b - c - c) : (a + b - c - c);
  if(pb < pa) { a = b; pa = pb; }
  return (pc < pa) ? c : a;
}

static const unsigned ADAM7_IX[7] = { 0, 4, 0, 2, 0, 1, 0 };
static const unsigned ADAM7_IY[7] = { 0, 0, 4, 0, 2, 0, 1 };
static const unsigned ADAM7_DX[7] = { 8, 8, 4, 4, 2, 2, 1 };
static const unsigned ADAM7_DY[7] = { 8, 8, 8, 4, 4, 2, 2 };

// Keep the seven pass sizes local to each stage. Carrying the layout across
// inflation slowed the 4096 x 4096 RGBA benchmark with GCC and LTO.
static void Adam7_dimensions(unsigned passw[7], unsigned passh[7], unsigned w, unsigned h) {
  unsigned i;
  for(i = 0; i != 7; ++i) {
    passw[i] = (w + ADAM7_DX[i] - ADAM7_IX[i] - 1) / ADAM7_DX[i];
    passh[i] = (h + ADAM7_DY[i] - ADAM7_IY[i] - 1) / ADAM7_DY[i];
    if(passw[i] == 0) passh[i] = 0;
    if(passh[i] == 0) passw[i] = 0;
  }
}

static void Adam7_getpassvalues(unsigned passw[7], unsigned passh[7], size_t filter_passstart[8],
                                size_t padded_passstart[8], size_t passstart[8], unsigned w, unsigned h, unsigned bpp) {
  unsigned i;
  Adam7_dimensions(passw, passh, w, h);
  filter_passstart[0] = padded_passstart[0] = passstart[0] = 0;
  for(i = 0; i != 7; ++i) {
    size_t pw = passw[i], ph = passh[i];
    size_t linebytes = (pw * bpp + 7u) / 8u;
    filter_passstart[i + 1] = filter_passstart[i] + ((pw && ph) ? ph * (1u + linebytes) : 0);
    padded_passstart[i + 1] = padded_passstart[i] + ph * linebytes;
    passstart[i + 1] = passstart[i] + (ph * pw * bpp + 7u) / 8u;
  }
}

/* ////////////////////////////////////////////////////////////////////////// */
/* / PNG Decoder                                                            / */
/* ////////////////////////////////////////////////////////////////////////// */

static unsigned readPngHeader(unsigned* w, unsigned* h, LodePNGState* state,
                              const unsigned char* in, size_t insize) {
  unsigned width, height;
  LodePNGInfo* info = &state->info_png;
  if(insize == 0 || in == 0) CERROR_RETURN_ERROR(state->error, 48);
  if(insize < 33) CERROR_RETURN_ERROR(state->error, 27);

  lodepng_info_cleanup(info);
  lodepng_info_init(info);

  if(in[0] != 137 || in[1] != 80 || in[2] != 78 || in[3] != 71
     || in[4] != 13 || in[5] != 10 || in[6] != 26 || in[7] != 10) {
    CERROR_RETURN_ERROR(state->error, 28);
  }
  if(lodepng_chunk_length(in + 8) != 13) CERROR_RETURN_ERROR(state->error, 94);
  if(!lodepng_chunk_type_equals(in + 8, "IHDR")) CERROR_RETURN_ERROR(state->error, 29);

  width = lodepng_read32bitInt(&in[16]);
  height = lodepng_read32bitInt(&in[20]);
  *w = width;
  *h = height;
  info->color.bitdepth = in[24];
  info->color.colortype = (LodePNGColorType)in[25];
  info->interlace_method = in[28];

  if(width == 0 || height == 0) CERROR_RETURN_ERROR(state->error, 93);
  state->error = checkColorValidity(info->color.colortype, info->color.bitdepth);
  if(state->error) return state->error;
  if(in[26] != 0) CERROR_RETURN_ERROR(state->error, 32);
  if(in[27] != 0) CERROR_RETURN_ERROR(state->error, 33);
  if(info->interlace_method > 1) CERROR_RETURN_ERROR(state->error, 34);

  if(!state->decoder.ignore_crc) {
    unsigned crc = lodepng_read32bitInt(&in[29]);
    unsigned checksum = lodepng_crc32(&in[12], 17);
    if(crc != checksum) CERROR_RETURN_ERROR(state->error, 57);
  }
  return state->error;
}

static unsigned unfilterScanline(unsigned char* recon, const unsigned char* scanline, const unsigned char* precon,
                                 size_t bytewidth, unsigned char filterType, size_t length) {
  size_t i;
  switch(filterType) {
    case 0:
      if(recon != scanline && length != 0) memmove(recon, scanline, length);
      break;
    case 1: {
      size_t j = 0;
#if LODEPNG_PDVZIP_SSE2
      if(bytewidth == 4 && length >= 16) {
        __m128i a = _mm_setzero_si128();
        for(i = 0; i + 16 <= length; i += 16) {
          __m128i s = _mm_loadu_si128((const __m128i*)(scanline + i));
          s = _mm_add_epi8(s, _mm_slli_si128(s, 4));
          s = _mm_add_epi8(s, _mm_slli_si128(s, 8));
          __m128i r = _mm_add_epi8(s, a);
          _mm_storeu_si128((__m128i*)(recon + i), r);
          a = _mm_shuffle_epi32(r, _MM_SHUFFLE(3, 3, 3, 3));
        }
        j = i - 4;
        for(; i != length; ++i, ++j) recon[i] = scanline[i] + recon[j];
        break;
      }
      if(bytewidth == 3 && length >= 4) {
        __m128i a = _mm_setzero_si128();
        for(i = 0; i + 3 < length; i += 3) {
          unsigned sv;
          memcpy(&sv, scanline + i, 4);
          a = _mm_add_epi8(a, _mm_cvtsi32_si128((int)sv));
          unsigned rv = (unsigned)_mm_cvtsi128_si32(a);
          recon[i + 0] = (unsigned char)rv;
          recon[i + 1] = (unsigned char)(rv >> 8);
          recon[i + 2] = (unsigned char)(rv >> 16);
        }
        j = i >= 3 ? i - 3 : 0;
        for(; i < bytewidth && i < length; ++i) recon[i] = scanline[i];
        for(; i != length; ++i, ++j) recon[i] = scanline[i] + recon[j];
        break;
      }
#endif
      for(i = 0; i != bytewidth; ++i) recon[i] = scanline[i];
      for(i = bytewidth; i != length; ++i, ++j) recon[i] = scanline[i] + recon[j];
      break;
    }
    case 2:
      if(precon) {
        i = 0;
#if LODEPNG_PDVZIP_SSE2
        for(; i + 16 <= length; i += 16) {
          __m128i s = _mm_loadu_si128((const __m128i*)(scanline + i));
          __m128i p = _mm_loadu_si128((const __m128i*)(precon + i));
          _mm_storeu_si128((__m128i*)(recon + i), _mm_add_epi8(s, p));
        }
#endif
        for(; i != length; ++i) recon[i] = scanline[i] + precon[i];
      } else {
        if(recon != scanline && length != 0) memmove(recon, scanline, length);
      }
      break;
    case 3:
      if(precon) {
        size_t j = 0;
#if LODEPNG_PDVZIP_SSE2
        if(bytewidth == 4 && length >= 4) {
          const __m128i zero = _mm_setzero_si128();
          const __m128i mask_ff = _mm_set1_epi16(0x00FF);
          __m128i a = zero;
          for(i = 0; i + 4 <= length; i += 4) {
            unsigned sv, pv;
            memcpy(&sv, scanline + i, 4);
            memcpy(&pv, precon + i, 4);
            __m128i s = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)sv), zero);
            __m128i b = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)pv), zero);
            a = _mm_and_si128(_mm_add_epi16(s, _mm_srli_epi16(_mm_add_epi16(a, b), 1)), mask_ff);
            unsigned rv = (unsigned)_mm_cvtsi128_si32(_mm_packus_epi16(a, zero));
            memcpy(recon + i, &rv, 4);
          }
          j = i - 4;
          for(; i != length; ++i, ++j) recon[i] = scanline[i] + ((recon[j] + precon[i]) >> 1u);
          break;
        }
        if(bytewidth == 3 && length >= 4) {
          const __m128i zero = _mm_setzero_si128();
          const __m128i mask_ff = _mm_set1_epi16(0x00FF);
          __m128i a = zero;
          for(i = 0; i + 3 < length; i += 3) {
            unsigned sv, pv;
            memcpy(&sv, scanline + i, 4);
            memcpy(&pv, precon + i, 4);
            __m128i s = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)sv), zero);
            __m128i b = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)pv), zero);
            a = _mm_and_si128(_mm_add_epi16(s, _mm_srli_epi16(_mm_add_epi16(a, b), 1)), mask_ff);
            unsigned rv = (unsigned)_mm_cvtsi128_si32(_mm_packus_epi16(a, zero));
            recon[i + 0] = (unsigned char)rv;
            recon[i + 1] = (unsigned char)(rv >> 8);
            recon[i + 2] = (unsigned char)(rv >> 16);
          }
          j = i >= 3 ? i - 3 : 0;
          for(; i < bytewidth && i < length; ++i) recon[i] = scanline[i] + (precon[i] >> 1u);
          for(; i != length; ++i, ++j) recon[i] = scanline[i] + ((recon[j] + precon[i]) >> 1u);
          break;
        }
#endif
        for(i = 0; i != bytewidth; ++i) recon[i] = scanline[i] + (precon[i] >> 1u);
        for(; i != length; ++i, ++j) recon[i] = scanline[i] + ((recon[j] + precon[i]) >> 1u);
      } else {
        size_t j = 0;
        for(i = 0; i != bytewidth; ++i) recon[i] = scanline[i];
        for(i = bytewidth; i != length; ++i, ++j) recon[i] = scanline[i] + (recon[j] >> 1u);
      }
      break;
    case 4:
      if(precon) {
#if LODEPNG_PDVZIP_SSE2
        if(bytewidth == 4) {
          const __m128i zero = _mm_setzero_si128();
          const __m128i mask_ff = _mm_set1_epi16(0x00FF);
          __m128i a = zero, b = zero, c;
          for(i = 0; i + 3 < length; i += 4) {
            unsigned sv, pv;
            memcpy(&sv, scanline + i, 4);
            memcpy(&pv, precon + i, 4);
            c = b;
            b = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)pv), zero);
            __m128i s = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)sv), zero);
            __m128i pa = _mm_sub_epi16(b, c);
            __m128i pb = _mm_sub_epi16(a, c);
            __m128i pc = _mm_add_epi16(pa, pb);
            pa = _mm_max_epi16(pa, _mm_sub_epi16(zero, pa));
            pb = _mm_max_epi16(pb, _mm_sub_epi16(zero, pb));
            pc = _mm_max_epi16(pc, _mm_sub_epi16(zero, pc));
            __m128i smallest = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
            __m128i m_b = _mm_cmpeq_epi16(smallest, pb);
            __m128i bc = _mm_or_si128(_mm_and_si128(m_b, b), _mm_andnot_si128(m_b, c));
            __m128i m_a = _mm_cmpeq_epi16(smallest, pa);
            __m128i pred = _mm_or_si128(_mm_and_si128(m_a, a), _mm_andnot_si128(m_a, bc));
            a = _mm_and_si128(_mm_add_epi16(s, pred), mask_ff);
            unsigned rv = (unsigned)_mm_cvtsi128_si32(_mm_packus_epi16(a, zero));
            memcpy(recon + i, &rv, 4);
          }
          for(; i != length; ++i) {
            recon[i] = scanline[i] + paethPredictor(recon[i - bytewidth], precon[i], precon[i - bytewidth]);
          }
          break;
        }
        if(bytewidth == 3) {
          const __m128i zero = _mm_setzero_si128();
          const __m128i mask_ff = _mm_set1_epi16(0x00FF);
          __m128i a = zero, b = zero, c;
          for(i = 0; i + 3 < length; i += 3) {
            unsigned sv, pv;
            memcpy(&sv, scanline + i, 4);
            memcpy(&pv, precon + i, 4);
            c = b;
            b = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)pv), zero);
            __m128i s = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)sv), zero);
            __m128i pa = _mm_sub_epi16(b, c);
            __m128i pb = _mm_sub_epi16(a, c);
            __m128i pc = _mm_add_epi16(pa, pb);
            pa = _mm_max_epi16(pa, _mm_sub_epi16(zero, pa));
            pb = _mm_max_epi16(pb, _mm_sub_epi16(zero, pb));
            pc = _mm_max_epi16(pc, _mm_sub_epi16(zero, pc));
            __m128i smallest = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
            __m128i m_b = _mm_cmpeq_epi16(smallest, pb);
            __m128i bc = _mm_or_si128(_mm_and_si128(m_b, b), _mm_andnot_si128(m_b, c));
            __m128i m_a = _mm_cmpeq_epi16(smallest, pa);
            __m128i pred = _mm_or_si128(_mm_and_si128(m_a, a), _mm_andnot_si128(m_a, bc));
            a = _mm_and_si128(_mm_add_epi16(s, pred), mask_ff);
            unsigned rv = (unsigned)_mm_cvtsi128_si32(_mm_packus_epi16(a, zero));
            recon[i + 0] = (unsigned char)rv;
            recon[i + 1] = (unsigned char)(rv >> 8);
            recon[i + 2] = (unsigned char)(rv >> 16);
          }
          if(i == 0) {
            for(; i < bytewidth && i < length; ++i) recon[i] = scanline[i] + precon[i];
          }
          for(; i != length; ++i) {
            recon[i] = scanline[i] + paethPredictor(recon[i - bytewidth], precon[i], precon[i - bytewidth]);
          }
          break;
        }
#endif
        if(bytewidth == 1) {
          unsigned char a, b = 0, c, d = 0;
          for(i = 0; i != length; ++i) {
            c = b;
            b = precon[i];
            a = d;
            d = scanline[i] + paethPredictor(a, b, c);
            recon[i] = d;
          }
        } else {
          for(i = 0; i != bytewidth; ++i) recon[i] = scanline[i] + precon[i];
          for(; i != length; ++i) {
            recon[i] = scanline[i] + paethPredictor(recon[i - bytewidth], precon[i], precon[i - bytewidth]);
          }
        }
      } else {
        size_t j = 0;
        for(i = 0; i != bytewidth; ++i) recon[i] = scanline[i];
        for(i = bytewidth; i != length; ++i, ++j) recon[i] = scanline[i] + recon[j];
      }
      break;
    default:
      return 36;
  }
  return 0;
}

static unsigned unfilter(unsigned char* out, const unsigned char* in, unsigned w, unsigned h, unsigned bpp) {
  unsigned y;
  unsigned char* prevline = 0;
  size_t bytewidth = (bpp + 7u) / 8u;
  size_t linebytes = lodepng_get_raw_size_idat(w, 1, bpp) - 1u;

  for(y = 0; y < h; ++y) {
    size_t outindex = linebytes * y;
    size_t inindex = (1 + linebytes) * y;
    unsigned char filterType = in[inindex];
    CERROR_TRY_RETURN(unfilterScanline(&out[outindex], &in[inindex + 1], prevline, bytewidth, filterType, linebytes));
    prevline = &out[outindex];
  }
  return 0;
}

// Fixed pixel widths let the compiler inline each copy. The final pass
// fills entire rows, so it needs no scatter loop.
template<size_t Bytes>
static void Adam7_copy_pixels(unsigned char* out, const unsigned char* in, unsigned w,
                              const unsigned passw[7], const unsigned passh[7], const size_t passstart[8]) {
  for(unsigned i = 0; i != 7; ++i) {
    for(unsigned y = 0; y < passh[i]; ++y) {
      const size_t row = ADAM7_IY[i] + (size_t)y * ADAM7_DY[i];
      unsigned char* dst = out + (row * w + ADAM7_IX[i]) * Bytes;
      const unsigned char* src = in + passstart[i] + (size_t)y * passw[i] * Bytes;
      if(ADAM7_DX[i] == 1) {
        memcpy(dst, src, passw[i] * Bytes);
      } else {
        for(size_t x = 0; x < passw[i]; ++x) {
          memcpy(dst + x * ADAM7_DX[i] * Bytes, src + x * Bytes, Bytes);
        }
      }
    }
  }
}

static void Adam7_deinterlace(unsigned char* out, const unsigned char* in, unsigned w, unsigned bpp,
                               const unsigned passw[7], const unsigned passh[7], const size_t passstart[8]) {
  unsigned i;
  if(bpp == 32) {
    Adam7_copy_pixels<4>(out, in, w, passw, passh, passstart);
  } else if(bpp == 24) {
    Adam7_copy_pixels<3>(out, in, w, passw, passh, passstart);
  } else if(bpp == 8) {
    Adam7_copy_pixels<1>(out, in, w, passw, passh, passstart);
  } else {
    for(i = 0; i != 7; ++i) {
      unsigned x, y, b;
      size_t ilinebits = (size_t)bpp * passw[i];
      size_t olinebits = (size_t)bpp * w;
      for(y = 0; y < passh[i]; ++y)
      for(x = 0; x < passw[i]; ++x) {
        size_t ibp = (8 * passstart[i]) + (y * ilinebits + (size_t)x * bpp);
        size_t obp = (ADAM7_IY[i] + (size_t)y * ADAM7_DY[i]) * olinebits + (ADAM7_IX[i] + (size_t)x * ADAM7_DX[i]) * bpp;
        for(b = 0; b < bpp; ++b) {
          unsigned char bit = readBitFromReversedStream(&ibp, in);
          setBitOfReversedStream(&obp, out, bit);
        }
      }
    }
  }
}

static void removePaddingBits(unsigned char* out, const unsigned char* in,
                              size_t olinebits, size_t ilinebits, unsigned h) {
  const size_t full = olinebits / 8;
  const unsigned tail = (unsigned)(olinebits % 8);
  unsigned pending = 0, bits = 0, y;
  for(y = 0; y < h; ++y) {
    size_t x;
    for(x = 0; x < full; ++x) {
      pending = (pending << 8) | in[x];
      *out++ = (unsigned char)(pending >> bits);
    }
    if(tail) {
      pending = (pending << tail) | ((unsigned)in[full] >> (8 - tail));
      bits += tail;
      if(bits >= 8) {
        bits -= 8;
        *out++ = (unsigned char)(pending >> bits);
      }
    }
    in += ilinebits / 8;
  }
  if(bits) *out = (unsigned char)(pending << (8 - bits));
}

static unsigned postProcessScanlines(unsigned char* out, unsigned char* in,
                                     unsigned w, unsigned h, const LodePNGInfo* info_png) {
  unsigned bpp = lodepng_get_bpp(&info_png->color);
  if(bpp == 0) return 31;

  if(info_png->interlace_method == 0) {
    size_t linebits = (size_t)w * bpp;
    if(bpp < 8 && linebits != ((linebits + 7u) / 8u) * 8u) {
      CERROR_TRY_RETURN(unfilter(in, in, w, h, bpp));
      removePaddingBits(out, in, linebits, ((linebits + 7u) / 8u) * 8u, h);
    } else {
      CERROR_TRY_RETURN(unfilter(out, in, w, h, bpp));
    }
  } else {
    unsigned passw[7], passh[7];
    size_t filter_passstart[8], padded_passstart[8], passstart[8];
    unsigned i;

    Adam7_getpassvalues(passw, passh, filter_passstart, padded_passstart, passstart, w, h, bpp);

    for(i = 0; i != 7; ++i) {
      CERROR_TRY_RETURN(unfilter(&in[padded_passstart[i]], &in[filter_passstart[i]], passw[i], passh[i], bpp));
      if(bpp < 8) {
        removePaddingBits(&in[passstart[i]], &in[padded_passstart[i]], (size_t)passw[i] * bpp,
                          (((size_t)passw[i] * bpp + 7u) / 8u) * 8u, passh[i]);
      }
    }
    Adam7_deinterlace(out, in, w, bpp, passw, passh, passstart);
  }
  return 0;
}

static unsigned readChunk_PLTE(LodePNGColorMode* color, const unsigned char* data, size_t chunkLength) {
  unsigned pos = 0, i;
  color->palettesize = chunkLength / 3u;
  if(color->palettesize == 0 || color->palettesize > 256) return 38;
  lodepng_color_mode_alloc_palette(color);
  if(!color->palette && color->palettesize) {
    color->palettesize = 0;
    return 83;
  }
  for(i = 0; i != color->palettesize; ++i) {
    color->palette[4 * i + 0] = data[pos++];
    color->palette[4 * i + 1] = data[pos++];
    color->palette[4 * i + 2] = data[pos++];
    color->palette[4 * i + 3] = 255;
  }
  return 0;
}

static unsigned readChunk_tRNS(LodePNGColorMode* color, const unsigned char* data, size_t chunkLength) {
  unsigned i;
  if(color->colortype == LCT_PALETTE) {
    if(chunkLength > color->palettesize) return 39;
    for(i = 0; i != chunkLength; ++i) color->palette[4 * i + 3] = data[i];
  } else if(color->colortype == LCT_RGB) {
    if(chunkLength != 6) return 41;
    color->key_defined = 1;
    color->key_r = 256u * data[0] + data[1];
    color->key_g = 256u * data[2] + data[3];
    color->key_b = 256u * data[4] + data[5];
  } else {
    return 42;
  }
  return 0;
}

static void decodeGeneric(unsigned char** out, unsigned* w, unsigned* h,
                          LodePNGState* state,
                          const unsigned char* in, size_t insize) {
  unsigned char IEND = 0;
  const unsigned char* chunk;
  unsigned char* idat = 0;
  const unsigned char* single_idat = 0;
  size_t idat_chunks = 0;
  size_t idatsize = 0;
  unsigned char* scanlines = 0;
  size_t scanlines_size = 0, expected_size = 0;

  *out = 0;
  *w = *h = 0;

  state->error = readPngHeader(w, h, state, in, insize);
  if(state->error) return;

  if(lodepng_pixel_overflow(*w, *h, &state->info_png.color)) {
    CERROR_RETURN(state->error, 92);
  }

  chunk = &in[33];
  while(!IEND && !state->error) {
    unsigned chunkLength;
    const unsigned char* data;
    size_t pos = (size_t)(chunk - in);
    unsigned unknown = 0;

    if(chunk < in || pos + 12 > insize) {
      CERROR_BREAK(state->error, 30);
    }

    chunkLength = lodepng_chunk_length(chunk);
    if(chunkLength > 2147483647u) {
      CERROR_BREAK(state->error, 63);
    }
    if(pos + (size_t)chunkLength + 12 > insize || pos + (size_t)chunkLength + 12 < pos) {
      CERROR_BREAK(state->error, 64);
    }

    data = lodepng_chunk_data_const(chunk);

    if(lodepng_chunk_type_equals(chunk, "IDAT")) {
      size_t newsize;
      if(lodepng_addofl(idatsize, chunkLength, &newsize) || newsize > insize) {
        CERROR_BREAK(state->error, 95);
      }
      if(idat_chunks == 0) {
        single_idat = data;
      } else {
        if(!idat) {
          idat = (unsigned char*)malloc(insize);
          if(!idat) CERROR_BREAK(state->error, 83);
          if(idatsize != 0) memcpy(idat, single_idat, idatsize);
        }
        if(chunkLength != 0) memcpy(idat + idatsize, data, chunkLength);
      }
      ++idat_chunks;
      idatsize = newsize;
    } else if(lodepng_chunk_type_equals(chunk, "IEND")) {
      IEND = 1;
    } else if(lodepng_chunk_type_equals(chunk, "PLTE")) {
      state->error = readChunk_PLTE(&state->info_png.color, data, chunkLength);
      if(state->error) break;
    } else if(lodepng_chunk_type_equals(chunk, "tRNS")) {
      state->error = readChunk_tRNS(&state->info_png.color, data, chunkLength);
      if(state->error) break;
    } else {
      if(!lodepng_chunk_type_name_valid(chunk)) CERROR_BREAK(state->error, 121);
      if(lodepng_chunk_reserved(chunk)) CERROR_BREAK(state->error, 122);
      if(!lodepng_chunk_ancillary(chunk)) {
        CERROR_BREAK(state->error, 69);
      }
      unknown = 1;
    }

    if(!state->decoder.ignore_crc && !unknown) {
      if(lodepng_chunk_check_crc(chunk)) CERROR_BREAK(state->error, 57);
    }

    if(!IEND) chunk = lodepng_chunk_next_const(chunk, in + insize);
  }

  if(!state->error && state->info_png.color.colortype == LCT_PALETTE && !state->info_png.color.palette) {
    state->error = 106;
  }

  if(!state->error) {
    unsigned bpp = lodepng_get_bpp(&state->info_png.color);
    if(state->info_png.interlace_method == 0) {
      expected_size = lodepng_get_raw_size_idat(*w, *h, bpp);
    } else {
      unsigned passw[7], passh[7];
      Adam7_dimensions(passw, passh, *w, *h);
      for(unsigned i = 0; i != 7; ++i) {
        expected_size += lodepng_get_raw_size_idat(passw[i], passh[i], bpp);
      }
    }

    {
      LodePNGDecompressSettings zlibsettings = state->decoder.zlibsettings;
      zlibsettings.max_output_size = expected_size;
      const unsigned char* idat_src = idat ? idat : (single_idat ? single_idat : in);
      state->error = zlib_decompress(&scanlines, &scanlines_size, idat_src, idatsize, &zlibsettings);
      if(state->error == 109) state->error = 91; /* more data than the header implies */
    }
  }
  if(!state->error && scanlines_size != expected_size) state->error = 91;
  free(idat);

  if(!state->error) {
    if(state->info_png.interlace_method == 0) {
      state->error = postProcessScanlines(scanlines, scanlines, *w, *h, &state->info_png);
      if(!state->error) {
        *out = scanlines;
        scanlines = 0;
      }
    } else {
      size_t outsize = lodepng_get_raw_size(*w, *h, &state->info_png.color);
      *out = (unsigned char*)malloc(outsize);
      if(!*out) state->error = 83;
      if(!state->error) {
        // Packed passes update individual bits. Byte-aligned passes overwrite every byte.
        if(state->info_png.color.bitdepth < 8) memset(*out, 0, outsize);
        state->error = postProcessScanlines(*out, scanlines, *w, *h, &state->info_png);
      }
    }
  }
  free(scanlines);
}

/* ////////////////////////////////////////////////////////////////////////// */
/* / PNG Encoder                                                            / */
/* ////////////////////////////////////////////////////////////////////////// */

static unsigned writeSignature(ucvector* out) {
  size_t pos = out->size;
  const unsigned char signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
  if(lodepng_addofls(out->size, 8) || !ucvector_resize(out, out->size + 8)) return 83;
  memcpy(out->data + pos, signature, 8);
  return 0;
}

static unsigned addChunk_IHDR(ucvector* out, unsigned w, unsigned h,
                              LodePNGColorType colortype, unsigned bitdepth) {
  unsigned char *chunk, *data;
  CERROR_TRY_RETURN(lodepng_chunk_init(&chunk, out, 13, "IHDR"));
  data = chunk + 8;
  lodepng_set32bitInt(data + 0, w);
  lodepng_set32bitInt(data + 4, h);
  data[8] = (unsigned char)bitdepth;
  data[9] = (unsigned char)colortype;
  data[10] = 0;
  data[11] = 0;
  data[12] = 0;
  lodepng_chunk_generate_crc(chunk);
  return 0;
}

static unsigned addChunk_PLTE(ucvector* out, const LodePNGColorMode* info) {
  unsigned char* chunk;
  size_t i, j = 8;
  if(info->palettesize == 0 || info->palettesize > 256) return 68;
  CERROR_TRY_RETURN(lodepng_chunk_init(&chunk, out, info->palettesize * 3, "PLTE"));
  for(i = 0; i != info->palettesize; ++i) {
    chunk[j++] = info->palette[i * 4 + 0];
    chunk[j++] = info->palette[i * 4 + 1];
    chunk[j++] = info->palette[i * 4 + 2];
  }
  lodepng_chunk_generate_crc(chunk);
  return 0;
}

static unsigned addChunk_tRNS(ucvector* out, const LodePNGColorMode* info) {
  unsigned char* chunk = 0;
  if(info->colortype == LCT_PALETTE) {
    size_t i, amount = info->palettesize;
    for(i = info->palettesize; i != 0; --i) {
      if(info->palette[4 * (i - 1) + 3] != 255) break;
      --amount;
    }
    if(amount) {
      CERROR_TRY_RETURN(lodepng_chunk_init(&chunk, out, amount, "tRNS"));
      for(i = 0; i != amount; ++i) chunk[8 + i] = info->palette[4 * i + 3];
    }
  } else if(info->colortype == LCT_RGB) {
    if(info->key_defined) {
      CERROR_TRY_RETURN(lodepng_chunk_init(&chunk, out, 6, "tRNS"));
      chunk[8] = (unsigned char)(info->key_r >> 8);
      chunk[9] = (unsigned char)(info->key_r & 255);
      chunk[10] = (unsigned char)(info->key_g >> 8);
      chunk[11] = (unsigned char)(info->key_g & 255);
      chunk[12] = (unsigned char)(info->key_b >> 8);
      chunk[13] = (unsigned char)(info->key_b & 255);
    }
  }
  if(chunk) lodepng_chunk_generate_crc(chunk);
  return 0;
}

static unsigned addChunk_IDAT(ucvector* out, const unsigned char* data, size_t datasize,
                              const LodePNGCompressSettings* zlibsettings) {
  unsigned error = 0;
  unsigned char* zlib = 0;
  size_t pos = 0;
  size_t zlibsize = 0;
  const size_t max_chunk_length = 2147483647u;

  error = zlib_compress(&zlib, &zlibsize, data, datasize, zlibsettings);
  while(!error) {
    if(zlibsize - pos > max_chunk_length) {
      error = lodepng_chunk_createv(out, max_chunk_length, "IDAT", zlib + pos);
      pos += max_chunk_length;
    } else {
      error = lodepng_chunk_createv(out, zlibsize - pos, "IDAT", zlib + pos);
      break;
    }
  }
  free(zlib);
  return error;
}

static unsigned addChunk_IEND(ucvector* out) {
  return lodepng_chunk_createv(out, 0, "IEND", 0);
}

static void filterScanline(unsigned char* out, const unsigned char* scanline, const unsigned char* prevline,
                           size_t length, size_t bytewidth, unsigned char filterType) {
  size_t i;
  switch(filterType) {
    case 1:
      for(i = 0; i != bytewidth; ++i) out[i] = scanline[i];
      for(i = bytewidth; i < length; ++i) out[i] = scanline[i] - scanline[i - bytewidth];
      break;
    case 2:
      if(prevline) {
        for(i = 0; i != length; ++i) out[i] = scanline[i] - prevline[i];
      } else {
        memcpy(out, scanline, length);
      }
      break;
    case 3:
      if(prevline) {
        for(i = 0; i != bytewidth; ++i) out[i] = scanline[i] - (prevline[i] >> 1);
        for(i = bytewidth; i < length; ++i) out[i] = scanline[i] - ((scanline[i - bytewidth] + prevline[i]) >> 1);
      } else {
        for(i = 0; i != bytewidth; ++i) out[i] = scanline[i];
        for(i = bytewidth; i < length; ++i) out[i] = scanline[i] - (scanline[i - bytewidth] >> 1);
      }
      break;
    case 4:
      if(prevline) {
        for(i = 0; i != bytewidth; ++i) out[i] = scanline[i] - prevline[i];
        for(i = bytewidth; i < length; ++i) {
          out[i] = scanline[i] - paethPredictor(scanline[i - bytewidth], prevline[i], prevline[i - bytewidth]);
        }
      } else {
        for(i = 0; i != bytewidth; ++i) out[i] = scanline[i];
        for(i = bytewidth; i < length; ++i) out[i] = scanline[i] - scanline[i - bytewidth];
      }
      break;
    default:
      break;
  }
}

static size_t sumUnsignedBytes(const unsigned char* data, size_t length) {
  size_t sum = 0;
#if LODEPNG_PDVZIP_SSE2
  {
    const __m128i zero = _mm_setzero_si128();
    while(length >= 16) {
      unsigned long long partial[2];
      const __m128i bytes = _mm_loadu_si128((const __m128i*)data);
      const __m128i sad = _mm_sad_epu8(bytes, zero);
      _mm_storeu_si128((__m128i*)partial, sad);
      sum += (size_t)partial[0] + (size_t)partial[1];
      data += 16;
      length -= 16;
    }
  }
#endif
  while(length--) sum += *data++;
  return sum;
}

static size_t sumFilteredAbsBytes(const unsigned char* data, size_t length) {
  size_t sum = 0;
#if LODEPNG_PDVZIP_SSE2
  {
    const __m128i zero = _mm_setzero_si128();
    const __m128i all_ones = _mm_cmpeq_epi8(zero, zero);
    while(length >= 16) {
      unsigned long long partial[2];
      const __m128i bytes = _mm_loadu_si128((const __m128i*)data);
      const __m128i inverted = _mm_xor_si128(bytes, all_ones);
      const __m128i magnitudes = _mm_min_epu8(bytes, inverted);
      const __m128i sad = _mm_sad_epu8(magnitudes, zero);
      _mm_storeu_si128((__m128i*)partial, sad);
      sum += (size_t)partial[0] + (size_t)partial[1];
      data += 16;
      length -= 16;
    }
  }
#endif
  while(length--) {
    unsigned char s = *data++;
    sum += s < 128 ? s : (255U - s);
  }
  return sum;
}

static unsigned filter(unsigned char* out, const unsigned char* in, unsigned w, unsigned h,
                       const LodePNGColorMode* color) {
  unsigned bpp = lodepng_get_bpp(color);
  size_t linebytes = lodepng_get_raw_size_idat(w, 1, bpp) - 1u;
  size_t bytewidth = (bpp + 7u) / 8u;
  const unsigned char* prevline = 0;
  unsigned y;
  unsigned error = 0;

  if(bpp == 0) return 31;

  if(color->colortype == LCT_PALETTE) {
    for(y = 0; y != h; ++y) {
      size_t outindex = (1 + linebytes) * y;
      out[outindex] = 0;
      memcpy(&out[outindex + 1], &in[linebytes * y], linebytes);
    }
  } else {
    unsigned char* attempt[5] = {0, 0, 0, 0, 0};
    unsigned char type;
    for(type = 1; type != 5; ++type) {
      attempt[type] = (unsigned char*)malloc(linebytes);
      if(!attempt[type]) error = 83;
    }
    if(!error) {
      for(y = 0; y != h; ++y) {
        const unsigned char* row = &in[y * linebytes];
        unsigned char bestType = 0;
        size_t smallest = sumUnsignedBytes(row, linebytes);
        for(type = 1; type != 5; ++type) {
          size_t sum;
          filterScanline(attempt[type], row, prevline, linebytes, bytewidth, type);
          sum = sumFilteredAbsBytes(attempt[type], linebytes);
          if(sum < smallest) {
            bestType = type;
            smallest = sum;
          }
        }
        prevline = row;
        out[y * (linebytes + 1)] = bestType;
        memcpy(&out[y * (linebytes + 1) + 1], bestType == 0 ? row : attempt[bestType], linebytes);
      }
    }
    for(type = 1; type != 5; ++type) free(attempt[type]);
  }
  return error;
}

// Repack continuous sub-byte indices directly into filter-zero scanlines.
static void writePaddedRows(unsigned char* out, const unsigned char* in, size_t ilinebits, unsigned h) {
  const size_t full = ilinebits / 8;
  const unsigned tail = (unsigned)(ilinebits % 8);
  unsigned pending = 0, bits = 0, y;
  for(y = 0; y < h; ++y) {
    size_t x;
    *out++ = 0;
    for(x = 0; x < full; ++x) {
      pending = (pending << 8) | *in++;
      out[x] = (unsigned char)(pending >> bits);
    }
    if(tail) {
      if(bits < tail) {
        pending = (pending << 8) | *in++;
        bits += 8;
      }
      bits -= tail;
      out[full] = (unsigned char)((pending >> bits) << (8 - tail));
    }
    out += full + 1;
  }
}

static unsigned preProcessScanlines(unsigned char** out, size_t* outsize, const unsigned char* in,
                                    unsigned w, unsigned h, const LodePNGColorMode* color) {
  size_t linebits = (size_t)w * lodepng_get_bpp(color);
  size_t linebytes = (linebits + 7u) / 8u;
  *outsize = (size_t)h * (1u + linebytes);
  *out = (unsigned char*)malloc(*outsize);
  if(!*out) return 83;
  if(linebits % 8u) {
    writePaddedRows(*out, in, linebits, h);
    return 0;
  }
  return filter(*out, in, w, h, color);
}

} /* anonymous namespace */

extern "C" {

void lodepng_color_mode_init(LodePNGColorMode* info) {
  info->key_defined = 0;
  info->key_r = info->key_g = info->key_b = 0;
  info->colortype = LCT_RGBA;
  info->bitdepth = 8;
  info->palette = 0;
  info->palettesize = 0;
}

void lodepng_color_mode_cleanup(LodePNGColorMode* info) {
  free(info->palette);
  info->palette = 0;
  info->palettesize = 0;
}

unsigned lodepng_palette_add(LodePNGColorMode* info,
                             unsigned char r, unsigned char g, unsigned char b, unsigned char a) {
  if(!info->palette) {
    lodepng_color_mode_alloc_palette(info);
    if(!info->palette) return 83;
  }
  if(info->palettesize >= 256) return 108;
  info->palette[4 * info->palettesize + 0] = r;
  info->palette[4 * info->palettesize + 1] = g;
  info->palette[4 * info->palettesize + 2] = b;
  info->palette[4 * info->palettesize + 3] = a;
  ++info->palettesize;
  return 0;
}

unsigned lodepng_get_bpp(const LodePNGColorMode* info) {
  return getNumColorChannels(info->colortype) * info->bitdepth;
}

unsigned lodepng_get_channels(const LodePNGColorMode* info) {
  return getNumColorChannels(info->colortype);
}

size_t lodepng_get_raw_size(unsigned w, unsigned h, const LodePNGColorMode* color) {
  size_t bpp = lodepng_get_bpp(color);
  size_t n = (size_t)w * (size_t)h;
  return ((n / 8u) * bpp) + ((n & 7u) * bpp + 7u) / 8u;
}

void lodepng_state_init(LodePNGState* state) {
  state->decoder.zlibsettings.custom_zlib = 0;
  state->decoder.zlibsettings.max_output_size = 0;
  state->decoder.ignore_crc = 0;

  state->encoder.zlibsettings.custom_zlib = 0;
  lodepng_info_init(&state->info_png);
  state->error = 1;
}

void lodepng_state_cleanup(LodePNGState* state) {
  lodepng_info_cleanup(&state->info_png);
}

unsigned lodepng_decode(unsigned char** out, unsigned* w, unsigned* h,
                        LodePNGState* state,
                        const unsigned char* in, size_t insize) {
  decodeGeneric(out, w, h, state, in, insize);
  if(state->error) {
    free(*out);
    *out = 0;
  }
  return state->error;
}

unsigned lodepng_encode(unsigned char** out, size_t* outsize,
                        const unsigned char* image, unsigned w, unsigned h,
                        LodePNGState* state) {
  unsigned char* data = 0;
  size_t datasize = 0;
  ucvector outv{};
  const LodePNGInfo* info = &state->info_png;
  unsigned error = 0;

  *out = 0;
  *outsize = 0;

  if(!w || !h) {
    error = 93;
    goto cleanup;
  }
  if(info->interlace_method != 0) {
    error = 71;
    goto cleanup;
  }
  error = checkColorValidity(info->color.colortype, info->color.bitdepth);
  if(error) goto cleanup;
  if(w > 2147483647u || h > 2147483647u || lodepng_pixel_overflow(w, h, &info->color)) {
    error = 92;
    goto cleanup;
  }
  if(info->color.colortype == LCT_PALETTE &&
     (!info->color.palette || !info->color.palettesize || info->color.palettesize > (1u << info->color.bitdepth))) {
    error = 68;
    goto cleanup;
  }
  error = preProcessScanlines(&data, &datasize, image, w, h, &info->color);
  if(error) goto cleanup;

  error = writeSignature(&outv);
  if(error) goto cleanup;
  error = addChunk_IHDR(&outv, w, h, info->color.colortype, info->color.bitdepth);
  if(error) goto cleanup;
  if(info->color.colortype == LCT_PALETTE) {
    error = addChunk_PLTE(&outv, &info->color);
    if(error) goto cleanup;
  }
  error = addChunk_tRNS(&outv, &info->color);
  if(error) goto cleanup;
  error = addChunk_IDAT(&outv, data, datasize, &state->encoder.zlibsettings);
  if(error) goto cleanup;
  error = addChunk_IEND(&outv);
  if(error) goto cleanup;

cleanup:
  free(data);
  if(error) {
    free(outv.data);
    outv.data = 0;
    outv.size = 0;
  }
  *out = outv.data;
  *outsize = outv.size;
  state->error = error;
  return error;
}

const char* lodepng_error_text(unsigned code) {
  switch(code) {
    case 0:   return "no error";
    case 24:  return "invalid FCHECK in zlib header";
    case 25:  return "invalid compression method in zlib header";
    case 26:  return "FDICT encountered in zlib header";
    case 27:  return "PNG file is smaller than a PNG header";
    case 28:  return "incorrect PNG signature";
    case 29:  return "first chunk is not IHDR";
    case 30:  return "chunk broken off at end of file";
    case 31:  return "illegal PNG color type or bpp";
    case 32:  return "illegal PNG compression method";
    case 33:  return "illegal PNG filter method";
    case 34:  return "illegal PNG interlace method";
    case 36:  return "illegal PNG filter type";
    case 37:  return "illegal bit depth for color type";
    case 38:  return "invalid PLTE palette size";
    case 39:  return "tRNS chunk has more entries than palette";
    case 41:  return "invalid RGB tRNS chunk size";
    case 42:  return "tRNS chunk not allowed for color type";
    case 48:  return "empty input buffer";
    case 57:  return "invalid chunk CRC";
    case 58:  return "invalid ADLER32 checksum";
    case 63:  return "chunk length exceeds PNG maximum";
    case 64:  return "chunk exceeds input buffer";
    case 68:  return "invalid palette size for encoding";
    case 69:  return "unknown critical chunk";
    case 71:  return "interlaced encoding is not supported";
    case 77:  return "integer overflow in buffer size";
    case 83:  return "memory allocation failed";
    case 87:  return "custom zlib callback not configured";
    case 91:  return "invalid decompressed IDAT size";
    case 92:  return "integer overflow due to image dimensions";
    case 93:  return "zero width or height";
    case 94:  return "IHDR chunk must be 13 bytes";
    case 95:  return "integer overflow in combined IDAT size";
    case 106: return "missing PLTE chunk for indexed PNG";
    case 108: return "palette exceeds 256 entries";
    case 110: return "zlib decompression failed";
    case 111: return "zlib compression failed";
    case 121: return "invalid chunk type name";
    case 122: return "invalid chunk type third character";
    default:  return "unknown error code";
  }
}

} /* extern "C" */

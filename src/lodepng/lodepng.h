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
Altered/trimmed source version for pdvzip: keeps only the C PNG decoder/encoder
core, palette/tRNS handling, custom zlib hooks, and SSE2 scanline hot paths
required by pdvzip (built-in zlib, CRC, disk I/O, ancillary chunks, C++ wrapper,
color conversion, greyscale and 16-bit formats, interlaced encoding, filter
strategies, and unused APIs removed).
*/

#ifndef LODEPNG_H
#define LODEPNG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LodePNGColorType {
  LCT_RGB = 2,
  LCT_PALETTE = 3,
  LCT_RGBA = 6,
  LCT_MAX_OCTET_VALUE = 255
} LodePNGColorType;

typedef struct LodePNGDecompressSettings LodePNGDecompressSettings;
struct LodePNGDecompressSettings {
  unsigned (*custom_zlib)(unsigned char**, size_t*,
                          const unsigned char*, size_t,
                          const LodePNGDecompressSettings*);
  size_t max_output_size;
};

typedef struct LodePNGCompressSettings LodePNGCompressSettings;
struct LodePNGCompressSettings {
  unsigned (*custom_zlib)(unsigned char**, size_t*,
                          const unsigned char*, size_t,
                          const LodePNGCompressSettings*);
};

typedef struct LodePNGColorMode {
  LodePNGColorType colortype;
  unsigned bitdepth;
  unsigned char* palette;
  size_t palettesize;
  unsigned key_defined;
  unsigned key_r;
  unsigned key_g;
  unsigned key_b;
} LodePNGColorMode;

void lodepng_color_mode_init(LodePNGColorMode* info);
void lodepng_color_mode_cleanup(LodePNGColorMode* info);
unsigned lodepng_palette_add(LodePNGColorMode* info,
                             unsigned char r, unsigned char g, unsigned char b, unsigned char a);
unsigned lodepng_get_bpp(const LodePNGColorMode* info);
unsigned lodepng_get_channels(const LodePNGColorMode* info);
size_t lodepng_get_raw_size(unsigned w, unsigned h, const LodePNGColorMode* color);

typedef struct LodePNGInfo {
  unsigned interlace_method;
  LodePNGColorMode color;
} LodePNGInfo;

typedef struct LodePNGDecoderSettings {
  LodePNGDecompressSettings zlibsettings;
  unsigned ignore_crc;
} LodePNGDecoderSettings;

typedef struct LodePNGEncoderSettings {
  LodePNGCompressSettings zlibsettings;
} LodePNGEncoderSettings;

typedef struct LodePNGState {
  LodePNGDecoderSettings decoder;
  LodePNGEncoderSettings encoder;
  LodePNGInfo info_png;
  unsigned error;
} LodePNGState;

void lodepng_state_init(LodePNGState* state);
void lodepng_state_cleanup(LodePNGState* state);

unsigned lodepng_decode(unsigned char** out, unsigned* w, unsigned* h,
                        LodePNGState* state,
                        const unsigned char* in, size_t insize);

unsigned lodepng_encode(unsigned char** out, size_t* outsize,
                        const unsigned char* image, unsigned w, unsigned h,
                        LodePNGState* state);

const char* lodepng_error_text(unsigned code);

/* Provided externally by pdvzip (crc32.cpp via libdeflate_crc32). */
unsigned lodepng_crc32(const unsigned char* buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* LODEPNG_H */

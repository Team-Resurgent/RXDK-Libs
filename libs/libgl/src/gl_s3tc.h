/*
 * libgl: the S3TC block encoder behind glTexImage2D/glTexSubImage2D with a
 * GL_COMPRESSED_*_S3TC_* internal format and uncompressed pixels.
 *
 * Part of RXDK-Libs, GPLv3 (see LICENSE.md).
 */
#pragma once

#include <stdint.h>

namespace xgl {

enum S3tcMode {
    S3TC_DXT1_OPAQUE,   // GL_COMPRESSED_RGB_S3TC_DXT1_EXT: alpha ignored, four-colour blocks
    S3TC_DXT1_PUNCH,    // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT: alpha below 128 is transparent
    S3TC_DXT3,          // explicit 4-bit alpha
    S3TC_DXT5,          // interpolated alpha
};

// Compresses one 4x4 block of RGBA8 texels (16 texels, row by row, R first)
// into 8 bytes (DXT1) or 16 bytes (DXT3, DXT5).
void s3tc_compress_block(const uint8_t *rgba, S3tcMode mode, uint8_t *block);

} // namespace xgl

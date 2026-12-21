// Small PNG reader for mod textures (8-bit or palette, not interlaced).
#ifndef PS3_DVD_PNG_H
#define PS3_DVD_PNG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Decodes a PNG to RGBA8 pixels (width * height * 4 bytes, malloc'd).
// Returns false on an unsupported or broken file and writes a short reason to err.
bool ps3_png_decode_rgba(const uint8_t* data, size_t size, uint8_t** pixels, uint32_t* width,
                         uint32_t* height, char* err, size_t err_size);

#endif

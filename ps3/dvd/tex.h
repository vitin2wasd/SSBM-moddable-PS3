// Turns mod CSP/STC PNG files into HSD textures and puts them into the loaded archive.
#ifndef PS3_DVD_TEX_H
#define PS3_DVD_TEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Encodes a PNG as a 136x188 C8 portrait (stock=false) or a 24x24 C4 stock icon
// (stock=true). Allocates image and palette; the caller frees both.
bool ps3_tex_encode_png(const uint8_t* png, size_t png_size, bool stock, uint8_t** image,
                        uint32_t* image_size, uint8_t** palette, uint32_t* palette_size,
                        char* err, size_t err_size);

// True when name is a costume disc file that has a CSS portrait slot (PlMrGr.dat etc).
bool ps3_tex_costume_valid(const char* name);

typedef struct Ps3TexPatch {
    const char* target; // Costume file name, e.g. "PlMrGr.dat".
    bool stock;
    const uint8_t* image;
    uint32_t image_size;
    const uint8_t* palette;
    uint32_t palette_size;
} Ps3TexPatch;

// Which textures an archive holds. Returns false for other archives.
bool ps3_tex_archive_name(const char* filename, bool* portraits, bool* stocks);

// Replaces the matching costume textures in a loaded archive image.
// Returns the number of textures written.
int ps3_tex_apply(uint8_t* file, size_t size, bool portraits, bool stocks,
                  const Ps3TexPatch* patches, int count);

#endif

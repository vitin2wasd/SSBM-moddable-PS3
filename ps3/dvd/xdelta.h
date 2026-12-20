#ifndef PS3_XDELTA_H
#define PS3_XDELTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Applies a VCDIFF/xdelta3 patch to source and returns the target in a new buffer.
// The caller frees *out. Returns false for an invalid patch or a source mismatch.
bool ps3_xdelta_apply(const uint8_t* delta, size_t delta_size, const uint8_t* source,
                      size_t source_size, uint8_t** out, size_t* out_size);

// Reads the target and source filenames from the xdelta3 application header, when present.
// Either output string is empty when its filename is not in the header.
bool ps3_xdelta_names(const uint8_t* delta, size_t delta_size, char* target, size_t target_size,
                      char* source, size_t source_size);

#endif

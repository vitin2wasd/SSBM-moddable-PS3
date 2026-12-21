// PNG reader: zlib/DEFLATE inflate, PNG filters and pixel conversion to RGBA8.
#include "png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct BitReader {
    const uint8_t* data;
    size_t size;
    size_t at;
    uint32_t bits;
    int count;
} BitReader;

static uint32_t rd32(const uint8_t* p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static uint32_t rd16(const uint8_t* p)
{
    return (uint32_t) p[0] << 8 | p[1];
}

static int get_bits(BitReader* br, int n)
{
    int v;

    while (br->count < n) {
        if (br->at >= br->size) {
            return -1;
        }
        br->bits |= (uint32_t) br->data[br->at++] << br->count;
        br->count += 8;
    }
    v = (int) (br->bits & ((1u << n) - 1));
    br->bits >>= n;
    br->count -= n;
    return v;
}

static void align_byte(BitReader* br)
{
    br->bits = 0;
    br->count = 0;
}

typedef struct Huffman {
    int16_t count[16];
    int16_t symbol[288];
} Huffman;

static void huffman_build(Huffman* h, const uint8_t* lengths, int n)
{
    int offs[16];
    int i, len, total = 0;

    memset(h, 0, sizeof(*h));
    for (i = 0; i < n; i++) {
        if (lengths[i] > 15) {
            return;
        }
        h->count[lengths[i]]++;
    }
    h->count[0] = 0;
    for (len = 1; len <= 15; len++) {
        offs[len] = total;
        total += h->count[len];
    }
    for (i = 0; i < n; i++) {
        if (lengths[i] != 0 && offs[lengths[i]] < 288) {
            h->symbol[offs[lengths[i]]++] = (int16_t) i;
        }
    }
}

static int huffman_decode(Huffman* h, BitReader* br)
{
    int len, code = 0, first = 0, index = 0;

    for (len = 1; len <= 15; len++) {
        int bit = get_bits(br, 1);
        int count;

        if (bit < 0) {
            return -1;
        }
        code |= bit;
        count = h->count[len];
        if (code - count < first) {
            int at = index + (code - first);
            return at >= 0 && at < 288 ? h->symbol[at] : -1;
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const uint16_t len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};
static const uint8_t len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};

// Inflates one raw DEFLATE stream into dst. Returns the output size, or 0 on error.
static size_t inflate_raw(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size)
{
    BitReader br;
    size_t out = 0;
    int final = 0;

    br.data = src;
    br.size = src_size;
    br.at = 0;
    br.bits = 0;
    br.count = 0;
    while (!final) {
        int type;
        Huffman lit, dist;
        uint8_t lit_len[288], dist_len[32];

        final = get_bits(&br, 1);
        type = get_bits(&br, 2);
        if (final < 0 || type < 0) {
            return 0;
        }
        if (type == 0) {
            uint32_t len, nlen;

            align_byte(&br);
            if (br.at + 4 > br.size) {
                return 0;
            }
            len = rd16(br.data + br.at);
            nlen = rd16(br.data + br.at + 2);
            br.at += 4;
            if ((len ^ 0xFFFF) != nlen || br.at + len > br.size || len > dst_size - out) {
                return 0;
            }
            memcpy(dst + out, br.data + br.at, len);
            br.at += len;
            out += len;
        } else if (type == 1 || type == 2) {
            int nlit, ndist, i;

            if (type == 1) {
                for (i = 0; i < 144; i++) {
                    lit_len[i] = 8;
                }
                for (; i < 256; i++) {
                    lit_len[i] = 9;
                }
                for (; i < 280; i++) {
                    lit_len[i] = 7;
                }
                for (; i < 288; i++) {
                    lit_len[i] = 8;
                }
                for (i = 0; i < 32; i++) {
                    dist_len[i] = 5;
                }
                nlit = 288;
                ndist = 32;
            } else {
                static const uint8_t order[19] = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
                };
                uint8_t lengths[320];
                Huffman cl;
                int hlit, hdist, hclen, total, used;

                hlit = get_bits(&br, 5);
                hdist = get_bits(&br, 5);
                hclen = get_bits(&br, 4);
                if (hlit < 0 || hdist < 0 || hclen < 0) {
                    return 0;
                }
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) {
                    return 0;
                }
                memset(lengths, 0, sizeof(lengths));
                for (i = 0; i < hclen; i++) {
                    int v = get_bits(&br, 3);
                    if (v < 0) {
                        return 0;
                    }
                    lengths[order[i]] = (uint8_t) v;
                }
                huffman_build(&cl, lengths, 19);
                total = hlit + hdist;
                used = 0;
                while (used < total) {
                    int sym = huffman_decode(&cl, &br);
                    int repeat, value;

                    if (sym < 0) {
                        return 0;
                    }
                    if (sym < 16) {
                        lengths[used++] = (uint8_t) sym;
                    } else {
                        if (sym == 16) {
                            int v;
                            if (used == 0) {
                                return 0;
                            }
                            value = lengths[used - 1];
                            v = get_bits(&br, 2);
                            if (v < 0) {
                                return 0;
                            }
                            repeat = v + 3;
                        } else if (sym == 17) {
                            int v = get_bits(&br, 3);
                            if (v < 0) {
                                return 0;
                            }
                            value = 0;
                            repeat = v + 3;
                        } else {
                            int v = get_bits(&br, 7);
                            if (v < 0) {
                                return 0;
                            }
                            value = 0;
                            repeat = v + 11;
                        }
                        if (used + repeat > total) {
                            return 0;
                        }
                        while (repeat-- > 0) {
                            lengths[used++] = (uint8_t) value;
                        }
                    }
                }
                nlit = hlit;
                ndist = hdist;
                memcpy(lit_len, lengths, (size_t) nlit);
                memcpy(dist_len, lengths + nlit, (size_t) ndist);
            }
            huffman_build(&lit, lit_len, nlit);
            huffman_build(&dist, dist_len, ndist);
            for (;;) {
                int sym = huffman_decode(&lit, &br);

                if (sym < 0) {
                    return 0;
                }
                if (sym < 256) {
                    if (out >= dst_size) {
                        return 0;
                    }
                    dst[out++] = (uint8_t) sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    int di, dsym, extra;
                    size_t len, d;

                    if (li < 0 || li >= 29) {
                        return 0;
                    }
                    len = len_base[li];
                    extra = len_extra[li];
                    if (extra != 0) {
                        int v = get_bits(&br, extra);
                        if (v < 0) {
                            return 0;
                        }
                        len += (size_t) v;
                    }
                    dsym = huffman_decode(&dist, &br);
                    if (dsym < 0 || dsym >= 30) {
                        return 0;
                    }
                    d = dist_base[dsym];
                    extra = dist_extra[dsym];
                    if (extra != 0) {
                        int v = get_bits(&br, extra);
                        if (v < 0) {
                            return 0;
                        }
                        d += (size_t) v;
                    }
                    if (d == 0 || d > out || len > dst_size - out) {
                        return 0;
                    }
                    for (di = 0; di < (int) len; di++) {
                        dst[out] = dst[out - d];
                        out++;
                    }
                }
            }
        } else {
            return 0;
        }
    }
    return out;
}

static int paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;

    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

static void set_error(char* err, size_t err_size, const char* text)
{
    if (err != NULL && err_size != 0) {
        snprintf(err, err_size, "%s", text);
    }
}

bool ps3_png_decode_rgba(const uint8_t* data, size_t size, uint8_t** pixels, uint32_t* width,
                         uint32_t* height, char* err, size_t err_size)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint32_t w = 0, h = 0;
    int depth = 0, color = -1;
    uint8_t palette[768];
    int palette_len = 0;
    uint8_t trns[256];
    int trns_len = 0;
    uint8_t* idat = NULL;
    size_t idat_len = 0, idat_cap = 0;
    size_t at = 8;
    int channels, bits, stride, bpp, y, x;
    size_t raw_size;
    uint8_t* raw = NULL;
    uint8_t* out = NULL;
    size_t got;

    if (pixels == NULL || width == NULL || height == NULL) {
        return false;
    }
    *pixels = NULL;
    *width = 0;
    *height = 0;
    if (size < 8 || memcmp(data, sig, 8) != 0) {
        set_error(err, err_size, "not a PNG file");
        return false;
    }
    while (at + 12 <= size) {
        uint32_t chunk_len = rd32(data + at);
        const uint8_t* type = data + at + 4;
        const uint8_t* body = data + at + 8;

        if ((size_t) chunk_len > size - at - 12) {
            set_error(err, err_size, "cut PNG chunk");
            goto fail;
        }
        if (memcmp(type, "IHDR", 4) == 0) {
            if (chunk_len < 13) {
                set_error(err, err_size, "bad IHDR");
                goto fail;
            }
            w = rd32(body);
            h = rd32(body + 4);
            depth = body[8];
            color = body[9];
            if (body[10] != 0 || body[11] != 0 || body[12] != 0) {
                set_error(err, err_size, "unsupported PNG type");
                goto fail;
            }
        } else if (memcmp(type, "PLTE", 4) == 0) {
            palette_len = chunk_len > 768 ? 768 : (int) chunk_len;
            memcpy(palette, body, (size_t) palette_len);
        } else if (memcmp(type, "tRNS", 4) == 0) {
            trns_len = chunk_len > 256 ? 256 : (int) chunk_len;
            memcpy(trns, body, (size_t) trns_len);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (chunk_len > 0x1000000) {
                set_error(err, err_size, "PNG chunk too large");
                goto fail;
            }
            if (idat_len + chunk_len > idat_cap) {
                size_t cap = idat_cap == 0 ? 4096 : idat_cap;
                uint8_t* grown;

                while (cap < idat_len + chunk_len) {
                    cap *= 2;
                }
                grown = realloc(idat, cap);
                if (grown == NULL) {
                    set_error(err, err_size, "out of memory");
                    goto fail;
                }
                idat = grown;
                idat_cap = cap;
            }
            memcpy(idat + idat_len, body, chunk_len);
            idat_len += chunk_len;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        at += 12 + (size_t) chunk_len;
    }
    if (w == 0 || h == 0 || w > 2048 || h > 2048 || w * h > 1024 * 1024) {
        set_error(err, err_size, "bad PNG size");
        goto fail;
    }
    switch (color) {
    case 0:
        channels = 1;
        if (depth != 8) {
            set_error(err, err_size, "unsupported grayscale depth");
            goto fail;
        }
        break;
    case 2:
        channels = 3;
        if (depth != 8) {
            set_error(err, err_size, "unsupported RGB depth");
            goto fail;
        }
        break;
    case 3:
        channels = 1;
        if (depth != 8 && depth != 4 && depth != 2 && depth != 1) {
            set_error(err, err_size, "unsupported palette depth");
            goto fail;
        }
        if (palette_len < 3) {
            set_error(err, err_size, "PNG has no palette");
            goto fail;
        }
        break;
    case 4:
        channels = 2;
        if (depth != 8) {
            set_error(err, err_size, "unsupported gray alpha depth");
            goto fail;
        }
        break;
    case 6:
        channels = 4;
        if (depth != 8) {
            set_error(err, err_size, "unsupported RGBA depth");
            goto fail;
        }
        break;
    default:
        set_error(err, err_size, "unsupported PNG color type");
        goto fail;
    }
    if (idat == NULL || idat_len < 2 || (idat[0] & 0x0F) != 8) {
        set_error(err, err_size, "bad PNG compression");
        goto fail;
    }
    bits = channels * depth;
    stride = ((int) w * bits + 7) / 8;
    bpp = (bits + 7) / 8;
    raw_size = (size_t) (stride + 1) * h;
    raw = malloc(raw_size);
    if (raw == NULL) {
        set_error(err, err_size, "out of memory");
        goto fail;
    }
    got = inflate_raw(idat + 2, idat_len - 2, raw, raw_size);
    if (got != raw_size) {
        set_error(err, err_size, "bad PNG image data");
        goto fail;
    }
    for (y = 0; y < (int) h; y++) {
        uint8_t* row = raw + (size_t) y * (stride + 1) + 1;
        uint8_t* prev = y == 0 ? NULL : raw + (size_t) (y - 1) * (stride + 1) + 1;
        int filter = raw[(size_t) y * (stride + 1)];

        for (x = 0; x < stride; x++) {
            int a = x >= bpp ? row[x - bpp] : 0;
            int b = prev != NULL ? prev[x] : 0;
            int c = prev != NULL && x >= bpp ? prev[x - bpp] : 0;

            switch (filter) {
            case 0:
                break;
            case 1:
                row[x] = (uint8_t) (row[x] + a);
                break;
            case 2:
                row[x] = (uint8_t) (row[x] + b);
                break;
            case 3:
                row[x] = (uint8_t) (row[x] + ((a + b) >> 1));
                break;
            case 4:
                row[x] = (uint8_t) (row[x] + paeth(a, b, c));
                break;
            default:
                set_error(err, err_size, "bad PNG filter");
                goto fail;
            }
        }
    }
    out = malloc((size_t) w * h * 4);
    if (out == NULL) {
        set_error(err, err_size, "out of memory");
        goto fail;
    }
    for (y = 0; y < (int) h; y++) {
        const uint8_t* row = raw + (size_t) y * (stride + 1) + 1;
        uint8_t* dst = out + (size_t) y * w * 4;

        for (x = 0; x < (int) w; x++) {
            uint8_t* p = dst + (size_t) x * 4;

            if (color == 3) {
                int idx;

                if (depth == 8) {
                    idx = row[x];
                } else {
                    int per = 8 / depth;
                    int shift = 8 - depth * (x % per + 1);
                    idx = (row[x / per] >> shift) & ((1 << depth) - 1);
                }
                if (idx * 3 + 2 >= palette_len) {
                    p[0] = p[1] = p[2] = 0;
                    p[3] = 255;
                } else {
                    p[0] = palette[idx * 3];
                    p[1] = palette[idx * 3 + 1];
                    p[2] = palette[idx * 3 + 2];
                    p[3] = idx < trns_len ? trns[idx] : 255;
                }
            } else if (color == 0 || color == 4) {
                p[0] = p[1] = p[2] = row[x * channels];
                p[3] = color == 4 ? row[x * channels + 1] : 255;
            } else {
                p[0] = row[x * channels];
                p[1] = row[x * channels + 1];
                p[2] = row[x * channels + 2];
                p[3] = color == 6 ? row[x * channels + 3] : 255;
            }
        }
    }
    free(raw);
    free(idat);
    *pixels = out;
    *width = w;
    *height = h;
    return true;

fail:
    free(raw);
    free(idat);
    free(out);
    return false;
}

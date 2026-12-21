// CSP/STC texture encoder (RGB5A3 palette, C8/C4 tiled images) and HSD archive
// texture animation patcher. The slot order comes from mn/forward.h and the costume
// strings; the animation frame for a slot is hud + 30 * color.
#include "tex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "png.h"

#define BLOCK_HEADER 0x20
#define CSP_WIDTH 136
#define CSP_HEIGHT 188
#define CSP_FMT 9
#define CSP_IMAGE_BYTES 25568
#define CSP_PALETTE_BYTES 512
#define STC_WIDTH 24
#define STC_HEIGHT 24
#define STC_FMT 8
#define STC_IMAGE_BYTES 288
#define STC_PALETTE_BYTES 32
#define MAX_FRAME 256

typedef struct Selector {
    const char* family;
    const char* colors[6];
    int count;
} Selector;

// HUD column order, then costume color code order.
static const Selector selectors[] = {
    { "Ca", { "Nr", "Gy", "Re", "Wh", "Gr", "Bu" }, 6 },
    { "Dk", { "Nr", "Bk", "Re", "Bu", "Gr" }, 5 },
    { "Fx", { "Nr", "Or", "La", "Gr" }, 4 },
    { "Gw", { "Nr", "Nr", "Nr", "Nr" }, 4 },
    { "Kb", { "Nr", "Ye", "Bu", "Re", "Gr", "Wh" }, 6 },
    { "Kp", { "Nr", "Re", "Bu", "Bk" }, 4 },
    { "Lk", { "Nr", "Re", "Bu", "Bk", "Wh" }, 5 },
    { "Lg", { "Nr", "Wh", "Aq", "Pi" }, 4 },
    { "Mr", { "Nr", "Ye", "Bk", "Bu", "Gr" }, 5 },
    { "Ms", { "Nr", "Re", "Gr", "Bk", "Wh" }, 5 },
    { "Mt", { "Nr", "Re", "Bu", "Gr" }, 4 },
    { "Ns", { "Nr", "Ye", "Bu", "Gr" }, 4 },
    { "Pe", { "Nr", "Ye", "Wh", "Bu", "Gr" }, 5 },
    { "Pk", { "Nr", "Re", "Bu", "Gr" }, 4 },
    { "Pp", { "Nr", "Gr", "Or", "Re" }, 4 },
    { "Pr", { "Nr", "Re", "Bu", "Gr", "Ye" }, 5 },
    { "Ss", { "Nr", "Pi", "Bk", "Gr", "La" }, 5 },
    { "Ys", { "Nr", "Re", "Bu", "Ye", "Pi", "Aq" }, 6 },
    { "Zd", { "Nr", "Re", "Bu", "Gr", "Wh" }, 5 },
    { "Fc", { "Nr", "Re", "Bu", "Gr" }, 4 },
    { "Cl", { "Nr", "Re", "Bu", "Wh", "Bk" }, 5 },
    { "Dr", { "Nr", "Re", "Bu", "Gr", "Bk" }, 5 },
    { "Fe", { "Nr", "Re", "Bu", "Gr", "Ye" }, 5 },
    { "Pc", { "Nr", "Re", "Bu", "Gr" }, 4 },
    { "Gn", { "Nr", "Re", "Bu", "Gr", "La" }, 5 },
};
#define SELECTOR_COUNT ((int) (sizeof(selectors) / sizeof(selectors[0])))

// Sheik shares Zelda's portrait slot but has her own stock icon column.
static const char* const sheik_colors[] = { "Nr", "Re", "Bu", "Gr", "Wh" };
#define SHEIK_STOCK_COLUMN 25
#define SHEIK_COLOR_COUNT 5

static uint32_t be16(const uint8_t* p)
{
    return (uint32_t) p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t* p)
{
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static const char* base_name(const char* name)
{
    const char* slash = name != NULL ? strrchr(name, '/') : NULL;

    return slash != NULL ? slash + 1 : name;
}

// Reads "PlXXYY" from a costume file name. Tells whether the extension is .dat or .usd.
static bool costume_parts(const char* name, char family[3], char color[3])
{
    const char* base = base_name(name);
    size_t len = strlen(base);
    const char* ext = strrchr(base, '.');

    if (base == NULL || len != 10 || ext == NULL || ext != base + 6 ||
        (strcasecmp(ext, ".dat") != 0 && strcasecmp(ext, ".usd") != 0)) {
        return false;
    }
    if ((base[0] != 'P' && base[0] != 'p') || (base[1] != 'l' && base[1] != 'L')) {
        return false;
    }
    family[0] = (char) (base[2] >= 'a' && base[2] <= 'z' ? base[2] - 32 : base[2]);
    family[1] = (char) (base[3] >= 'a' && base[3] <= 'z' ? base[3] - 32 : base[3]);
    color[0] = (char) (base[4] >= 'a' && base[4] <= 'z' ? base[4] - 32 : base[4]);
    color[1] = (char) (base[5] >= 'a' && base[5] <= 'z' ? base[5] - 32 : base[5]);
    family[2] = '\0';
    color[2] = '\0';
    // Only letters belong here (PlMrGr, not PlMrAJ).
    {
        int i;

        for (i = 0; i < 2; i++) {
            if (family[i] < 'A' || family[i] > 'Z') {
                return false;
            }
            if (color[i] < 'A' || color[i] > 'Z') {
                return false;
            }
        }
    }
    return true;
}

// Nana uses Popo's selector cells with a different costume order.
static void map_nana(char family[3], char color[3])
{
    if (strcasecmp(family, "Nn") != 0) {
        return;
    }
    family[0] = 'P';
    family[1] = 'p';
    if (strcasecmp(color, "Nr") == 0) {
        strcpy(color, "Nr");
    } else if (strcasecmp(color, "Ye") == 0) {
        strcpy(color, "Gr");
    } else if (strcasecmp(color, "Aq") == 0) {
        strcpy(color, "Or");
    } else if (strcasecmp(color, "Wh") == 0) {
        strcpy(color, "Re");
    }
}

bool ps3_tex_costume_valid(const char* name)
{
    char family[3], color[3];
    int i, k;

    if (!costume_parts(name, family, color)) {
        return false;
    }
    map_nana(family, color);
    for (i = 0; i < SELECTOR_COUNT; i++) {
        if (strcasecmp(selectors[i].family, family) != 0) {
            continue;
        }
        for (k = 0; k < selectors[i].count; k++) {
            if (strcasecmp(selectors[i].colors[k], color) == 0) {
                return true;
            }
        }
        return false;
    }
    if (strcasecmp(family, "Sk") == 0) {
        for (k = 0; k < SHEIK_COLOR_COUNT; k++) {
            if (strcasecmp(sheik_colors[k], color) == 0) {
                return true;
            }
        }
    }
    return false;
}

// Fills frames[] with the animation frames of this costume's selector cell.
static int costume_frames(const char* name, bool stock, int* frames)
{
    char family[3], color[3];
    int i, k, n = 0;

    if (!costume_parts(name, family, color)) {
        return 0;
    }
    map_nana(family, color);
    if (stock && strcasecmp(family, "Sk") == 0) {
        for (k = 0; k < SHEIK_COLOR_COUNT; k++) {
            if (strcasecmp(sheik_colors[k], color) == 0) {
                int frame = SHEIK_STOCK_COLUMN + 30 * k;
                if (frame < MAX_FRAME) {
                    frames[n++] = frame;
                }
            }
        }
        return n;
    }
    if (!stock && strcasecmp(family, "Sk") == 0) {
        family[0] = 'Z';
        family[1] = 'd';
    }
    for (i = 0; i < SELECTOR_COUNT; i++) {
        if (strcasecmp(selectors[i].family, family) != 0) {
            continue;
        }
        for (k = 0; k < selectors[i].count; k++) {
            if (strcasecmp(selectors[i].colors[k], color) == 0) {
                int frame = i + 30 * k;
                if (frame < MAX_FRAME) {
                    frames[n++] = frame;
                }
            }
        }
        break;
    }
    return n;
}

bool ps3_tex_archive_name(const char* filename, bool* portraits, bool* stocks)
{
    const char* base = base_name(filename);
    char name[32];
    size_t len = 0;

    if (base == NULL) {
        return false;
    }
    while (base[len] != '\0' && base[len] != '.' && len + 1 < sizeof(name)) {
        name[len] = base[len];
        len++;
    }
    name[len] = '\0';
    if (strcasecmp(name, "MnSlChr") == 0) {
        *portraits = true;
        *stocks = true;
        return true;
    }
    if (strcasecmp(name, "IfAll") == 0 || strcasecmp(name, "GmRst") == 0 ||
        strcasecmp(name, "GmTou3p") == 0) {
        *portraits = false;
        *stocks = true;
        return true;
    }
    return false;
}

static uint16_t encode_rgb5a3(const uint8_t* c)
{
    if (c[3] >= 224) {
        return (uint16_t) (0x8000 | (c[0] >> 3) << 10 | (c[1] >> 3) << 5 | (c[2] >> 3));
    }
    return (uint16_t) ((c[3] >> 5) << 12 | (c[0] >> 4) << 8 | (c[1] >> 4) << 4 | (c[2] >> 4));
}

static void decode_rgb5a3(uint16_t v, uint8_t* c)
{
    if (v & 0x8000) {
        c[0] = (uint8_t) (((v >> 10) & 31) * 8);
        c[1] = (uint8_t) (((v >> 5) & 31) * 8);
        c[2] = (uint8_t) ((v & 31) * 8);
        c[3] = 255;
    } else {
        c[0] = (uint8_t) (((v >> 8) & 15) * 17);
        c[1] = (uint8_t) (((v >> 4) & 15) * 17);
        c[2] = (uint8_t) ((v & 15) * 17);
        c[3] = (uint8_t) (((v >> 12) & 7) * 32);
    }
}

typedef struct QBin {
    uint16_t enc;
    uint32_t count;
    uint8_t rgba[4];
} QBin;

typedef struct QBox {
    int start;
    int end;
    int score;
    int channel;
} QBox;

static void box_score(QBox* box, const int* order, const QBin* bins)
{
    int lo[4], hi[4];
    long total = 0;
    int i, c, best = 0;

    for (c = 0; c < 4; c++) {
        lo[c] = 256;
        hi[c] = -1;
    }
    for (i = box->start; i < box->end; i++) {
        const QBin* b = &bins[order[i]];

        total += b->count;
        for (c = 0; c < 4; c++) {
            if (b->rgba[c] < lo[c]) {
                lo[c] = b->rgba[c];
            }
            if (b->rgba[c] > hi[c]) {
                hi[c] = b->rgba[c];
            }
        }
    }
    for (c = 1; c < 4; c++) {
        if (hi[c] - lo[c] > hi[best] - lo[best]) {
            best = c;
        }
    }
    box->channel = best;
    box->score = (int) ((hi[best] - lo[best]) * total);
}

static void sift_bins(int* a, int root, int end, const QBin* bins, int channel)
{
    while (root * 2 + 1 <= end) {
        int child = root * 2 + 1;

        if (child + 1 <= end &&
            bins[a[child + 1]].rgba[channel] > bins[a[child]].rgba[channel]) {
            child++;
        }
        if (bins[a[root]].rgba[channel] < bins[a[child]].rgba[channel]) {
            int t = a[root];
            a[root] = a[child];
            a[child] = t;
            root = child;
        } else {
            return;
        }
    }
}

// Sorts order[lo..hi) by one RGBA channel (heap sort).
static void sort_bins(int* a, int lo, int hi, const QBin* bins, int channel)
{
    int n = hi - lo;
    int start, end;

    if (n < 2) {
        return;
    }
    for (start = n / 2 - 1; start >= 0; start--) {
        sift_bins(a + lo, start, n - 1, bins, channel);
    }
    for (end = n - 1; end > 0; end--) {
        int t = a[lo];
        a[lo] = a[lo + end];
        a[lo + end] = t;
        sift_bins(a + lo, 0, end - 1, bins, channel);
    }
}

static int color_distance(const uint8_t* a, const uint8_t* b)
{
    int dr = a[0] - b[0];
    int dg = a[1] - b[1];
    int db = a[2] - b[2];
    int da = a[3] - b[3];

    return dr * dr + dg * dg + db * db + 3 * da * da;
}

// Quantizes RGBA pixels to limit RGB5A3 palette colors and writes the palette indices.
static bool quantize(const uint8_t* rgba, uint32_t pixels, int limit, uint8_t* indices,
                     uint8_t* palette_bytes)
{
    uint32_t* counts = NULL;
    uint16_t* used = NULL;
    uint16_t* map = NULL;
    QBin* bins = NULL;
    uint16_t palette[256];
    int nused = 0, ncolors = 0;
    uint32_t i;
    bool ok = false;

    counts = calloc(65536, sizeof(uint32_t));
    used = malloc(65536 * sizeof(uint16_t));
    map = calloc(65536, sizeof(uint16_t));
    if (counts == NULL || used == NULL || map == NULL) {
        goto done;
    }
    for (i = 0; i < pixels; i++) {
        uint16_t e = encode_rgb5a3(rgba + (size_t) i * 4);
        if (counts[e]++ == 0) {
            used[nused++] = e;
        }
    }
    if (nused == 0) {
        goto done;
    }
    bins = malloc((size_t) nused * sizeof(QBin));
    if (bins == NULL) {
        goto done;
    }
    for (i = 0; i < (uint32_t) nused; i++) {
        bins[i].enc = used[i];
        bins[i].count = counts[used[i]];
        decode_rgb5a3(used[i], bins[i].rgba);
    }
    memset(palette, 0, sizeof(palette));
    if (nused <= limit) {
        for (i = 0; i < (uint32_t) nused; i++) {
            palette[i] = bins[i].enc;
            map[bins[i].enc] = (uint16_t) i;
        }
        ncolors = nused;
    } else {
        int* order = malloc((size_t) nused * sizeof(int));
        QBox* boxes = malloc((size_t) limit * sizeof(QBox));
        int nboxes = 1;
        int b;

        if (order == NULL || boxes == NULL) {
            free(order);
            free(boxes);
            goto done;
        }
        for (i = 0; i < (uint32_t) nused; i++) {
            order[i] = (int) i;
        }
        boxes[0].start = 0;
        boxes[0].end = nused;
        box_score(&boxes[0], order, bins);
        while (nboxes < limit) {
            int best = -1, best_score = -1;

            for (b = 0; b < nboxes; b++) {
                if (boxes[b].end - boxes[b].start > 1 && boxes[b].score > best_score) {
                    best = b;
                    best_score = boxes[b].score;
                }
            }
            if (best < 0) {
                break;
            }
            {
                QBox* box = &boxes[best];
                int start = box->start, end = box->end, channel = box->channel;
                long total = 0, acc = 0;
                int split, k;

                sort_bins(order, start, end, bins, channel);
                for (k = start; k < end; k++) {
                    total += bins[order[k]].count;
                }
                split = end - 1;
                for (k = start; k < end - 1; k++) {
                    acc += bins[order[k]].count;
                    if (acc * 2 >= total) {
                        split = k + 1;
                        break;
                    }
                }
                if (split <= start) {
                    split = start + 1;
                }
                if (split >= end) {
                    split = end - 1;
                }
                box->end = split;
                box_score(box, order, bins);
                boxes[nboxes].start = split;
                boxes[nboxes].end = end;
                box_score(&boxes[nboxes], order, bins);
                nboxes++;
            }
        }
        for (b = 0; b < nboxes; b++) {
            uint8_t avg[4];
            long total = 0;
            long sum[4] = { 0, 0, 0, 0 };
            int k, c;

            for (k = boxes[b].start; k < boxes[b].end; k++) {
                const QBin* bin = &bins[order[k]];
                total += bin->count;
                for (c = 0; c < 4; c++) {
                    sum[c] += (long) bin->rgba[c] * bin->count;
                }
            }
            if (total == 0) {
                total = 1;
            }
            for (c = 0; c < 4; c++) {
                long v = sum[c] / total;
                avg[c] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
            }
            palette[b] = encode_rgb5a3(avg);
        }
        ncolors = nboxes;
        {
            uint8_t decoded[256][4];

            for (b = 0; b < ncolors; b++) {
                decode_rgb5a3(palette[b], decoded[b]);
            }
            for (i = 0; i < (uint32_t) nused; i++) {
                int best = 0, best_dist = color_distance(bins[i].rgba, decoded[0]);

                for (b = 1; b < ncolors; b++) {
                    int d = color_distance(bins[i].rgba, decoded[b]);
                    if (d < best_dist) {
                        best_dist = d;
                        best = b;
                    }
                }
                map[bins[i].enc] = (uint16_t) best;
            }
        }
        free(order);
        free(boxes);
    }
    for (i = 0; i < pixels; i++) {
        uint16_t e = encode_rgb5a3(rgba + (size_t) i * 4);
        indices[i] = (uint8_t) map[e];
    }
    for (i = 0; i < (uint32_t) limit; i++) {
        uint16_t v = i < (uint32_t) ncolors ? palette[i] : 0;
        palette_bytes[i * 2] = (uint8_t) (v >> 8);
        palette_bytes[i * 2 + 1] = (uint8_t) v;
    }
    ok = true;

done:
    free(counts);
    free(used);
    free(map);
    free(bins);
    return ok;
}

static void tile_c8(const uint8_t* indices, int width, int height, uint8_t* out)
{
    int bx, by, x, y;
    int at = 0;

    for (by = 0; by < height; by += 4) {
        for (bx = 0; bx < width; bx += 8) {
            for (y = by; y < by + 4; y++) {
                for (x = bx; x < bx + 8; x++) {
                    out[at++] = y < height && x < width ? indices[y * width + x] : 0;
                }
            }
        }
    }
}

static void tile_c4(const uint8_t* indices, int width, int height, uint8_t* out)
{
    int bx, by, x, y;
    int at = 0;

    for (by = 0; by < height; by += 8) {
        for (bx = 0; bx < width; bx += 8) {
            for (y = by; y < by + 8; y++) {
                for (x = bx; x < bx + 8; x += 2) {
                    int hi = y < height && x < width ? indices[y * width + x] : 0;
                    int lo = y < height && x + 1 < width ? indices[y * width + x + 1] : 0;
                    out[at++] = (uint8_t) (((hi & 15) << 4) | (lo & 15));
                }
            }
        }
    }
}

static void set_error(char* err, size_t err_size, const char* text)
{
    if (err != NULL && err_size != 0) {
        snprintf(err, err_size, "%s", text);
    }
}

bool ps3_tex_encode_png(const uint8_t* png, size_t png_size, bool stock, uint8_t** image,
                        uint32_t* image_size, uint8_t** palette, uint32_t* palette_size,
                        char* err, size_t err_size)
{
    uint8_t* rgba = NULL;
    uint8_t* indices = NULL;
    uint8_t* out_image = NULL;
    uint8_t* out_palette = NULL;
    uint32_t w = 0, h = 0;
    int limit, want_w = stock ? STC_WIDTH : CSP_WIDTH;
    int want_h = stock ? STC_HEIGHT : CSP_HEIGHT;
    uint32_t image_bytes = stock ? STC_IMAGE_BYTES : CSP_IMAGE_BYTES;
    uint32_t palette_bytes = stock ? STC_PALETTE_BYTES : CSP_PALETTE_BYTES;

    if (image == NULL || palette == NULL) {
        return false;
    }
    *image = NULL;
    *palette = NULL;
    if (!ps3_png_decode_rgba(png, png_size, &rgba, &w, &h, err, err_size)) {
        return false;
    }
    if ((int) w != want_w || (int) h != want_h) {
        char text[64];

        snprintf(text, sizeof(text), "wrong size %ux%u, expected %dx%d", w, h, want_w, want_h);
        set_error(err, err_size, text);
        free(rgba);
        return false;
    }
    limit = stock ? 16 : 256;
    indices = malloc((size_t) w * h);
    out_image = malloc(image_bytes);
    out_palette = malloc(palette_bytes);
    if (indices == NULL || out_image == NULL || out_palette == NULL) {
        set_error(err, err_size, "out of memory");
        goto fail;
    }
    if (!quantize(rgba, w * h, limit, indices, out_palette)) {
        set_error(err, err_size, "out of memory");
        goto fail;
    }
    if (stock) {
        tile_c4(indices, (int) w, (int) h, out_image);
    } else {
        tile_c8(indices, (int) w, (int) h, out_image);
    }
    free(rgba);
    free(indices);
    *image = out_image;
    *image_size = image_bytes;
    *palette = out_palette;
    *palette_size = palette_bytes;
    return true;

fail:
    free(rgba);
    free(indices);
    free(out_image);
    free(out_palette);
    return false;
}

static bool data_has(uint32_t data_size, uint32_t at, uint32_t n)
{
    return at <= data_size && n <= data_size - at;
}

static int cmp_u32(const void* a, const void* b)
{
    uint32_t x = *(const uint32_t*) a;
    uint32_t y = *(const uint32_t*) b;

    return x < y ? -1 : x > y ? 1 : 0;
}

static bool reloc_has(const uint32_t* reloc, uint32_t n, uint32_t value)
{
    return bsearch(&value, reloc, n, sizeof(uint32_t), cmp_u32) != NULL;
}

typedef struct Key {
    int frame;
    int value;
} Key;

// Reads the constant keys of an HSD_FObjDesc track into keys[]. Returns the key count, or -1.
static int read_keys(const uint8_t* block, uint32_t data_size, uint32_t fobj, Key* keys, int max_keys)
{
    static const int sizes[5] = { 4, 2, 2, 1, 1 };
    uint32_t length, at, end;
    uint32_t value_format, slope_format;
    int kind, value_size, slope_size, frame = 0, count = 0;
    unsigned int shift_scale;

    if (!data_has(data_size, fobj, 0x14)) {
        return -1;
    }
    length = be32(block + fobj + 4);
    value_format = block[fobj + 0xD];
    slope_format = block[fobj + 0xE];
    at = be32(block + fobj + 0x10);
    if (length == 0 || at > data_size || length > data_size - at) {
        return -1;
    }
    end = at + length;
    kind = (int) (value_format >> 5);
    if (kind < 0 || kind > 4) {
        return -1;
    }
    value_size = sizes[kind];
    if ((slope_format >> 5) > 4) {
        return -1;
    }
    slope_size = sizes[slope_format >> 5];
    shift_scale = value_format & 31;
    while (at < end) {
        uint8_t byte;
        int opcode, repeat, k, value = 0;
        bool has_value = false;
        unsigned int count_bits, shift;

        byte = block[at++];
        opcode = byte & 0xF;
        count_bits = (unsigned int) (byte >> 4) & 7;
        shift = 3;
        while (byte & 0x80) {
            if (at >= end) {
                return -1;
            }
            byte = block[at++];
            count_bits |= (unsigned int) (byte & 0x7F) << shift;
            shift += 7;
            if (shift > 25) {
                return -1;
            }
        }
        repeat = (int) count_bits + 1;
        for (k = 0; k < repeat; k++) {
            if (opcode == 1 || opcode == 2 || opcode == 3 || opcode == 4 || opcode == 6) {
                uint32_t raw;
                int i;

                if (at + (uint32_t) value_size > end) {
                    return -1;
                }
                raw = 0;
                for (i = 0; i < value_size; i++) {
                    raw |= (uint32_t) block[at + i] << (8 * i);
                }
                at += (uint32_t) value_size;
                if (kind == 0) {
                    float f;
                    memcpy(&f, &raw, 4);
                    value = (int) f;
                } else {
                    double d;
                    if (kind == 1) {
                        int16_t v = (int16_t) (uint16_t) raw;
                        d = v;
                    } else if (kind == 2) {
                        d = (uint16_t) raw;
                    } else if (kind == 3) {
                        int8_t v = (int8_t) (uint8_t) raw;
                        d = v;
                    } else {
                        d = (uint8_t) raw;
                    }
                    if (shift_scale <= 31) {
                        d /= (double) (1ULL << shift_scale);
                    }
                    value = (int) d;
                }
                has_value = true;
            }
            if ((opcode == 4 || opcode == 5) && at + (uint32_t) slope_size <= end) {
                at += (uint32_t) slope_size;
            }
            {
                uint32_t wait = 0;
                unsigned int wshift = 0;

                for (;;) {
                    uint8_t b;
                    if (at >= end) {
                        return -1;
                    }
                    b = block[at++];
                    wait |= (uint32_t) (b & 0x7F) << wshift;
                    wshift += 7;
                    if (!(b & 0x80)) {
                        break;
                    }
                    if (wshift > 28) {
                        return -1;
                    }
                }
                if (has_value) {
                    if (count >= max_keys) {
                        return -1;
                    }
                    keys[count].frame = frame;
                    keys[count].value = value;
                    count++;
                }
                if (frame > 0x100000) {
                    return -1;
                }
                frame += (int) wait;
            }
        }
    }
    return count;
}

int ps3_tex_apply(uint8_t* file, size_t size, bool portraits, bool stocks,
                  const Ps3TexPatch* patches, int count)
{
    const Ps3TexPatch* want_portrait[MAX_FRAME];
    const Ps3TexPatch* want_stock[MAX_FRAME];
    uint32_t* reloc = NULL;
    Key* keys = NULL;
    uint32_t data_size, nreloc, i;
    const uint8_t* block;
    int applied = 0;
    bool any_portrait = false, any_stock = false;

    if (file == NULL || patches == NULL || count <= 0 || size < BLOCK_HEADER) {
        return 0;
    }
    memset(want_portrait, 0, sizeof(want_portrait));
    memset(want_stock, 0, sizeof(want_stock));
    for (i = 0; i < (uint32_t) count; i++) {
        int frames[8], n, k;
        const Ps3TexPatch* p = &patches[i];

        if (p->image == NULL || p->palette == NULL || p->target == NULL) {
            continue;
        }
        if (p->stock) {
            if (!stocks || p->image_size != STC_IMAGE_BYTES || p->palette_size != STC_PALETTE_BYTES) {
                continue;
            }
            n = costume_frames(p->target, true, frames);
            for (k = 0; k < n; k++) {
                want_stock[frames[k]] = p;
                any_stock = true;
            }
        } else {
            if (!portraits || p->image_size != CSP_IMAGE_BYTES || p->palette_size != CSP_PALETTE_BYTES) {
                continue;
            }
            n = costume_frames(p->target, false, frames);
            for (k = 0; k < n; k++) {
                want_portrait[frames[k]] = p;
                any_portrait = true;
            }
        }
    }
    if (!any_portrait && !any_stock) {
        return 0;
    }
    data_size = be32(file + 4);
    nreloc = be32(file + 8);
    if (data_size > size - BLOCK_HEADER || nreloc > (size - BLOCK_HEADER - data_size) / 4) {
        return 0;
    }
    block = file + BLOCK_HEADER;
    reloc = malloc((size_t) nreloc * sizeof(uint32_t));
    keys = malloc(1024 * sizeof(Key));
    if (reloc == NULL || keys == NULL) {
        free(reloc);
        free(keys);
        return 0;
    }
    for (i = 0; i < nreloc; i++) {
        reloc[i] = be32(file + BLOCK_HEADER + data_size + i * 4);
    }
    qsort(reloc, nreloc, sizeof(uint32_t), cmp_u32);

    for (i = 0; i < nreloc; i++) {
        uint32_t pointer = reloc[i];
        uint32_t anim, images, palettes, image_count, palette_count;
        int valid_p = 0, valid_s = 0, kind = 0, nkeys, j;
        bool use_portrait, use_stock;

        if (i > 0 && reloc[i - 1] == pointer) {
            continue;
        }
        if (pointer < 0xC) {
            continue;
        }
        anim = pointer - 0xC;
        if (!data_has(data_size, pointer, 12) || !data_has(data_size, anim, 12) ||
            !reloc_has(reloc, nreloc, pointer + 4) || !reloc_has(reloc, nreloc, anim + 8)) {
            continue;
        }
        images = be32(block + pointer);
        palettes = be32(block + pointer + 4);
        image_count = be16(block + pointer + 8);
        palette_count = be16(block + pointer + 10);
        if (image_count < 20 || image_count > 400 || image_count != palette_count) {
            continue;
        }
        if (!data_has(data_size, images, image_count * 4) ||
            !data_has(data_size, palettes, image_count * 4)) {
            continue;
        }
        for (j = 0; j < (int) image_count; j++) {
            uint32_t desc = be32(block + images + (uint32_t) j * 4);
            uint32_t tlut = be32(block + palettes + (uint32_t) j * 4);
            uint32_t pixels, w, h, fmt;

            if (!data_has(data_size, desc, 0x18) || !data_has(data_size, tlut, 0xE)) {
                valid_p = -1;
                break;
            }
            pixels = be32(block + desc);
            w = be16(block + desc + 4);
            h = be16(block + desc + 6);
            fmt = be32(block + desc + 8);
            if (fmt == CSP_FMT && w == CSP_WIDTH && h == CSP_HEIGHT &&
                data_has(data_size, pixels, CSP_IMAGE_BYTES)) {
                valid_p++;
            } else if (fmt == STC_FMT && w == STC_WIDTH && h == STC_HEIGHT &&
                       data_has(data_size, pixels, STC_IMAGE_BYTES)) {
                valid_s++;
            }
        }
        if (valid_p < 0) {
            continue;
        }
        use_portrait = portraits && any_portrait && valid_p * 5 >= (int) image_count * 4;
        use_stock = stocks && any_stock && valid_s * 5 >= (int) image_count * 4;
        if (!use_portrait && !use_stock) {
            continue;
        }
        if (use_portrait && valid_p >= valid_s) {
            kind = 1;
        } else if (use_stock) {
            kind = 2;
        } else {
            kind = 1;
        }
        {
            uint32_t aobj = be32(block + anim + 8);
            uint32_t track, guard = 0;

            if (!data_has(data_size, aobj, 12)) {
                continue;
            }
            track = be32(block + aobj + 8);
            nkeys = -1;
            while (track != 0 && guard++ < 1000) {
                if (!data_has(data_size, track, 0x14)) {
                    nkeys = -1;
                    break;
                }
                if (block[track + 0xC] == 1) {
                    nkeys = read_keys(block, data_size, track, keys, 1024);
                    break;
                }
                track = be32(block + track);
            }
            if (nkeys <= 0) {
                continue;
            }
        }
        // Reject the table if any key points outside its image table.
        for (j = 0; j < nkeys; j++) {
            if (keys[j].value < 0 || (uint32_t) keys[j].value >= image_count) {
                nkeys = -1;
                break;
            }
        }
        if (nkeys < 0) {
            continue;
        }
        for (j = 0; j < nkeys; j++) {
            int frame = keys[j].frame;
            const Ps3TexPatch* p;
            uint32_t index, desc, tlut, pixels, colors, w, h, fmt, image_bytes, palette_bytes;

            if (frame < 0 || frame >= MAX_FRAME) {
                continue;
            }
            p = kind == 1 ? want_portrait[frame] : want_stock[frame];
            if (p == NULL) {
                continue;
            }
            index = (uint32_t) keys[j].value;
            desc = be32(block + images + index * 4);
            tlut = be32(block + palettes + index * 4);
            if (!data_has(data_size, desc, 0x18) || !data_has(data_size, tlut, 0xE)) {
                continue;
            }
            pixels = be32(block + desc);
            w = be16(block + desc + 4);
            h = be16(block + desc + 6);
            fmt = be32(block + desc + 8);
            image_bytes = kind == 1 ? CSP_IMAGE_BYTES : STC_IMAGE_BYTES;
            palette_bytes = kind == 1 ? CSP_PALETTE_BYTES : STC_PALETTE_BYTES;
            if (kind == 1) {
                if (fmt != CSP_FMT || w != CSP_WIDTH || h != CSP_HEIGHT) {
                    continue;
                }
            } else {
                if (fmt != STC_FMT || w != STC_WIDTH || h != STC_HEIGHT) {
                    continue;
                }
            }
            colors = be32(block + tlut);
            if (!data_has(data_size, pixels, image_bytes) ||
                !data_has(data_size, colors, palette_bytes)) {
                continue;
            }
            memcpy(file + BLOCK_HEADER + pixels, p->image, image_bytes);
            memcpy(file + BLOCK_HEADER + colors, p->palette, palette_bytes);
            applied++;
        }
    }
    free(reloc);
    free(keys);
    return applied;
}

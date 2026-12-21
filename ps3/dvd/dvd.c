// The SDK's DVD functions over a disc image or an extracted disc on the HDD or a USB drive.
// A read thread does async reads; the callback waits for ps3_dvd_dispatch, as it waited for the DVD interrupt.
#include "dvd.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <dolphin/dvd.h>
#include <dolphin/os.h>

#include "../os/diag.h"
#include "../os/intr.h"
#include "../os/mem.h"
#include "../os/sync.h"
#include "tex.h"
#include "xdelta.h"

#ifndef PS3_APP_DIR
// Placeholder until the package sets the title ID.
#define PS3_APP_DIR "/dev_hdd0/game/MACE00001/USRDIR"
#endif

#define DISC_MAGIC 0xC2339F3D
#define HEADER_SIZE 0x440
#define FST_ENTRY_SIZE 12
#define CISO_HEADER_SIZE 0x8000
#define CISO_MAP_SIZE (CISO_HEADER_SIZE - 8)
#define CISO_UNUSED 0xFFFFFFFF
#define MAX_PENDING 32
#define MAX_SCAN_DEPTH 3
#define MAX_FST_DEPTH 32
#define PATH_SIZE 512
#define MAX_OVERRIDE_DEPTH 8
#define MAX_USB 8
#define OVERRIDE_DIR PS3_APP_DIR "/mods"
#define MODS_FILE PS3_APP_DIR "/mods.txt"
#define XDELTA_DIR PS3_APP_DIR "/xdelta"
#define XDELTA_FILE PS3_APP_DIR "/xdelta.txt"
#define XDELTA_MARKER PS3_APP_DIR "/xdelta_boot.tmp"

static s32 path_to_entry(const char* path);
static u8* read_whole(const char* path, u32* size);
static bool apply_skin_textures(const char* filename, u8* data, size_t size);

typedef struct Override {
    // Disc entry, or 0 for a file that the disc does not have.
    u32 entry;
    u32 size;
    char name[PATH_SIZE];
    char path[PATH_SIZE];
    // Mod folder and the folder inside it, e.g. "MultiSkin" and "/GreenMario".
    char group[PATH_SIZE];
    char folder[PATH_SIZE];
    // A patch result in memory. When set, path is not used.
    u8* data;
} Override;

// One csp.png or stc.png override and the costume file in the same folder.
typedef struct SkinPng {
    char name[PATH_SIZE];
    char path[PATH_SIZE];
    char target[16];
    bool stock;
    bool tried;
    bool ok;
    u8* image;
    u32 image_size;
    u8* palette;
    u32 palette_size;
} SkinPng;

static struct {
    u32 count;
    u32 capacity;
    SkinPng* items;
} skin_pngs;

// Files in the mod folders replace the disc files with the same path.
// A mod can have its own subfolder: mods/MyMoveset/PlMr.dat replaces /PlMr.dat.
static struct {
    u32 count;
    u32 capacity;
    Override* files;
} overrides;

// One folder in the mods root is one mod. Its state is kept by folder name.
typedef struct Mod {
    char name[PATH_SIZE];
    bool enabled;
    bool present;
} Mod;

static struct {
    u32 count;
    u32 capacity;
    Mod* items;
} mods;

// One xdelta patch file. Its state is kept by file name.
typedef struct XdeltaPatch {
    char name[PATH_SIZE];
    char path[PATH_SIZE];
    bool enabled;
    bool present;
} XdeltaPatch;

static struct {
    u32 count;
    u32 capacity;
    XdeltaPatch* items;
} xpatches;

// Set while a patch tried to apply at boot. The first game frame clears the marker file.
static volatile bool xdelta_marker_active;

_Static_assert(sizeof(DVDDiskID) == 0x20, "DVDDiskID is the first 32 bytes of the disc header");

enum Source {
    SRC_NONE,
    SRC_IMAGE,
    SRC_CISO,
    SRC_FOLDER,
};

static struct {
    enum Source source;
    FILE* image;
    u32 ciso_block_size;
    u32* ciso_map;
    char root[PATH_SIZE];
    u8* fst;
    u32 fst_size;
    u32 entries;
    u32* parent;
    // Folder mode keeps the last file open: devcom reads a file in 512 KB parts.
    FILE* open_file;
    u32 open_entry;
    DVDDiskID id;
} disc;

// Serializes the file position of image and open_file between threads.
static PsMutex io_lock = PS_MUTEX_INIT;

static struct {
    DVDFileInfo* file;
    DVDCallback callback;
    s32 result;
} pending[MAX_PENDING];
static u32 pending_head, pending_tail;
static void (*notify)(void);

// Async reads for the read thread. Read in the call, a callback chain kept the interrupt lock for a whole file.
static struct {
    DVDFileInfo* file;
    void* addr;
    s32 length, offset;
    DVDCallback callback;
} requests[MAX_PENDING];
static u32 req_head, req_tail;
static PsMutex req_lock = PS_MUTEX_INIT;
static PsCond req_cond = PS_COND_INIT;

static u32 be32(const u8* p)
{
    return (u32) p[0] << 24 | (u32) p[1] << 16 | (u32) p[2] << 8 | p[3];
}

static u32 le32(const u8* p)
{
    return (u32) p[3] << 24 | (u32) p[2] << 16 | (u32) p[1] << 8 | p[0];
}

static const u8* entry_at(u32 i)
{
    return disc.fst + i * FST_ENTRY_SIZE;
}

static bool entry_is_dir(u32 i)
{
    return entry_at(i)[0] != 0;
}

static const char* entry_name(u32 i)
{
    return (const char*) disc.fst + disc.entries * FST_ENTRY_SIZE +
           (be32(entry_at(i)) & 0xFFFFFF);
}

// A file's disc offset; a directory's parent.
static u32 entry_offset(u32 i)
{
    return be32(entry_at(i) + 4);
}

// A file's length; for a directory, the entry after its last child.
static u32 entry_size(u32 i)
{
    return be32(entry_at(i) + 8);
}

// Reads disc bytes from a plain or CISO image. Bytes past the image end read as 0.
static bool image_read(u64 offset, void* dst, u32 length)
{
    u8* out = dst;

    while (length != 0) {
        u64 at = offset;
        u32 n = length;
        bool stored = true;

        if (disc.source == SRC_CISO) {
            u64 block = offset / disc.ciso_block_size;
            u32 within = (u32) (offset % disc.ciso_block_size);
            if (n > disc.ciso_block_size - within) {
                n = disc.ciso_block_size - within;
            }
            stored = block < CISO_MAP_SIZE && disc.ciso_map[block] != CISO_UNUSED;
            if (stored) {
                at = CISO_HEADER_SIZE + (u64) disc.ciso_map[block] * disc.ciso_block_size +
                     within;
            }
        }
        if (stored) {
            size_t got;
            if (fseek(disc.image, (long) at, SEEK_SET) != 0) {
                return false;
            }
            got = fread(out, 1, n, disc.image);
            if (ferror(disc.image)) {
                return false;
            }
            memset(out + got, 0, n - got);
        } else {
            memset(out, 0, n);
        }
        out += n;
        offset += n;
        length -= n;
    }
    return true;
}

// The file of an entry, under root/files, from its parent chain.
static bool entry_path(u32 entry, char* out, size_t size)
{
    u32 chain[MAX_FST_DEPTH];
    int count = 0;
    size_t len;

    for (; entry != 0; entry = disc.parent[entry]) {
        if (count == MAX_FST_DEPTH) {
            return false;
        }
        chain[count++] = entry;
    }
    len = (size_t) snprintf(out, size, "%s/files", disc.root);
    while (count > 0 && len < size) {
        len += (size_t) snprintf(out + len, size - len, "/%s", entry_name(chain[--count]));
    }
    return len < size;
}

// Bytes past the file end read as 0, as the GameCube reads 32-byte rounded sizes.
static bool local_read(u32 entry, const char* path, u32 offset, void* dst, u32 length)
{
    size_t got;

    if (disc.open_entry != entry || disc.open_file == NULL) {
        if (disc.open_file != NULL) {
            fclose(disc.open_file);
        }
        disc.open_entry = 0;
        disc.open_file = fopen(path, "rb");
        if (disc.open_file == NULL) {
            OSReport("dvd: cannot open %s\n", path);
            return false;
        }
        disc.open_entry = entry;
    }
    if (fseek(disc.open_file, (long) offset, SEEK_SET) != 0) {
        return false;
    }
    got = fread(dst, 1, length, disc.open_file);
    if (ferror(disc.open_file)) {
        return false;
    }
    memset((u8*) dst + got, 0, length - got);
    return true;
}

static bool override_read(u32 entry, Override* ov, u32 offset, void* dst, u32 length)
{
    if (ov == NULL) {
        return false;
    }
    if (ov->data != NULL) {
        u32 n = 0;

        memset(dst, 0, length);
        if (offset < ov->size) {
            n = ov->size - offset;
            if (n > length) {
                n = length;
            }
            memcpy(dst, ov->data + offset, n);
        }
        return true;
    }
    return local_read(entry, ov->path, offset, dst, length);
}

static bool folder_read(u32 entry, u32 offset, void* dst, u32 length)
{
    char path[PATH_SIZE] = "";

    return entry_path(entry, path, sizeof(path)) && local_read(entry, path, offset, dst, length);
}

static Override* find_override(u32 entry)
{
    u32 i;

    for (i = 0; i < overrides.count; i++) {
        if (overrides.files[i].entry == entry) {
            return &overrides.files[i];
        }
    }
    // A file that the disc does not have uses disc.entries + its index.
    if (entry >= disc.entries) {
        i = entry - disc.entries;
        if (i < overrides.count && overrides.files[i].entry == 0) {
            return &overrides.files[i];
        }
    }
    return NULL;
}

static Override* find_virtual(const char* vpath)
{
    u32 i;

    for (i = 0; i < overrides.count; i++) {
        if (overrides.files[i].entry == 0 && strcasecmp(overrides.files[i].name, vpath) == 0) {
            return &overrides.files[i];
        }
    }
    return NULL;
}

// Reads a mod file whole. The caller frees it.
static u8* read_override(Override* ov, u32* size)
{
    FILE* f;
    u8* data;

    if (ov->data != NULL) {
        data = malloc(ov->size);
        if (data != NULL) {
            memcpy(data, ov->data, ov->size);
            *size = ov->size;
        }
        return data;
    }
    f = fopen(ov->path, "rb");
    if (f == NULL) {
        return NULL;
    }
    data = malloc(ov->size);
    if (data == NULL || fread(data, 1, ov->size, f) != ov->size) {
        free(data);
        data = NULL;
    } else {
        *size = ov->size;
    }
    fclose(f);
    return data;
}

// Finds the virtual mod file /<archive>.patch, also inside a mod subfolder.
static Override* find_patch(const char* filename)
{
    const char* base = strrchr(filename, '/');
    char suffix[PATH_SIZE];
    size_t len;
    u32 i;

    base = base != NULL ? base + 1 : filename;
    if (snprintf(suffix, sizeof(suffix), "/%s.patch", base) >= (int) sizeof(suffix)) {
        return NULL;
    }
    len = strlen(suffix);
    for (i = 0; i < overrides.count; i++) {
        const char* name = overrides.files[i].name;
        size_t n = strlen(name);

        if (overrides.files[i].entry == 0 && n >= len && strcasecmp(name + n - len, suffix) == 0) {
            return &overrides.files[i];
        }
    }
    return NULL;
}

static bool data_has(const u8* p, u32 data_size, u32 at, u32 n)
{
    return at <= data_size && n <= data_size - at;
}

// Finds the palette color data in an HSD archive for the image data at data-relative `image`.
// The texture animation tables hold pairs of image and palette pointers (see the archive's
// ImageDesc and TlutDesc). Returns the file offset of the palette colors, or 0.
static u32 find_palette(const u8* file, size_t file_size, u32 image_file_offset)
{
    u32 data_size, nreloc, target, i;
    const u8* block;
    const u8* reloc;

    if (file_size < 0x20 || image_file_offset < 0x20) {
        return 0;
    }
    data_size = be32(file + 4);
    nreloc = be32(file + 8);
    target = image_file_offset - 0x20;
    if (data_size > file_size - 0x20 || nreloc > (file_size - 0x20 - data_size) / 4) {
        return 0;
    }
    block = file + 0x20;
    reloc = file + 0x20 + data_size;
    for (i = 0; i < nreloc; i++) {
        u32 pointer = be32(reloc + i * 4);
        u32 images, palettes, count, j;

        if (pointer < 0xC || !data_has(block, data_size, pointer, 12)) {
            continue;
        }
        // pointer is &HSD_TexAnim.imagetbl; the fields before it are the animation header.
        images = be32(block + pointer);
        palettes = be32(block + pointer + 4);
        count = (u32) (block[pointer + 8] << 8 | block[pointer + 9]);
        if (count < 20 || count > 400 || count != (u32) (block[pointer + 10] << 8 | block[pointer + 11])) {
            continue;
        }
        if (!data_has(block, data_size, images, count * 4) ||
            !data_has(block, data_size, palettes, count * 4)) {
            continue;
        }
        for (j = 0; j < count; j++) {
            u32 desc = be32(block + images + j * 4);
            u32 tlut = be32(block + palettes + j * 4);
            u32 pixels, colors;
            u16 width, height;

            if (!data_has(block, data_size, desc, 0x18) || !data_has(block, data_size, tlut, 0xE)) {
                continue;
            }
            pixels = be32(block + desc);
            if (pixels != target) {
                continue;
            }
            width = (u16) (block[desc + 4] << 8 | block[desc + 5]);
            height = (u16) (block[desc + 6] << 8 | block[desc + 7]);
            // TlutDesc: data pointer, format (0 IA8, 1 RGB565, 2 RGB5A3), name, entries.
            if (width == 0 || height == 0 || be32(block + tlut + 4) > 2) {
                continue;
            }
            colors = be32(block + tlut);
            if (colors >= data_size) {
                return 0;
            }
            return colors + 0x20;
        }
    }
    return 0;
}

// Patch file: "MTP2", big-endian u32 count, then count records of:
// kind(1), image offset, image length, fallback palette offset, image bytes,
// palette length, palette bytes. kind 1 is an indexed texture image with its palette.
static bool apply_patch_file(const char* filename, void* image, size_t size)
{
    Override* ov;
    char patch_name[PATH_SIZE];
    u8* patch;
    u32 patch_size = 0, count, at, i;
    bool ok = true;
    u8* data = image;

    ps_mutex_lock(&io_lock);
    ov = find_patch(filename);
    if (ov == NULL) {
        ps_mutex_unlock(&io_lock);
        return false;
    }
    snprintf(patch_name, sizeof(patch_name), "%s", ov->name);
    patch = read_override(ov, &patch_size);
    ps_mutex_unlock(&io_lock);
    if (patch == NULL || patch_size < 8 || memcmp(patch, "MTP2", 4) != 0) {
        free(patch);
        OSReport("dvd: patch %s is invalid\n", patch_name);
        return false;
    }
    count = be32(patch + 4);
    at = 8;
    for (i = 0; i < count && ok; i++) {
        u32 offset, length, fallback, palette_at, palette_length;
        u32 palette_offset;

        if (at + 17 > patch_size || patch[at] != 1) {
            ok = false;
            break;
        }
        offset = be32(patch + at + 1);
        length = be32(patch + at + 5);
        fallback = be32(patch + at + 9);
        at += 13;
        if (at + length + 4 > patch_size || offset > size || length > size - offset) {
            ok = false;
            break;
        }
        palette_length = be32(patch + at + length);
        palette_at = at + length + 4;
        if (palette_at + palette_length > patch_size || palette_length > size) {
            ok = false;
            break;
        }
        palette_offset = find_palette(data, size, offset);
        if (palette_offset == 0) {
            palette_offset = fallback;
        }
        if (palette_offset == 0 || palette_offset > size || palette_length > size - palette_offset) {
            OSReport("dvd: patch %s: no palette for 0x%x\n", patch_name, offset);
            ok = false;
            break;
        }
        memcpy(data + offset, patch + at, length);
        memcpy(data + palette_offset, patch + palette_at, palette_length);
        at = palette_at + palette_length;
    }
    free(patch);
    if (ok) {
        OSReport("dvd: patch %s: %u texture(s) applied\n", patch_name, count);
    } else {
        OSReport("dvd: patch %s is invalid\n", patch_name);
    }
    return ok;
}

// Applies a legacy <archive>.patch file and any mod CSP/STC PNGs to a file image in memory.
// Returns true when a patch or a skin texture was applied.
bool ps3_dvd_apply_patch(const char* filename, void* image, size_t size)
{
    bool patch = apply_patch_file(filename, image, size);
    bool skins = apply_skin_textures(filename, image, size);

    return patch || skins;
}

static void rel_folder(const char* rel, char* out, size_t size)
{
    const char* slash = strrchr(rel, '/');
    size_t n;

    if (slash == NULL || size < 2) {
        out[0] = '\0';
        return;
    }
    n = (size_t) (slash - rel);
    if (n + 2 > size) {
        n = size - 2;
    }
    out[0] = '/';
    memcpy(out + 1, rel, n);
    out[n + 1] = '\0';
}

static void add_override(const char* full, const char* rel, const char* group)
{
    char vpath[PATH_SIZE];
    char folder[PATH_SIZE];
    struct stat st;
    Override* ov = NULL;
    s32 entry;
    u32 i;

    if (snprintf(vpath, sizeof(vpath), "/%s", rel) >= (int) sizeof(vpath) ||
        stat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 0x7FFFFFFF)
    {
        return;
    }
    rel_folder(rel, folder, sizeof(folder));
    entry = path_to_entry(vpath);
    if (entry > 0 && entry_is_dir((u32) entry)) {
        return;
    }
    // A mod folder can have the same name as a disc folder. If the full path is not a
    // disc file, try the path without its first folder.
    if (entry < 0) {
        char* slash = strchr(vpath + 1, '/');
        if (slash != NULL) {
            s32 dropped = path_to_entry(slash);
            if (dropped > 0 && !entry_is_dir((u32) dropped)) {
                entry = dropped;
                snprintf(vpath, sizeof(vpath), "%s", slash);
            }
        }
    }
    if (entry < 0) {
        const char* base = strrchr(rel, '/');
        base = base != NULL ? base + 1 : rel;
        entry = 0;
        // Give PNG overrides a path with the mod and skin folder, so two mods can both have one.
        if (group[0] != '\0' &&
            (strcasecmp(base, "csp.png") == 0 || strcasecmp(base, "stc.png") == 0)) {
            size_t g = strlen(group), f = strlen(folder), b = strlen(base);

            if (g + f + b + 3 <= sizeof(vpath)) {
                memcpy(vpath, "/", 1);
                memcpy(vpath + 1, group, g);
                memcpy(vpath + 1 + g, folder, f);
                vpath[1 + g + f] = '/';
                memcpy(vpath + 2 + g + f, base, b + 1);
            }
        }
        ov = find_virtual(vpath);
    }
    if (ov == NULL && entry > 0) {
        for (i = 0; i < overrides.count; i++) {
            if (overrides.files[i].entry == (u32) entry) {
                ov = &overrides.files[i];
                break;
            }
        }
    }
    if (ov == NULL) {
        Override* grown;
        u32 capacity;

        if (overrides.count == overrides.capacity) {
            capacity = overrides.capacity == 0 ? 64 : overrides.capacity * 2;
            grown = realloc(overrides.files, capacity * sizeof(Override));
            if (grown == NULL) {
                OSReport("dvd: no memory for mod /%s; ignored\n", rel);
                return;
            }
            overrides.files = grown;
            overrides.capacity = capacity;
        }
        ov = &overrides.files[overrides.count++];
        memset(ov, 0, sizeof(*ov));
        ov->entry = entry > 0 ? (u32) entry : 0;
        snprintf(ov->name, sizeof(ov->name), "%s", vpath);
    }
    ov->size = (u32) st.st_size;
    snprintf(ov->path, sizeof(ov->path), "%s", full);
    snprintf(ov->group, sizeof(ov->group), "%s", group);
    snprintf(ov->folder, sizeof(ov->folder), "%s", folder);
    OSReport("dvd: mod /%s %s\n", rel, entry > 0 ? "replaces the disc file" : "adds a new file");
}

static bool add_memory_override(u32 entry, u8* data, u32 size, const char* label)
{
    Override* ov = NULL;
    u32 i;

    for (i = 0; i < overrides.count; i++) {
        if (overrides.files[i].entry == entry) {
            ov = &overrides.files[i];
            break;
        }
    }
    if (ov == NULL) {
        Override* grown;
        u32 capacity;

        if (overrides.count == overrides.capacity) {
            capacity = overrides.capacity == 0 ? 64 : overrides.capacity * 2;
            grown = realloc(overrides.files, capacity * sizeof(Override));
            if (grown == NULL) {
                return false;
            }
            overrides.files = grown;
            overrides.capacity = capacity;
        }
        ov = &overrides.files[overrides.count++];
        memset(ov, 0, sizeof(*ov));
        ov->entry = entry;
        snprintf(ov->name, sizeof(ov->name), "/xdelta/%s", label);
    }
    if (ov->data != NULL) {
        free(ov->data);
    }
    ov->data = data;
    ov->size = size;
    ov->path[0] = '\0';
    OSReport("dvd: xdelta %s replaces disc entry %u\n", label, entry);
    return true;
}

static void clear_skin_pngs(void)
{
    u32 i;

    for (i = 0; i < skin_pngs.count; i++) {
        free(skin_pngs.items[i].image);
        free(skin_pngs.items[i].palette);
        skin_pngs.items[i].image = NULL;
        skin_pngs.items[i].palette = NULL;
    }
    skin_pngs.count = 0;
}

static void clear_overrides(void)
{
    u32 i;

    clear_skin_pngs();
    for (i = 0; i < overrides.count; i++) {
        free(overrides.files[i].data);
        overrides.files[i].data = NULL;
        overrides.files[i].group[0] = '\0';
        overrides.files[i].folder[0] = '\0';
    }
    overrides.count = 0;
}

static bool disc_dir(const char* rel)
{
    char vpath[PATH_SIZE];
    s32 entry;

    if (snprintf(vpath, sizeof(vpath), "/%s", rel) >= (int) sizeof(vpath)) {
        return false;
    }
    entry = path_to_entry(vpath);
    return entry > 0 && entry_is_dir((u32) entry);
}

static void clear_mods(void)
{
    free(mods.items);
    mods.items = NULL;
    mods.count = 0;
    mods.capacity = 0;
}

static Mod* append_mod(void)
{
    Mod* m;

    if (mods.count == mods.capacity) {
        u32 capacity = mods.capacity == 0 ? 16 : mods.capacity * 2;
        Mod* grown = realloc(mods.items, capacity * sizeof(Mod));

        if (grown == NULL) {
            return NULL;
        }
        mods.items = grown;
        mods.capacity = capacity;
    }
    m = &mods.items[mods.count++];
    memset(m, 0, sizeof(*m));
    return m;
}

static Mod* find_mod(const char* name)
{
    u32 i;

    for (i = 0; i < mods.count; i++) {
        if (strcmp(mods.items[i].name, name) == 0) {
            return &mods.items[i];
        }
    }
    return NULL;
}

static bool mod_enabled(const char* name)
{
    Mod* m = find_mod(name);

    return m != NULL && m->enabled;
}

// Reads name=0 or name=1 lines. A missing file starts with no mods.
static void load_mod_states(void)
{
    FILE* f;
    char line[PATH_SIZE + 32];

    clear_mods();
    f = fopen(MODS_FILE, "r");
    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char* eq;
        Mod* m;

        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        eq = strrchr(line, '=');
        if (eq == NULL || eq == line || (eq[1] != '0' && eq[1] != '1')) {
            continue;
        }
        *eq = '\0';
        m = find_mod(line);
        if (m == NULL) {
            if (strlen(line) >= PATH_SIZE) {
                continue;
            }
            m = append_mod();
            if (m == NULL) {
                continue;
            }
            memcpy(m->name, line, strlen(line) + 1);
        }
        m->enabled = eq[1] == '1';
    }
    fclose(f);
}

static void add_mod_folder(const char* name)
{
    Mod* m = find_mod(name);

    if (m == NULL) {
        if (strlen(name) >= PATH_SIZE) {
            return;
        }
        m = append_mod();
        if (m == NULL) {
            return;
        }
        snprintf(m->name, sizeof(m->name), "%s", name);
        m->enabled = false;
        OSReport("mods: new mod %s (off)\n", name);
    }
    m->present = true;
}

static void scan_mod_folders(const char* dir)
{
    DIR* d = opendir(dir);
    struct dirent* e;

    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char full[PATH_SIZE];
        struct stat st;

        if (e->d_name[0] == '.' ||
            snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) >= (int) sizeof(full) ||
            stat(full, &st) != 0 || !S_ISDIR(st.st_mode) || disc_dir(e->d_name)) {
            continue;
        }
        add_mod_folder(e->d_name);
    }
    closedir(d);
}

static int mod_cmp(const void* a, const void* b)
{
    return strcmp(((const Mod*) a)->name, ((const Mod*) b)->name);
}

static void keep_present_mods(void)
{
    u32 i, n = 0;

    for (i = 0; i < mods.count; i++) {
        if (mods.items[i].present) {
            mods.items[n++] = mods.items[i];
        }
    }
    mods.count = n;
    if (n > 1) {
        qsort(mods.items, n, sizeof(Mod), mod_cmp);
    }
}

static void save_mod_states(void)
{
    FILE* f = fopen(MODS_FILE, "w");
    u32 i;

    if (f == NULL) {
        OSReport("mods: cannot write %s\n", MODS_FILE);
        return;
    }
    for (i = 0; i < mods.count; i++) {
        fprintf(f, "%s=%c\n", mods.items[i].name, mods.items[i].enabled ? '1' : '0');
    }
    fclose(f);
}

static void refresh_mod_list(void)
{
    char usb[PATH_SIZE];
    int i;

    load_mod_states();
    scan_mod_folders(OVERRIDE_DIR);
    for (i = 0; i < MAX_USB; i++) {
        snprintf(usb, sizeof(usb), "/dev_usb%03d/mods", i);
        scan_mod_folders(usb);
    }
    keep_present_mods();
    save_mod_states();
    OSReport("mods: %u mod(s) found\n", mods.count);
}

static void clear_xpatches(void)
{
    free(xpatches.items);
    xpatches.items = NULL;
    xpatches.count = 0;
    xpatches.capacity = 0;
}

static XdeltaPatch* append_xpatch(void)
{
    XdeltaPatch* x;

    if (xpatches.count == xpatches.capacity) {
        u32 capacity = xpatches.capacity == 0 ? 16 : xpatches.capacity * 2;
        XdeltaPatch* grown = realloc(xpatches.items, capacity * sizeof(XdeltaPatch));

        if (grown == NULL) {
            return NULL;
        }
        xpatches.items = grown;
        xpatches.capacity = capacity;
    }
    x = &xpatches.items[xpatches.count++];
    memset(x, 0, sizeof(*x));
    return x;
}

static XdeltaPatch* find_xpatch(const char* name)
{
    u32 i;

    for (i = 0; i < xpatches.count; i++) {
        if (strcmp(xpatches.items[i].name, name) == 0) {
            return &xpatches.items[i];
        }
    }
    return NULL;
}

static bool has_xdelta_ext(const char* name)
{
    static const char* const exts[] = { ".xdelta", ".xdelta3", ".vcdiff" };
    size_t len = strlen(name);
    size_t i;

    for (i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t n = strlen(exts[i]);
        if (len > n && strcasecmp(name + len - n, exts[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void add_xdelta_file(const char* name, const char* full)
{
    XdeltaPatch* x = find_xpatch(name);

    if (x == NULL) {
        if (strlen(name) >= PATH_SIZE) {
            return;
        }
        x = append_xpatch();
        if (x == NULL) {
            return;
        }
        snprintf(x->name, sizeof(x->name), "%s", name);
        x->enabled = false;
        OSReport("xdelta: new patch %s (off)\n", name);
    }
    x->present = true;
    snprintf(x->path, sizeof(x->path), "%s", full);
}

// Reads name=0 or name=1 lines. A missing file starts with no patches.
// If the file lists more than one as on, only the first one stays on.
static void load_xdelta_states(void)
{
    FILE* f;
    char line[PATH_SIZE + 32];
    bool seen_on = false;

    clear_xpatches();
    f = fopen(XDELTA_FILE, "r");
    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char* eq;
        XdeltaPatch* x;
        bool on;

        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        eq = strrchr(line, '=');
        if (eq == NULL || eq == line || (eq[1] != '0' && eq[1] != '1')) {
            continue;
        }
        *eq = '\0';
        x = find_xpatch(line);
        if (x == NULL) {
            if (strlen(line) >= PATH_SIZE) {
                continue;
            }
            x = append_xpatch();
            if (x == NULL) {
                continue;
            }
            memcpy(x->name, line, strlen(line) + 1);
        }
        on = eq[1] == '1' && !seen_on;
        if (on) {
            seen_on = true;
        }
        x->enabled = on;
    }
    fclose(f);
}

static void scan_xdelta_files(const char* dir)
{
    DIR* d = opendir(dir);
    struct dirent* e;

    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char full[PATH_SIZE];
        struct stat st;

        if (e->d_name[0] == '.' || !has_xdelta_ext(e->d_name) ||
            snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) >= (int) sizeof(full) ||
            stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        add_xdelta_file(e->d_name, full);
    }
    closedir(d);
}

static int xpatch_cmp(const void* a, const void* b)
{
    return strcmp(((const XdeltaPatch*) a)->name, ((const XdeltaPatch*) b)->name);
}

static void keep_present_xpatches(void)
{
    u32 i, n = 0;

    for (i = 0; i < xpatches.count; i++) {
        if (xpatches.items[i].present) {
            xpatches.items[n++] = xpatches.items[i];
        }
    }
    xpatches.count = n;
    if (n > 1) {
        qsort(xpatches.items, n, sizeof(XdeltaPatch), xpatch_cmp);
    }
}

static void save_xdelta_states(void)
{
    FILE* f = fopen(XDELTA_FILE, "w");
    u32 i;

    if (f == NULL) {
        OSReport("xdelta: cannot write %s\n", XDELTA_FILE);
        return;
    }
    for (i = 0; i < xpatches.count; i++) {
        fprintf(f, "%s=%c\n", xpatches.items[i].name, xpatches.items[i].enabled ? '1' : '0');
    }
    fclose(f);
}

// The marker holds the patch name while a boot has not yet reached its first frame.
// An empty marker means the boot was confirmed, even if the file could not be removed.
static int boot_marker_state(void)
{
    FILE* f = fopen(XDELTA_MARKER, "rb");
    char line[PATH_SIZE + 32];
    int state = 0;

    if (f == NULL) {
        return -1;
    }
    if (fgets(line, sizeof(line), f) != NULL && line[0] != '\0' &&
        line[0] != '\r' && line[0] != '\n') {
        state = 1;
    }
    fclose(f);
    return state;
}

// Empty the marker, then remove it. A failed remove leaves an empty marker,
// which does not turn patches off on the next start.
static void clear_boot_marker(void)
{
    FILE* f = fopen(XDELTA_MARKER, "w");

    if (f != NULL) {
        fclose(f);
    }
    remove(XDELTA_MARKER);
    xdelta_marker_active = false;
}

static void refresh_xdelta_list(void)
{
    char usb[PATH_SIZE];
    int i, marker;

    load_xdelta_states();
    scan_xdelta_files(XDELTA_DIR);
    for (i = 0; i < MAX_USB; i++) {
        snprintf(usb, sizeof(usb), "/dev_usb%03d/xdelta", i);
        scan_xdelta_files(usb);
    }
    keep_present_xpatches();
    marker = boot_marker_state();
    if (marker > 0) {
        u32 j;

        for (j = 0; j < xpatches.count; j++) {
            xpatches.items[j].enabled = false;
        }
        OSReport("xdelta: the last boot did not finish; all patches are OFF\n");
    }
    if (marker >= 0) {
        clear_boot_marker();
    }
    save_xdelta_states();
    OSReport("xdelta: %u patch(es) found\n", xpatches.count);
}

static void disable_all_xdelta(void)
{
    u32 i;

    for (i = 0; i < xpatches.count; i++) {
        xpatches.items[i].enabled = false;
    }
    clear_boot_marker();
    save_xdelta_states();
    OSReport("xdelta: all patches are now OFF\n");
}

static void mark_boot_patch(const char* name)
{
    FILE* f = fopen(XDELTA_MARKER, "w");

    if (f != NULL) {
        fprintf(f, "%s\n", name);
        fclose(f);
    }
    xdelta_marker_active = true;
}

void ps3_dvd_xdelta_boot_confirm(void)
{
    if (xdelta_marker_active) {
        clear_boot_marker();
    }
}

static bool read_entry_all(u32 entry, u8** data, u32* size)
{
    u32 n = entry_size(entry);
    u8* buf = malloc(n != 0 ? n : 1);
    bool ok = false;

    if (buf == NULL) {
        return false;
    }
    if (disc.source == SRC_FOLDER) {
        char path[PATH_SIZE] = "";
        FILE* f;

        if (entry_path(entry, path, sizeof(path)) && (f = fopen(path, "rb")) != NULL) {
            ok = fread(buf, 1, n, f) == n;
            fclose(f);
        }
    } else {
        ok = image_read(entry_offset(entry), buf, n);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    *data = buf;
    *size = n;
    return true;
}

static bool resolve_disc_entry(const char* raw, u32* out_entry)
{
    char norm[PATH_SIZE];
    char* s;
    const char* base;
    size_t n = 0, blen;
    u32 i, matches = 0, found = 0;

    if (raw == NULL || raw[0] == '\0') {
        return false;
    }
    for (i = 0; raw[i] != '\0' && n + 1 < sizeof(norm); i++) {
        char c = raw[i] == '\\' ? '/' : raw[i];

        if (c == '\r' || c == '\n') {
            break;
        }
        norm[n++] = c;
    }
    norm[n] = '\0';
    s = norm;
    if (s[0] != '\0' && s[1] == ':') {
        s += 2;
    }
    while (*s == '/') {
        s++;
    }
    while (*s != '\0') {
        char path[PATH_SIZE];
        s32 entry;
        char* slash;

        if (snprintf(path, sizeof(path), "/%s", s) < (int) sizeof(path)) {
            entry = path_to_entry(path);
            if (entry > 0 && !entry_is_dir((u32) entry)) {
                *out_entry = (u32) entry;
                return true;
            }
        }
        slash = strchr(s, '/');
        if (slash == NULL) {
            break;
        }
        s = slash + 1;
        while (*s == '/') {
            s++;
        }
    }
    base = strrchr(norm, '/');
    base = base != NULL ? base + 1 : norm;
    blen = strlen(base);
    if (blen == 0) {
        return false;
    }
    for (i = 1; i < disc.entries; i++) {
        if (!entry_is_dir(i) && strcasecmp(entry_name(i), base) == 0) {
            matches++;
            found = i;
        }
    }
    if (matches == 1) {
        *out_entry = found;
        return true;
    }
    return false;
}

static void patch_target_from_name(const char* name, char* out, size_t out_size)
{
    static const char* const exts[] = { ".xdelta3", ".xdelta", ".vcdiff" };
    size_t len = strlen(name);
    size_t i;

    if (out_size == 0) {
        return;
    }
    snprintf(out, out_size, "%s", name);
    for (i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t n = strlen(exts[i]);

        if (len > n && strcasecmp(name + len - n, exts[i]) == 0) {
            size_t keep = len - n;

            if (keep >= out_size) {
                keep = out_size - 1;
            }
            memcpy(out, name, keep);
            out[keep] = '\0';
            return;
        }
    }
}

static void apply_xdelta_active(void)
{
    XdeltaPatch* xp = NULL;
    char name[PATH_SIZE];
    char target[PATH_SIZE] = "";
    char source[PATH_SIZE] = "";
    char base[PATH_SIZE] = "";
    u32 entry = 0;
    u32 i, patch_size = 0, src_size = 0;
    size_t out_size = 0;
    u8* patch = NULL;
    u8* src = NULL;
    u8* out = NULL;
    bool resolved = false;

    for (i = 0; i < xpatches.count; i++) {
        if (xpatches.items[i].enabled) {
            xp = &xpatches.items[i];
            break;
        }
    }
    if (xp == NULL) {
        return;
    }
    snprintf(name, sizeof(name), "%s", xp->name);
    patch = read_whole(xp->path, &patch_size);
    if (patch == NULL || patch_size < 5) {
        OSReport("xdelta: %s cannot be read\n", name);
        free(patch);
        disable_all_xdelta();
        return;
    }
    ps3_xdelta_names(patch, patch_size, target, sizeof(target), source, sizeof(source));
    if (target[0] != '\0' && resolve_disc_entry(target, &entry)) {
        resolved = true;
    }
    if (!resolved && source[0] != '\0' && resolve_disc_entry(source, &entry)) {
        resolved = true;
    }
    if (!resolved) {
        patch_target_from_name(name, base, sizeof(base));
        resolved = resolve_disc_entry(base, &entry);
    }
    if (!resolved) {
        OSReport("xdelta: %s: cannot find its disc file\n", name);
        free(patch);
        disable_all_xdelta();
        return;
    }
    if (!read_entry_all(entry, &src, &src_size)) {
        OSReport("xdelta: %s: cannot read disc file\n", name);
        free(patch);
        disable_all_xdelta();
        return;
    }
    mark_boot_patch(name);
    if (!ps3_xdelta_apply(patch, patch_size, src, src_size, &out, &out_size) ||
        out_size > 0x7FFFFFFFu || !add_memory_override(entry, out, (u32) out_size, name)) {
        OSReport("xdelta: %s failed; all patches are OFF\n", name);
        free(out);
        free(src);
        free(patch);
        disable_all_xdelta();
        return;
    }
    OSReport("xdelta: %s applied (%u bytes)\n", name, (u32) out_size);
    free(src);
    free(patch);
}

// Pairs each /<folder>/csp.png or /<folder>/stc.png with the one costume .dat/.usd in that folder.
static void build_skin_pngs(void)
{
    char folder[PATH_SIZE];
    u32 i, j;

    for (i = 0; i < overrides.count; i++) {
        Override* png = &overrides.files[i];
        const char* base;
        bool stock;
        const Override* costume = NULL;
        const char* target = NULL;
        u32 matches = 0;
        SkinPng* item;

        if (png->entry != 0) {
            continue;
        }
        base = strrchr(png->name, '/');
        base = base != NULL ? base + 1 : png->name;
        if (strcasecmp(base, "csp.png") == 0) {
            stock = false;
        } else if (strcasecmp(base, "stc.png") == 0) {
            stock = true;
        } else {
            continue;
        }
        snprintf(folder, sizeof(folder), "%s", png->folder);
        for (j = 0; j < overrides.count; j++) {
            Override* ov = &overrides.files[j];
            const char* ovbase;

            if (ov->entry == 0 || strcasecmp(ov->group, png->group) != 0 ||
                strcasecmp(ov->folder, folder) != 0) {
                continue;
            }
            ovbase = strrchr(ov->name, '/');
            ovbase = ovbase != NULL ? ovbase + 1 : ov->name;
            if (ps3_tex_costume_valid(ovbase)) {
                costume = ov;
                target = ovbase;
                matches++;
            }
        }
        if (matches == 0) {
            OSReport("dvd: mod %s has no costume file in its folder; ignored\n", png->name);
            continue;
        }
        if (matches > 1) {
            OSReport("dvd: mod %s has %u costume files in its folder; put each skin in its own folder\n",
                     png->name, matches);
            continue;
        }
        if (skin_pngs.count == skin_pngs.capacity) {
            u32 capacity = skin_pngs.capacity == 0 ? 16 : skin_pngs.capacity * 2;
            SkinPng* grown = realloc(skin_pngs.items, capacity * sizeof(SkinPng));

            if (grown == NULL) {
                OSReport("dvd: no memory for %s; ignored\n", png->name);
                return;
            }
            skin_pngs.items = grown;
            skin_pngs.capacity = capacity;
        }
        item = &skin_pngs.items[skin_pngs.count++];
        memset(item, 0, sizeof(*item));
        snprintf(item->name, sizeof(item->name), "%s", png->name);
        snprintf(item->path, sizeof(item->path), "%s", png->path);
        if (strlen(target) < sizeof(item->target)) {
            memcpy(item->target, target, strlen(target) + 1);
        }
        item->stock = stock;
        (void) costume;
        OSReport("dvd: %s is the %s for %s\n", item->name, stock ? "stock icon" : "portrait",
                 item->target);
    }
}

// Encodes a PNG override once. The caller holds io_lock.
static bool ensure_skin_png(SkinPng* item)
{
    u8* png;
    u32 png_size = 0;
    char err[64] = "";

    if (item->tried) {
        return item->ok;
    }
    item->tried = true;
    png = read_whole(item->path, &png_size);
    if (png == NULL) {
        OSReport("dvd: %s cannot be read\n", item->name);
        return false;
    }
    item->ok = ps3_tex_encode_png(png, png_size, item->stock, &item->image, &item->image_size,
                                  &item->palette, &item->palette_size, err, sizeof(err));
    free(png);
    if (!item->ok) {
        OSReport("dvd: %s is not a usable PNG: %s\n", item->name, err);
    }
    return item->ok;
}

// Applies csp.png/stc.png overrides of the active mods to a loaded archive image.
static bool apply_skin_textures(const char* filename, u8* data, size_t size)
{
    bool portraits = false, stocks = false;
    Ps3TexPatch* patches = NULL;
    int count = 0, applied = 0;
    u32 i;

    if (!ps3_tex_archive_name(filename, &portraits, &stocks)) {
        return false;
    }
    ps_mutex_lock(&io_lock);
    if (skin_pngs.count == 0) {
        ps_mutex_unlock(&io_lock);
        return false;
    }
    patches = calloc(skin_pngs.count, sizeof(Ps3TexPatch));
    if (patches != NULL) {
        for (i = 0; i < skin_pngs.count; i++) {
            SkinPng* item = &skin_pngs.items[i];

            if (item->stock && !stocks) {
                continue;
            }
            if (!item->stock && !portraits) {
                continue;
            }
            if (!ensure_skin_png(item)) {
                continue;
            }
            patches[count].target = item->target;
            patches[count].stock = item->stock;
            patches[count].image = item->image;
            patches[count].image_size = item->image_size;
            patches[count].palette = item->palette;
            patches[count].palette_size = item->palette_size;
            count++;
        }
        applied = ps3_tex_apply(data, size, portraits, stocks, patches, count);
        free(patches);
    }
    ps_mutex_unlock(&io_lock);
    if (applied > 0) {
        OSReport("dvd: %s: %d portrait/icon texture(s) applied\n", filename, applied);
    }
    return applied > 0;
}

static void scan_overrides(const char* dir, const char* rel, const char* group, int depth)
{
    DIR* d = opendir(dir);
    struct dirent* e;

    if (d == NULL) {
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char full[PATH_SIZE];
        char child[PATH_SIZE];
        struct stat st;

        if (e->d_name[0] == '.' ||
            snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) >= (int) sizeof(full) ||
            (rel[0] != '\0' ? snprintf(child, sizeof(child), "%s/%s", rel, e->d_name)
                            : snprintf(child, sizeof(child), "%s", e->d_name)) >= (int) sizeof(child) ||
            stat(full, &st) != 0)
        {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth == 0) {
                if (disc_dir(e->d_name)) {
                    if (depth < MAX_OVERRIDE_DEPTH) {
                        scan_overrides(full, child, group, depth + 1);
                    }
                } else if (mod_enabled(e->d_name)) {
                    // The mod folder name is not part of the disc path.
                    scan_overrides(full, "", e->d_name, depth + 1);
                }
            } else if (depth < MAX_OVERRIDE_DEPTH) {
                scan_overrides(full, child, group, depth + 1);
            }
        } else if (S_ISREG(st.st_mode)) {
            add_override(full, child, group);
        }
    }
    closedir(d);
}

static void build_overrides(void)
{
    char usb[PATH_SIZE];
    int i;

    // A toggle can change the path of an entry, so drop the cached open file.
    if (disc.open_file != NULL) {
        fclose(disc.open_file);
        disc.open_file = NULL;
    }
    disc.open_entry = 0;
    clear_overrides();
    scan_overrides(OVERRIDE_DIR, "", "", 0);
    for (i = 0; i < MAX_USB; i++) {
        snprintf(usb, sizeof(usb), "/dev_usb%03d/mods", i);
        scan_overrides(usb, "", "", 0);
    }
    apply_xdelta_active();
    build_skin_pngs();
    if (overrides.count != 0) {
        OSReport("dvd: %u file override(s) active\n", overrides.count);
    }
}

static void load_overrides(void)
{
    refresh_mod_list();
    refresh_xdelta_list();
    build_overrides();
}

u32 ps3_dvd_mods_count(void)
{
    u32 count;

    ps_mutex_lock(&io_lock);
    count = mods.count;
    ps_mutex_unlock(&io_lock);
    return count;
}

bool ps3_dvd_mods_get(u32 index, char* name, size_t size, bool* enabled)
{
    bool ok = false;

    ps_mutex_lock(&io_lock);
    if (index < mods.count) {
        if (name != NULL && size != 0) {
            snprintf(name, size, "%s", mods.items[index].name);
        }
        if (enabled != NULL) {
            *enabled = mods.items[index].enabled;
        }
        ok = true;
    }
    ps_mutex_unlock(&io_lock);
    return ok;
}

void ps3_dvd_mods_set(u32 index, bool enabled)
{
    ps_mutex_lock(&io_lock);
    if (index < mods.count && mods.items[index].enabled != enabled) {
        mods.items[index].enabled = enabled;
        save_mod_states();
        build_overrides();
        OSReport("mods: %s is %s\n", mods.items[index].name, enabled ? "ON" : "OFF");
    }
    ps_mutex_unlock(&io_lock);
}

void ps3_dvd_mods_refresh(void)
{
    ps_mutex_lock(&io_lock);
    load_overrides();
    ps_mutex_unlock(&io_lock);
}

u32 ps3_dvd_xdelta_count(void)
{
    u32 count;

    ps_mutex_lock(&io_lock);
    count = xpatches.count;
    ps_mutex_unlock(&io_lock);
    return count;
}

bool ps3_dvd_xdelta_get(u32 index, char* name, size_t size, bool* enabled)
{
    bool ok = false;

    ps_mutex_lock(&io_lock);
    if (index < xpatches.count) {
        if (name != NULL && size != 0) {
            snprintf(name, size, "%s", xpatches.items[index].name);
        }
        if (enabled != NULL) {
            *enabled = xpatches.items[index].enabled;
        }
        ok = true;
    }
    ps_mutex_unlock(&io_lock);
    return ok;
}

void ps3_dvd_xdelta_set(u32 index, bool enabled)
{
    u32 i;
    bool changed = false;

    ps_mutex_lock(&io_lock);
    if (index < xpatches.count) {
        if (enabled) {
            for (i = 0; i < xpatches.count; i++) {
                if (i != index && xpatches.items[i].enabled) {
                    xpatches.items[i].enabled = false;
                    changed = true;
                }
            }
            if (!xpatches.items[index].enabled) {
                xpatches.items[index].enabled = true;
                changed = true;
            }
        } else if (xpatches.items[index].enabled) {
            xpatches.items[index].enabled = false;
            changed = true;
        }
        if (changed) {
            // Only save the choice here. The patch is applied on the next game start.
            save_xdelta_states();
            OSReport("xdelta: %s is %s\n", xpatches.items[index].name, enabled ? "ON" : "OFF");
        }
    }
    ps_mutex_unlock(&io_lock);
}

static u8* read_whole(const char* path, u32* size)
{
    FILE* f = fopen(path, "rb");
    long len;
    u8* data = NULL;

    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        // One more byte, so the last FST name always ends in a NUL.
        data = calloc(1, (size_t) len + 1);
        if (data != NULL && fread(data, 1, (size_t) len, f) != (size_t) len) {
            free(data);
            data = NULL;
        }
        *size = (u32) len;
    }
    fclose(f);
    return data;
}

static void unmount(void)
{
    if (disc.open_file != NULL) {
        fclose(disc.open_file);
    }
    if (disc.image != NULL) {
        fclose(disc.image);
    }
    free(disc.ciso_map);
    free(disc.fst);
    free(disc.parent);
    memset(&disc, 0, sizeof(disc));
    clear_overrides();
    free(skin_pngs.items);
    memset(&skin_pngs, 0, sizeof(skin_pngs));
    free(overrides.files);
    memset(&overrides, 0, sizeof(overrides));
}

static bool open_image(const char* path, u8* header)
{
    u8 magic[8];
    u32 fst_offset;

    disc.image = fopen(path, "rb");
    if (disc.image == NULL || fread(magic, 1, sizeof(magic), disc.image) != sizeof(magic)) {
        return false;
    }
    disc.source = SRC_IMAGE;
    if (memcmp(magic, "CISO", 4) == 0) {
        u8* map = malloc(CISO_MAP_SIZE);
        u32 stored = 0;
        u32 i;

        disc.ciso_block_size = le32(magic + 4);
        disc.ciso_map = malloc(CISO_MAP_SIZE * sizeof(u32));
        if (map == NULL || disc.ciso_map == NULL || disc.ciso_block_size == 0 ||
            fread(map, 1, CISO_MAP_SIZE, disc.image) != CISO_MAP_SIZE)
        {
            free(map);
            return false;
        }
        for (i = 0; i < CISO_MAP_SIZE; i++) {
            disc.ciso_map[i] = map[i] == 1 ? stored++ : CISO_UNUSED;
        }
        free(map);
        disc.source = SRC_CISO;
    }
    if (!image_read(0, header, HEADER_SIZE)) {
        return false;
    }
    fst_offset = be32(header + 0x424);
    disc.fst_size = be32(header + 0x428);
    if (disc.fst_size < FST_ENTRY_SIZE || disc.fst_size > 0x1000000) {
        return false;
    }
    disc.fst = calloc(1, disc.fst_size + 1);
    return disc.fst != NULL && image_read(fst_offset, disc.fst, disc.fst_size);
}

static bool open_folder(const char* path, u8* header)
{
    char file[PATH_SIZE];
    u32 size = 0;
    u8* boot;

    disc.source = SRC_FOLDER;
    snprintf(disc.root, sizeof(disc.root), "%s", path);
    snprintf(file, sizeof(file), "%s/sys/boot.bin", path);
    boot = read_whole(file, &size);
    if (boot == NULL || size < HEADER_SIZE) {
        free(boot);
        return false;
    }
    memcpy(header, boot, HEADER_SIZE);
    free(boot);
    snprintf(file, sizeof(file), "%s/sys/fst.bin", path);
    disc.fst = read_whole(file, &disc.fst_size);
    return disc.fst != NULL;
}

// Checks the FST and finds each entry's parent directory.
static bool load_fst(void)
{
    u32 stack[MAX_FST_DEPTH];
    u32 ends[MAX_FST_DEPTH];
    int depth = 0;
    u32 names_size;
    u32 i;

    disc.entries = be32(disc.fst + 8);
    if (disc.fst_size < FST_ENTRY_SIZE || disc.entries == 0 ||
        disc.entries > disc.fst_size / FST_ENTRY_SIZE)
    {
        return false;
    }
    names_size = disc.fst_size - disc.entries * FST_ENTRY_SIZE;
    disc.parent = calloc(disc.entries, sizeof(u32));
    if (disc.parent == NULL) {
        return false;
    }
    stack[0] = 0;
    ends[0] = disc.entries;
    for (i = 1; i < disc.entries; i++) {
        if ((be32(entry_at(i)) & 0xFFFFFF) >= names_size) {
            return false;
        }
        while (depth > 0 && i >= ends[depth]) {
            depth--;
        }
        disc.parent[i] = stack[depth];
        if (entry_is_dir(i)) {
            if (entry_size(i) <= i || entry_size(i) > ends[depth] || depth + 1 == MAX_FST_DEPTH) {
                return false;
            }
            depth++;
            stack[depth] = i;
            ends[depth] = entry_size(i);
        }
    }
    return true;
}

bool ps3_dvd_mount(const char* path)
{
    u8 header[HEADER_SIZE];
    struct stat st;
    bool ok;

    ps_mutex_lock(&io_lock);
    unmount();
    if (stat(path, &st) != 0) {
        ps_mutex_unlock(&io_lock);
        OSReport("dvd: %s not found\n", path);
        return false;
    }
    ok = S_ISDIR(st.st_mode) ? open_folder(path, header) : open_image(path, header);
    ok = ok && be32(header + 0x1C) == DISC_MAGIC && load_fst();
    if (!ok) {
        unmount();
        ps_mutex_unlock(&io_lock);
        OSReport("dvd: %s is not a GameCube disc\n", path);
        return false;
    }
    load_overrides();
    memcpy(&disc.id, header, sizeof(disc.id));
    ps_mutex_unlock(&io_lock);

    OSReport("dvd: %s: %.4s%.2s revision %d, %u entries\n", path, disc.id.gameName,
             disc.id.company, disc.id.gameVersion, disc.entries);
    if (memcmp(disc.id.gameName, "GALE", 4) != 0 || memcmp(disc.id.company, "01", 2) != 0 ||
        disc.id.gameVersion != 2)
    {
        OSReport("dvd: the decomp is Melee 1.02, GALE01 revision 2\n");
    }
    return true;
}

// The disc ID of an image or extracted folder, without mounting it.
static bool probe(const char* path, bool folder, DVDDiskID* id)
{
    char file[PATH_SIZE];
    u8 header[CISO_HEADER_SIZE];
    long at = 0;
    FILE* f;
    bool ok;

    if (folder) {
        snprintf(file, sizeof(file), "%s/sys/boot.bin", path);
        path = file;
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    ok = fread(header, 1, 0x20, f) == 0x20;
    // A CISO stores the disc from 0x8000 on, if its first block is present.
    if (ok && !folder && memcmp(header, "CISO", 4) == 0) {
        ok = fread(header + 0x20, 1, CISO_HEADER_SIZE - 0x20, f) == CISO_HEADER_SIZE - 0x20 &&
             header[8] == 1;
        at = CISO_HEADER_SIZE;
        ok = ok && fseek(f, at, SEEK_SET) == 0 && fread(header, 1, 0x20, f) == 0x20;
    }
    fclose(f);
    if (!ok || be32(header + 0x1C) != DISC_MAGIC) {
        return false;
    }
    memcpy(id, header, sizeof(*id));
    return true;
}

static bool has_disc_extension(const char* name)
{
    static const char* const exts[] = { ".iso", ".gcm", ".ciso" };
    size_t len = strlen(name);
    size_t i;

    for (i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t n = strlen(exts[i]);
        if (len > n && strcasecmp(name + len - n, exts[i]) == 0) {
            return true;
        }
    }
    return false;
}

// want: a game ID from disc.txt, or empty for GALE01 revision 2.
static bool is_wanted(const DVDDiskID* id, const char* want)
{
    if (want[0] != '\0') {
        return strncasecmp(id->gameName, want, 4) == 0 &&
               strncasecmp(id->company, want + 4, 2) == 0;
    }
    return memcmp(id->gameName, "GALE", 4) == 0 && memcmp(id->company, "01", 2) == 0 &&
           id->gameVersion == 2;
}

static bool scan(const char* dir, int depth, const char* want, char* out)
{
    DIR* d = opendir(dir);
    struct dirent* e;
    bool found = false;

    if (d == NULL) {
        return false;
    }
    while (!found && (e = readdir(d)) != NULL) {
        char path[PATH_SIZE];
        struct stat st;
        DVDDiskID id;
        bool folder;

        if (e->d_name[0] == '.' ||
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int) sizeof(path) ||
            stat(path, &st) != 0)
        {
            continue;
        }
        folder = S_ISDIR(st.st_mode);
        if ((folder || has_disc_extension(e->d_name)) && probe(path, folder, &id)) {
            OSReport("dvd: found %.4s%.2s revision %d at %s\n", id.gameName, id.company,
                     id.gameVersion, path);
            if (is_wanted(&id, want)) {
                snprintf(out, PATH_SIZE, "%s", path);
                found = true;
            }
        } else if (folder && depth < MAX_SCAN_DEPTH) {
            found = scan(path, depth + 1, want, out);
        }
    }
    closedir(d);
    return found;
}

bool ps3_dvd_mount_default(void)
{
    char want[PATH_SIZE] = "";
    char path[PATH_SIZE];
    FILE* f = fopen(PS3_APP_DIR "/disc.txt", "r");
    int i;

    if (f != NULL) {
        if (fgets(want, sizeof(want), f) != NULL) {
            want[strcspn(want, "\r\n")] = '\0';
        }
        fclose(f);
    }
    if (strchr(want, '/') != NULL) {
        return ps3_dvd_mount(want);
    }
    if (want[0] != '\0' && strlen(want) != 6) {
        OSReport("dvd: disc.txt holds \"%s\", which is neither a game ID nor a path\n", want);
        return false;
    }
    if (scan(PS3_APP_DIR "/games", 0, want, path)) {
        return ps3_dvd_mount(path);
    }
    for (i = 0; i < 8; i++) {
        char root[32];
        snprintf(root, sizeof(root), "/dev_usb%03d/games", i);
        if (scan(root, 0, want, path)) {
            return ps3_dvd_mount(path);
        }
    }
    OSReport("dvd: no %s disc in %s/games or /dev_usbNNN/games\n",
             want[0] != '\0' ? want : "GALE01 revision 2", PS3_APP_DIR);
    return false;
}

void ps3_dvd_set_notify(void (*fn)(void))
{
    notify = fn;
}

void ps3_dvd_dispatch(void)
{
    for (;;) {
        BOOL enabled = OSDisableInterrupts();
        DVDFileInfo* file;
        DVDCallback callback;
        s32 result;

        if (pending_head == pending_tail) {
            OSRestoreInterrupts(enabled);
            return;
        }
        file = pending[pending_head % MAX_PENDING].file;
        callback = pending[pending_head % MAX_PENDING].callback;
        result = pending[pending_head % MAX_PENDING].result;
        pending_head++;
        file->cb.state = DVD_STATE_END;
        OSRestoreInterrupts(enabled);
        ps3_diag.dvd_callbacks++;
        ps3_diag.intr_site = "DVD callback";
        callback(result, file);
    }
}

static BOOL post(DVDFileInfo* file, DVDCallback callback, s32 result)
{
    BOOL enabled = OSDisableInterrupts();

    if (pending_tail - pending_head == MAX_PENDING) {
        OSRestoreInterrupts(enabled);
        return FALSE;
    }
    pending[pending_tail % MAX_PENDING].file = file;
    pending[pending_tail % MAX_PENDING].callback = callback;
    pending[pending_tail % MAX_PENDING].result = result;
    pending_tail++;
    file->cb.state = DVD_STATE_BUSY;
    OSRestoreInterrupts(enabled);
    if (notify != NULL) {
        notify();
    }
    return TRUE;
}

static void raise_dvd(void)
{
    ps3_intr_raise(PS3_INTR_DVD);
}

static bool read_file(DVDFileInfo* file, void* addr, s32 length, s32 offset)
{
    bool ok = disc.source != SRC_NONE && length >= 0 && offset >= 0 && (u32) offset <= file->length;

    if (ok) {
        ps_mutex_lock(&io_lock);
        if (file->mod_override) {
            ok = override_read(file->startAddr, find_override(file->startAddr), (u32) offset, addr,
                               (u32) length);
        } else if (disc.source == SRC_FOLDER) {
            ok = folder_read(file->startAddr, (u32) offset, addr, (u32) length);
        } else {
            ok = image_read((u64) file->startAddr + (u32) offset, addr, (u32) length);
        }
        ps_mutex_unlock(&io_lock);
    }
    if (!ok) {
        OSReport("dvd: reading %d bytes at %d failed\n", length, offset);
    } else {
        ps3_mem_written(addr, (u32) length);
    }
    return ok;
}

// Reads in request order, so the callbacks keep that order too.
static void reader_main(void* arg)
{
    for (;;) {
        DVDFileInfo* file;
        void* addr;
        s32 length, offset, result;
        DVDCallback callback;

        ps_mutex_lock(&req_lock);
        while (req_head == req_tail) {
            ps_cond_wait(&req_cond, &req_lock);
        }
        file = requests[req_head % MAX_PENDING].file;
        addr = requests[req_head % MAX_PENDING].addr;
        length = requests[req_head % MAX_PENDING].length;
        offset = requests[req_head % MAX_PENDING].offset;
        callback = requests[req_head % MAX_PENDING].callback;
        ps_mutex_unlock(&req_lock);
        result = read_file(file, addr, length, offset) ? length : DVD_RESULT_FATAL_ERROR;
        // Full only while interrupts stay off: wait for the dispatch to make room.
        while (!post(file, callback, result)) {
            ps_mutex_lock(&req_lock);
            ps_cond_timedwait(&req_cond, &req_lock, 1000);
            ps_mutex_unlock(&req_lock);
        }
        ps_mutex_lock(&req_lock);
        req_head++;
        ps_cond_broadcast(&req_cond);
        ps_mutex_unlock(&req_lock);
    }
}

void DVDInit(void)
{
    static bool started;

    ps3_intr_set_handler(PS3_INTR_DVD, ps3_dvd_dispatch);
    ps3_dvd_set_notify(raise_dvd);
    if (disc.source == SRC_NONE) {
        ps3_dvd_mount_default();
    }
    if (!started) {
        started = true;
        ps_thread_start(reader_main, NULL, "DVD");
    }
}

static s32 path_to_entry(const char* path)
{
    u32 cur = 0;

    if (disc.source == SRC_NONE) {
        return -1;
    }
    // Melee never calls DVDChangeDir, so every path starts at the root.
    while (*path != '\0') {
        const char* end;
        size_t len;
        u32 i;

        while (*path == '/') {
            path++;
        }
        if (*path == '\0') {
            break;
        }
        end = strchr(path, '/');
        len = end != NULL ? (size_t) (end - path) : strlen(path);
        if (len == 2 && path[0] == '.' && path[1] == '.') {
            cur = disc.parent[cur];
        } else if (len != 1 || path[0] != '.') {
            if (!entry_is_dir(cur)) {
                return -1;
            }
            // The SDK compares names without case.
            for (i = cur + 1; i < entry_size(cur); i = entry_is_dir(i) ? entry_size(i) : i + 1) {
                const char* name = entry_name(i);
                if (strncasecmp(name, path, len) == 0 && name[len] == '\0') {
                    break;
                }
            }
            if (i >= entry_size(cur)) {
                return -1;
            }
            cur = i;
        }
        path += len;
    }
    return (s32) cur;
}

// An entry number for a mod file that the disc does not have.
static s32 virtual_entry(const char* path)
{
    char vpath[PATH_SIZE];
    u32 i;

    if (snprintf(vpath, sizeof(vpath), "%s%s", path[0] == '/' ? "" : "/", path) >=
        (int) sizeof(vpath))
    {
        return -1;
    }
    for (i = 0; i < overrides.count; i++) {
        if (overrides.files[i].entry == 0 && strcasecmp(overrides.files[i].name, vpath) == 0) {
            return (s32) (disc.entries + i);
        }
    }
    return -1;
}

// Each path in the log, as a trail of what the game loads (step 3 diagnostics).
s32 DVDConvertPathToEntrynum(const char* path)
{
    s32 entry;

    ps_mutex_lock(&io_lock);
    entry = path_to_entry(path);
    if (entry < 0) {
        entry = virtual_entry(path);
    }
    ps_mutex_unlock(&io_lock);
    OSReport("dvd: %s -> %d\n", path, entry);
    return entry;
}

BOOL DVDFastOpen(s32 entrynum, DVDFileInfo* fileInfo)
{
    Override* ov;
    BOOL ok = TRUE;

    if (disc.source == SRC_NONE || entrynum <= 0) {
        return FALSE;
    }
    ps_mutex_lock(&io_lock);
    if ((u32) entrynum < disc.entries && entry_is_dir((u32) entrynum)) {
        ps_mutex_unlock(&io_lock);
        return FALSE;
    }
    ov = find_override((u32) entrynum);
    if (ov != NULL) {
        // A mod file has no disc offset, so startAddr holds the entry too.
        fileInfo->startAddr = (u32) entrynum;
        fileInfo->length = ov->size;
        fileInfo->mod_override = TRUE;
    } else if ((u32) entrynum < disc.entries) {
        // A folder has no disc offsets, so startAddr holds the entry there.
        fileInfo->startAddr =
            disc.source == SRC_FOLDER ? (u32) entrynum : entry_offset((u32) entrynum);
        fileInfo->length = entry_size((u32) entrynum);
        fileInfo->mod_override = FALSE;
    } else {
        ok = FALSE;
    }
    ps_mutex_unlock(&io_lock);
    if (!ok) {
        return FALSE;
    }
    fileInfo->callback = NULL;
    fileInfo->cb.state = DVD_STATE_END;
    return TRUE;
}

BOOL DVDClose(DVDFileInfo* fileInfo)
{
    return TRUE;
}

BOOL DVDReadAsyncPrio(DVDFileInfo* fileInfo, void* addr, s32 length, s32 offset,
                      DVDCallback callback, s32 prio)
{
    ps3_diag.dvd_reads++;
    fileInfo->callback = callback;
    if (callback == NULL) {
        return read_file(fileInfo, addr, length, offset);
    }
    ps_mutex_lock(&req_lock);
    while (req_tail - req_head == MAX_PENDING) {
        ps_cond_wait(&req_cond, &req_lock);
    }
    requests[req_tail % MAX_PENDING].file = fileInfo;
    requests[req_tail % MAX_PENDING].addr = addr;
    requests[req_tail % MAX_PENDING].length = length;
    requests[req_tail % MAX_PENDING].offset = offset;
    requests[req_tail % MAX_PENDING].callback = callback;
    req_tail++;
    fileInfo->cb.state = DVD_STATE_BUSY;
    ps_cond_broadcast(&req_cond);
    ps_mutex_unlock(&req_lock);
    return TRUE;
}

DVDDiskID* DVDGetCurrentDiskID(void)
{
    return &disc.id;
}

// Reads never wait for a drive, and no cover opens.
long DVDGetDriveStatus(void)
{
    return DVD_STATE_END;
}

BOOL DVDCheckDisk(void)
{
    return disc.source != SRC_NONE;
}

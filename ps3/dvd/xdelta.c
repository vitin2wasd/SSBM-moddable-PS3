// A small VCDIFF (RFC 3284) decoder for xdelta3 patches. It reads the target from the
// source file and builds the patched target in memory.
#include "xdelta.h"

#include <stdlib.h>
#include <string.h>

#define VCD_MAGIC0 0xD6
#define VCD_MAGIC1 0xC3
#define VCD_MAGIC2 0xC4

#define VCD_DECOMPRESS 0x01
#define VCD_CODETABLE 0x02
#define VCD_APPHEADER 0x04

#define VCD_SOURCE 0x01
#define VCD_TARGET 0x02
#define VCD_ADLER32 0x04

#define VCD_SELF 0
#define VCD_HERE 1
#define VCD_NEAR_MODES 4
#define VCD_SAME_MODES 3
#define VCD_SAME_START (2 + VCD_NEAR_MODES)
#define VCD_TOTAL_MODES (VCD_SAME_START + VCD_SAME_MODES)

#define XD_NOOP 0
#define XD_ADD 1
#define XD_RUN 2
#define XD_COPY 3

#define XD_MIN_MATCH 4
#define XD_SAME_SIZE (VCD_SAME_MODES * 256)

typedef struct XInst {
    uint8_t type;
    uint8_t mode;
    uint32_t size;
} XInst;

typedef struct XHeader {
    const uint8_t* windows;
    const uint8_t* app;
    size_t app_size;
} XHeader;

static bool read_varint(const uint8_t** p, const uint8_t* end, uint32_t* out)
{
    uint64_t value = 0;
    int i;

    for (i = 0; i < 5; i++) {
        uint8_t b;

        if (*p >= end) {
            return false;
        }
        b = *(*p)++;
        value = (value << 7) | (b & 0x7F);
        if ((b & 0x80) == 0) {
            if (value > 0xFFFFFFFFull) {
                return false;
            }
            *out = (uint32_t) value;
            return true;
        }
    }
    return false;
}

static bool parse_header(const uint8_t* delta, size_t size, XHeader* h)
{
    const uint8_t* p;
    const uint8_t* end = delta + size;
    uint8_t ind;
    uint32_t len;

    memset(h, 0, sizeof(*h));
    if (delta == NULL || size < 5 || delta[0] != VCD_MAGIC0 || delta[1] != VCD_MAGIC1 ||
        delta[2] != VCD_MAGIC2 || delta[3] != 0) {
        return false;
    }
    p = delta + 4;
    ind = *p++;
    if ((ind & ~0x07u) != 0) {
        return false;
    }
    if (ind & VCD_DECOMPRESS) {
        // No secondary compressor is supported.
        if (p >= end || *p++ != 0) {
            return false;
        }
    }
    if (ind & VCD_CODETABLE) {
        if (!read_varint(&p, end, &len) || len > (size_t) (end - p)) {
            return false;
        }
        // Custom code tables are not supported. Skip the table and reject later if used.
        p += len;
        return false;
    }
    if (ind & VCD_APPHEADER) {
        if (!read_varint(&p, end, &len) || len > (size_t) (end - p)) {
            return false;
        }
        h->app = p;
        h->app_size = len;
        p += len;
    }
    h->windows = p;
    return true;
}

static void copy_field(const uint8_t* start, const uint8_t* end, char* out, size_t out_size)
{
    size_t n = 0;

    if (out != NULL && out_size != 0) {
        out[0] = '\0';
    }
    if (out == NULL || out_size == 0) {
        return;
    }
    while (start < end && n + 1 < out_size) {
        uint8_t c = *start++;

        if (c == '\0' || c == '\r' || c == '\n') {
            break;
        }
        out[n++] = (char) c;
    }
    out[n] = '\0';
}

bool ps3_xdelta_names(const uint8_t* delta, size_t delta_size, char* target, size_t target_size,
                      char* source, size_t source_size)
{
    XHeader h;
    const uint8_t* start;
    const uint8_t* end;
    const uint8_t* fields[4];
    size_t lengths[4];
    int count = 0;
    bool found = false;

    if (target != NULL && target_size != 0) {
        target[0] = '\0';
    }
    if (source != NULL && source_size != 0) {
        source[0] = '\0';
    }
    if (!parse_header(delta, delta_size, &h) || h.app == NULL || h.app_size == 0) {
        return false;
    }
    start = h.app;
    end = h.app + h.app_size;
    while (start <= end && count < 4) {
        const uint8_t* slash = memchr(start, '/', (size_t) (end - start));

        fields[count] = start;
        lengths[count] = slash != NULL ? (size_t) (slash - start) : (size_t) (end - start);
        count++;
        if (slash == NULL) {
            break;
        }
        start = slash + 1;
    }
    // xdelta3 writes target/compressor/source/compressor.
    if (count >= 2 && lengths[0] != 0 && target != NULL && target_size != 0) {
        copy_field(fields[0], fields[0] + lengths[0], target, target_size);
        found = true;
    }
    if (count >= 4 && lengths[2] != 0 && source != NULL && source_size != 0) {
        copy_field(fields[2], fields[2] + lengths[2], source, source_size);
        found = true;
    }
    return found;
}

static void decode_opcode(uint8_t code, XInst* a, XInst* b)
{
    a->type = XD_NOOP;
    a->mode = 0;
    a->size = 0;
    *b = *a;

    if (code == 0) {
        a->type = XD_RUN;
    } else if (code <= 18) {
        a->type = XD_ADD;
        a->size = (uint32_t) code - 1;
    } else if (code <= 162) {
        uint32_t x = (uint32_t) code - 19;

        a->type = XD_COPY;
        a->mode = (uint8_t) (x / 16);
        a->size = (x % 16) == 0 ? 0 : (x % 16) + 3;
    } else if (code <= 246) {
        uint32_t x = (uint32_t) code - 163;
        uint32_t mode, base, within;

        if (x < 72) {
            mode = x / 12;
            base = 163 + mode * 12;
            within = (uint32_t) code - base;
            a->type = XD_ADD;
            a->size = within / 3 + 1;
            b->type = XD_COPY;
            b->mode = (uint8_t) mode;
            b->size = within % 3 + XD_MIN_MATCH;
        } else {
            mode = 6 + (x - 72) / 4;
            base = 235 + (mode - 6) * 4;
            within = (uint32_t) code - base;
            a->type = XD_ADD;
            a->size = within + 1;
            b->type = XD_COPY;
            b->mode = (uint8_t) mode;
            b->size = XD_MIN_MATCH;
        }
    } else {
        a->type = XD_COPY;
        a->mode = (uint8_t) ((uint32_t) code - 247);
        a->size = XD_MIN_MATCH;
        b->type = XD_ADD;
        b->size = 1;
    }
}

static uint32_t adler32(const uint8_t* data, size_t size)
{
    uint32_t a = 1, b = 0;

    while (size-- != 0) {
        a += *data++;
        if (a >= 65521) {
            a -= 65521;
        }
        b += a;
        if (b >= 65521) {
            b -= 65521;
        }
    }
    return (b << 16) | a;
}

static bool grow_buffer(uint8_t** buf, size_t* capacity, size_t need)
{
    size_t cap = *capacity;
    uint8_t* grown;

    if (need <= cap) {
        return true;
    }
    if (cap == 0) {
        cap = 0x10000;
    }
    while (cap < need) {
        if (cap > 0x7FFFFFFFu / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    grown = realloc(*buf, cap);
    if (grown == NULL) {
        return false;
    }
    *buf = grown;
    *capacity = cap;
    return true;
}

static bool exec_inst(XInst inst, const uint8_t** inst_p, const uint8_t* inst_end,
                      const uint8_t** data_p, const uint8_t* data_end, const uint8_t** addr_p,
                      const uint8_t* addr_end, const uint8_t* source, size_t source_size,
                      uint8_t* out, size_t tgt_len, size_t* pos_p, uint32_t* near,
                      uint32_t* next_slot, uint32_t* same)
{
    size_t pos = *pos_p;
    size_t size;
    uint32_t address = 0;

    if (inst.type == XD_NOOP) {
        return true;
    }
    if (inst.size == 0) {
        if (!read_varint(inst_p, inst_end, &inst.size)) {
            return false;
        }
    }
    size = inst.size;
    if (size > tgt_len - pos) {
        return false;
    }
    if (inst.type == XD_COPY) {
        uint64_t here = (uint64_t) source_size + pos;
        uint32_t v;

        if (inst.mode == VCD_SELF) {
            if (!read_varint(addr_p, addr_end, &v)) {
                return false;
            }
            address = v;
        } else if (inst.mode == VCD_HERE) {
            if (!read_varint(addr_p, addr_end, &v) || v > here) {
                return false;
            }
            address = (uint32_t) (here - v);
        } else if (inst.mode < VCD_SAME_START) {
            if (!read_varint(addr_p, addr_end, &v)) {
                return false;
            }
            if ((uint64_t) near[inst.mode - 2] + v > 0xFFFFFFFFull) {
                return false;
            }
            address = near[inst.mode - 2] + v;
        } else if (inst.mode < VCD_TOTAL_MODES) {
            uint8_t low;

            if (*addr_p >= addr_end) {
                return false;
            }
            low = *(*addr_p)++;
            address = same[(inst.mode - VCD_SAME_START) * 256 + low];
        } else {
            return false;
        }
        near[*next_slot] = address;
        *next_slot = (*next_slot + 1) % VCD_NEAR_MODES;
        same[address % XD_SAME_SIZE] = address;
        if ((uint64_t) address >= (uint64_t) source_size + pos) {
            return false;
        }
        if (address < source_size && size > source_size - address) {
            return false;
        }
        for (size_t i = 0; i < size; i++) {
            uint64_t at = (uint64_t) address + i;
            uint8_t value;

            if (at < source_size) {
                value = source[at];
            } else {
                uint64_t target_at = at - source_size;

                if (target_at >= pos + i) {
                    return false;
                }
                value = out[target_at];
            }
            out[pos + i] = value;
        }
        pos += size;
    } else if (inst.type == XD_ADD) {
        if (size > (size_t) (data_end - *data_p)) {
            return false;
        }
        memcpy(out + pos, *data_p, size);
        *data_p += size;
        pos += size;
    } else if (inst.type == XD_RUN) {
        uint8_t value;

        if (*data_p >= data_end) {
            return false;
        }
        value = *(*data_p)++;
        memset(out + pos, value, size);
        pos += size;
    } else {
        return false;
    }
    *pos_p = pos;
    return true;
}

bool ps3_xdelta_apply(const uint8_t* delta, size_t delta_size, const uint8_t* source,
                      size_t source_size, uint8_t** out, size_t* out_size)
{
    XHeader h;
    const uint8_t* p;
    const uint8_t* end = delta + delta_size;
    uint8_t* result = NULL;
    size_t capacity = 0, total = 0;

    if (out == NULL || out_size == NULL) {
        return false;
    }
    *out = NULL;
    *out_size = 0;
    if (source_size > 0x7FFFFFFFu || !parse_header(delta, delta_size, &h)) {
        return false;
    }
    p = h.windows;
    while (p < end) {
        uint8_t win_ind = *p++;
        uint8_t delta_ind;
        uint32_t copy_len = 0, copy_off = 0, delta_len, tgt_len;
        uint32_t data_len, inst_len, addr_len, checksum = 0;
        const uint8_t* wend;
        const uint8_t* wp;
        const uint8_t* data;
        const uint8_t* data_end;
        const uint8_t* inst;
        const uint8_t* inst_end;
        const uint8_t* addr;
        const uint8_t* addr_end;
        const uint8_t* copy_src = NULL;
        uint32_t near[VCD_NEAR_MODES] = { 0, 0, 0, 0 };
        uint32_t next_slot = 0;
        uint32_t same[XD_SAME_SIZE];
        size_t pos = 0;

        if ((win_ind & ~0x07u) != 0 || (win_ind & VCD_TARGET) != 0) {
            goto fail;
        }
        if (win_ind & VCD_SOURCE) {
            if (!read_varint(&p, end, &copy_len) || !read_varint(&p, end, &copy_off)) {
                goto fail;
            }
        }
        if (!read_varint(&p, end, &delta_len) || delta_len > (size_t) (end - p)) {
            goto fail;
        }
        wend = p + delta_len;
        wp = p;
        if (!read_varint(&wp, wend, &tgt_len)) {
            goto fail;
        }
        if (wp >= wend) {
            goto fail;
        }
        delta_ind = *wp++;
        if (delta_ind != 0) {
            goto fail;
        }
        if (!read_varint(&wp, wend, &data_len) || !read_varint(&wp, wend, &inst_len) ||
            !read_varint(&wp, wend, &addr_len)) {
            goto fail;
        }
        if (win_ind & VCD_ADLER32) {
            if ((size_t) (wend - wp) < 4) {
                goto fail;
            }
            checksum = (uint32_t) wp[0] << 24 | (uint32_t) wp[1] << 16 | (uint32_t) wp[2] << 8 | wp[3];
            wp += 4;
        }
        if ((uint64_t) data_len + inst_len + addr_len != (uint64_t) (wend - wp)) {
            goto fail;
        }
        if (win_ind & VCD_SOURCE) {
            if (copy_off > source_size || copy_len > source_size - copy_off) {
                goto fail;
            }
            copy_src = source != NULL ? source + copy_off : NULL;
        }
        if (total > 0x7FFFFFFFu || tgt_len > 0x7FFFFFFFu - total) {
            goto fail;
        }
        if (!grow_buffer(&result, &capacity, total + tgt_len)) {
            goto fail;
        }
        data = wp;
        data_end = data + data_len;
        inst = data_end;
        inst_end = inst + inst_len;
        addr = inst_end;
        addr_end = addr + addr_len;
        memset(same, 0, sizeof(same));
        while (inst < inst_end) {
            XInst a, b;
            uint8_t code = *inst++;

            decode_opcode(code, &a, &b);
            if (!exec_inst(a, &inst, inst_end, &data, data_end, &addr, addr_end, copy_src,
                           copy_len, result + total, tgt_len, &pos, near, &next_slot, same) ||
                !exec_inst(b, &inst, inst_end, &data, data_end, &addr, addr_end, copy_src,
                           copy_len, result + total, tgt_len, &pos, near, &next_slot, same)) {
                goto fail;
            }
        }
        if (pos != tgt_len || data != data_end || addr != addr_end) {
            goto fail;
        }
        if ((win_ind & VCD_ADLER32) != 0 && adler32(result + total, tgt_len) != checksum) {
            goto fail;
        }
        total += tgt_len;
        p = wend;
    }
    if (p != end) {
        goto fail;
    }
    if (result == NULL) {
        result = malloc(1);
        if (result == NULL) {
            return false;
        }
    }
    *out = result;
    *out_size = total;
    return true;

fail:
    free(result);
    return false;
}

/*
 * memscan.c - the guest memory value scanner; see memscan.h.
 *
 * Idea from LegendaryXP's MechAssault2-recomp RECOMP_MEMSCAN (MIT,
 * (c) 2026 thebe); written here.
 */
#include "memscan.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

void memscan_init(MemScan *s)
{
    memset(s, 0, sizeof *s);
}

void memscan_free(MemScan *s)
{
    free(s->prev);
    free(s->cand);
    s->prev = s->cand = NULL;
    s->active = 0;
    s->count = 0;
}

int memscan_parse_type(const char *n, MemScanType *t, unsigned *size)
{
    static const struct { const char *name; MemScanType t; unsigned size; } k[] = {
        {"u8", MS_U8, 1}, {"u16", MS_U16, 2}, {"u32", MS_U32, 4},
        {"s8", MS_S8, 1}, {"s16", MS_S16, 2}, {"s32", MS_S32, 4}, {"f32", MS_F32, 4},
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (!strcmp(n, k[i].name)) {
            *t = k[i].t;
            *size = k[i].size;
            return 0;
        }
    return -1;
}

static const char *type_name(MemScanType t)
{
    static const char *n[] = {"u8", "u16", "u32", "s8", "s16", "s32", "f32"};
    return n[t];
}

static double slot_value(MemScanType t, const uint8_t *p)
{
    switch (t) {
    case MS_U8:  return p[0];
    case MS_S8:  return (int8_t)p[0];
    case MS_U16: { uint16_t v; memcpy(&v, p, 2); return v; }
    case MS_S16: { int16_t v; memcpy(&v, p, 2); return v; }
    case MS_U32: { uint32_t v; memcpy(&v, p, 4); return v; }
    case MS_S32: { int32_t v; memcpy(&v, p, 4); return v; }
    case MS_F32: { float v; memcpy(&v, p, 4); return v; }
    }
    return 0;
}

static int parse_value(MemScanType t, const char *s, double *v)
{
    char *end;
    if (!s || !*s)
        return -1;
    if (t == MS_F32) {
        *v = strtod(s, &end);
    } else if (*s == '-') {
        *v = (double)strtoll(s, &end, 0);
    } else {
        *v = (double)strtoull(s, &end, 0);
    }
    return end == s || *end ? -1 : 0;
}

/* equal as the type compares: floats within a small relative tolerance */
static int same(MemScanType t, double a, double b)
{
    if (t == MS_F32) {
        if (isnan(a) || isnan(b))
            return 0;
        return fabs(a - b) <= 1e-6 * (fabs(b) > 1.0 ? fabs(b) : 1.0);
    }
    return a == b;
}

#define BIT(c, i)     ((c)[(i) >> 3] & (1u << ((i) & 7)))
#define CLEAR(c, i)   ((c)[(i) >> 3] &= (uint8_t)~(1u << ((i) & 7)))

long memscan_find(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                  MemScanType t, const char *value, FILE *out)
{
    unsigned size = t == MS_U8 || t == MS_S8 ? 1 : t == MS_U16 || t == MS_S16 ? 2 : 4;
    uint64_t lo = s->range_lo ? s->range_lo : base_va;
    uint64_t hi = s->range_hi ? s->range_hi : (uint64_t)base_va + len;
    uint32_t lo_s, hi_s, rlo = s->range_lo, rhi = s->range_hi;
    double want = 0;
    size_t slots, i;

    if (value && parse_value(t, value, &want)) {
        fprintf(out, "[MEMSCAN] not a %s value: %s\n", type_name(t), value);
        return -1;
    }
    if (lo < base_va)
        lo = base_va;
    if (hi > (uint64_t)base_va + len)
        hi = (uint64_t)base_va + len;
    lo_s = (uint32_t)((lo + size - 1) / size * size);
    hi_s = (uint32_t)(hi / size * size);
    if (hi_s <= lo_s) {
        fprintf(out, "[MEMSCAN] empty range\n");
        return -1;
    }
    memscan_free(s);
    s->range_lo = rlo;
    s->range_hi = rhi;
    s->type = t;
    s->size = size;
    s->base_va = lo_s;
    s->len = hi_s - lo_s;
    slots = s->len / size;
    s->prev = (uint8_t *)malloc(s->len);
    s->cand = (uint8_t *)calloc((slots + 7) / 8, 1);
    if (!s->prev || !s->cand) {
        memscan_free(s);
        fprintf(out, "[MEMSCAN] out of memory for %zu bytes\n", (size_t)(hi_s - lo_s));
        return -1;
    }
    memcpy(s->prev, mem + (lo_s - base_va), s->len);
    for (i = 0; i < slots; i++)
        if (!value || same(t, slot_value(t, s->prev + i * size), want)) {
            s->cand[i >> 3] |= (uint8_t)(1u << (i & 7));
            s->count++;
        }
    s->active = 1;
    fprintf(out, "[MEMSCAN] find %s %s: %zu candidates in 0x%08X-0x%08X\n", type_name(t),
            value ? value : "(any)", s->count, lo_s, hi_s);
    return (long)s->count;
}

typedef enum { OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_CHANGED, OP_UNCHANGED,
               OP_INC, OP_DEC, OP_INCBY, OP_DECBY } Op;

static int parse_op(const char *n, Op *op, int *needs_value)
{
    static const struct { const char *name; Op op; int v; } k[] = {
        {"eq", OP_EQ, 1}, {"ne", OP_NE, 1}, {"lt", OP_LT, 1}, {"le", OP_LE, 1},
        {"gt", OP_GT, 1}, {"ge", OP_GE, 1}, {"changed", OP_CHANGED, 0},
        {"unchanged", OP_UNCHANGED, 0}, {"inc", OP_INC, 0}, {"dec", OP_DEC, 0},
        {"incby", OP_INCBY, 1}, {"decby", OP_DECBY, 1},
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (!strcmp(n, k[i].name)) {
            *op = k[i].op;
            *needs_value = k[i].v;
            return 0;
        }
    return -1;
}

static int keep(MemScanType t, Op op, double now, double was, double v)
{
    switch (op) {
    case OP_EQ:        return same(t, now, v);
    case OP_NE:        return !same(t, now, v);
    case OP_LT:        return now < v;
    case OP_LE:        return now <= v || same(t, now, v);
    case OP_GT:        return now > v;
    case OP_GE:        return now >= v || same(t, now, v);
    case OP_CHANGED:   return !same(t, now, was) && !(isnan(now) && isnan(was));
    case OP_UNCHANGED: return same(t, now, was) || (isnan(now) && isnan(was));
    case OP_INC:       return now > was;
    case OP_DEC:       return now < was;
    case OP_INCBY:     return same(t, now - was, v);
    case OP_DECBY:     return same(t, was - now, v);
    }
    return 0;
}

long memscan_next(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                  const char *opname, const char *value, FILE *out)
{
    Op op;
    int needs;
    double v = 0;
    size_t slots, i;
    const uint8_t *now;

    if (!s->active) {
        fprintf(out, "[MEMSCAN] no scan: find first\n");
        return -1;
    }
    if (!opname || parse_op(opname, &op, &needs)) {
        fprintf(out, "[MEMSCAN] unknown op %s\n", opname ? opname : "(none)");
        return -1;
    }
    if (needs && parse_value(s->type, value, &v)) {
        fprintf(out, "[MEMSCAN] %s needs a %s value\n", opname, type_name(s->type));
        return -1;
    }
    if (s->base_va < base_va || (uint64_t)s->base_va + s->len > (uint64_t)base_va + len) {
        fprintf(out, "[MEMSCAN] the scan's region is no longer readable\n");
        return -1;
    }
    now = mem + (s->base_va - base_va);
    slots = s->len / s->size;
    s->count = 0;
    for (i = 0; i < slots; i++) {
        if (!BIT(s->cand, i))
            continue;
        if (keep(s->type, op, slot_value(s->type, now + i * s->size),
                 slot_value(s->type, s->prev + i * s->size), v))
            s->count++;
        else
            CLEAR(s->cand, i);
    }
    memcpy(s->prev, now, s->len);
    fprintf(out, "[MEMSCAN] next %s%s%s: %zu candidates\n", opname, needs ? " " : "",
            needs ? value : "", s->count);
    return (long)s->count;
}

static void print_value(FILE *out, MemScanType t, const uint8_t *p)
{
    double d = slot_value(t, p);
    if (t == MS_F32)
        fprintf(out, "%g", d);
    else if (t == MS_S8 || t == MS_S16 || t == MS_S32)
        fprintf(out, "%lld", (long long)d);
    else
        fprintf(out, "%llu (0x%llX)", (unsigned long long)d, (unsigned long long)d);
}

size_t memscan_list(const MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                    size_t max, FILE *out)
{
    size_t slots, i, shown = 0;
    const uint8_t *now;

    if (!s->active) {
        fprintf(out, "[MEMSCAN] no scan: find first\n");
        return 0;
    }
    if (s->base_va < base_va || (uint64_t)s->base_va + s->len > (uint64_t)base_va + len)
        return 0;
    now = mem + (s->base_va - base_va);
    slots = s->len / s->size;
    for (i = 0; i < slots && shown < max; i++) {
        if (!BIT(s->cand, i))
            continue;
        fprintf(out, "[MEMSCAN]   0x%08X = ", (unsigned)(s->base_va + i * s->size));
        print_value(out, s->type, now + i * s->size);
        fprintf(out, " (was ");
        print_value(out, s->type, s->prev + i * s->size);
        fprintf(out, ")\n");
        shown++;
    }
    if (shown < s->count)
        fprintf(out, "[MEMSCAN]   ... %zu more\n", s->count - shown);
    return shown;
}

int memscan_dump(const uint8_t *mem, uint32_t base_va, size_t len, uint32_t lo, uint32_t hi,
                 const char *path)
{
    MemScanDumpHeader h;
    FILE *f;
    uint64_t a = lo ? lo : base_va, b = hi ? hi : (uint64_t)base_va + len;
    int ok;

    if (a < base_va)
        a = base_va;
    if (b > (uint64_t)base_va + len)
        b = (uint64_t)base_va + len;
    if (b <= a || !(f = fopen(path, "wb")))
        return -1;
    memcpy(h.magic, MEMSCAN_DUMP_MAGIC, 8);
    h.base_va = (uint32_t)a;
    h.size = (uint32_t)(b - a);
    ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(mem + (a - base_va), 1, (size_t)(b - a), f) == b - a;
    return fclose(f) == 0 && ok ? 0 : -1;
}

int memscan_command(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                    const char *line, FILE *out)
{
    char buf[512], *w[4] = {0};
    int n = 0;
    char *p;

    snprintf(buf, sizeof buf, "%s", line);
    for (p = buf; *p && n < 4;) {
        while (*p && isspace((unsigned char)*p))
            p++;
        if (!*p || *p == '#')
            break;
        w[n++] = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
        if (*p)
            *p++ = 0;
    }
    if (!n)
        return 0;
    if (!strcmp(w[0], "find")) {
        MemScanType t;
        unsigned size;
        if (!w[1] || memscan_parse_type(w[1], &t, &size)) {
            fprintf(out, "[MEMSCAN] find <u8|u16|u32|s8|s16|s32|f32> [value]\n");
            return -1;
        }
        return memscan_find(s, mem, base_va, len, t, w[2], out) < 0 ? -1 : 0;
    }
    if (!strcmp(w[0], "next"))
        return memscan_next(s, mem, base_va, len, w[1], w[2], out) < 0 ? -1 : 0;
    if (!strcmp(w[0], "list")) {
        memscan_list(s, mem, base_va, len, w[1] ? strtoul(w[1], NULL, 0) : 20, out);
        return 0;
    }
    if (!strcmp(w[0], "count")) {
        fprintf(out, "[MEMSCAN] %zu candidates\n", s->active ? s->count : 0);
        return 0;
    }
    if (!strcmp(w[0], "range") && w[1] && w[2]) {
        s->range_lo = (uint32_t)strtoul(w[1], NULL, 0);
        s->range_hi = (uint32_t)strtoul(w[2], NULL, 0);
        fprintf(out, "[MEMSCAN] range 0x%08X-0x%08X for the next find\n", s->range_lo, s->range_hi);
        return 0;
    }
    if (!strcmp(w[0], "dump") && w[1]) {
        if (memscan_dump(mem, base_va, len, s->range_lo, s->range_hi, w[1])) {
            fprintf(out, "[MEMSCAN] could not write %s\n", w[1]);
            return -1;
        }
        fprintf(out, "[MEMSCAN] dumped to %s\n", w[1]);
        return 0;
    }
    fprintf(out, "[MEMSCAN] unknown command: %s (find, next, list, count, range, dump)\n", w[0]);
    return -1;
}

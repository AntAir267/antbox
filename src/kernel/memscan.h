/*
 * memscan.h - find the guest memory that holds a value, cheat-engine style
 * (memscan.c; the runtime side is guest_memscan.c).
 *
 * A scan keeps a candidate set over one region of guest memory: every
 * aligned slot of the chosen type, or those holding a value. Each "next"
 * narrows it by comparing the slots now with the snapshot the last step
 * took: unchanged, changed, increased, decreased, by how much, or against a
 * value. A few steps while the title's number changes in front of you (a
 * score, a lap count, a health bar) leave the address that holds it.
 *
 * Commands (memscan_command), one per line:
 *   find <type> [value]   start over: slots holding value (every slot if none)
 *   next <op> [value]     narrow: eq ne lt le gt ge <value>; changed unchanged
 *                         inc dec; incby decby <value>
 *   list [n]              the first n candidates (20) with their values
 *   count                 how many are left
 *   range <lo> <hi>       the region the next find scans (default: all of RAM)
 *   dump <path>           write the region as a dump for tools/memscan_diff.py
 * Types: u8 u16 u32 s8 s16 s32 f32. Numbers in C syntax (0x.. for hex).
 *
 * Needs only the C library: tests/memscan runs it on a buffer.
 * The idea is the RECOMP_MEMSCAN snapshots of LegendaryXP's
 * MechAssault2-recomp (MIT, (c) 2026 thebe), which compared four timed
 * snapshots of guest RAM as floats; this is the interactive form.
 */
#ifndef XBOXRECOMP_MEMSCAN_H
#define XBOXRECOMP_MEMSCAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum { MS_U8, MS_U16, MS_U32, MS_S8, MS_S16, MS_S32, MS_F32 } MemScanType;

typedef struct {
    MemScanType type;
    unsigned size;          /* bytes per slot */
    uint32_t base_va;       /* region of the current scan */
    size_t len;
    uint8_t *prev;          /* the region at the last step */
    uint8_t *cand;          /* one bit per slot */
    size_t count;
    int active;
    uint32_t range_lo, range_hi;  /* the next find's region; 0,0 = the caller's */
} MemScan;

/* dump files: this header, then the region's bytes */
#define MEMSCAN_DUMP_MAGIC "XRMEMDMP"
typedef struct {
    char magic[8];
    uint32_t base_va;
    uint32_t size;
} MemScanDumpHeader;

void   memscan_init(MemScan *s);
void   memscan_free(MemScan *s);
int    memscan_parse_type(const char *name, MemScanType *t, unsigned *size);

/* mem is the guest's memory at VA base_va, len bytes (the whole window the
 * runtime can read). Returns the candidates left, or -1 on a bad argument
 * (a message goes to out). */
long   memscan_find(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                    MemScanType t, const char *value, FILE *out);
long   memscan_next(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                    const char *op, const char *value, FILE *out);
size_t memscan_list(const MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                    size_t max, FILE *out);
int    memscan_dump(const uint8_t *mem, uint32_t base_va, size_t len, uint32_t lo, uint32_t hi,
                    const char *path);

/* One command line; 0 on success, -1 on a bad one (reported to out). */
int    memscan_command(MemScan *s, const uint8_t *mem, uint32_t base_va, size_t len,
                       const char *line, FILE *out);

/* The runtime side (guest_memscan.c): with RECOMP_DEBUG=memscan=<file>,
 * starts the thread that runs the lines appended to that file on guest RAM.
 * Called once guest memory is mapped; does nothing when the key is unset. */
void   xbox_MemScanStart(void);

#endif

/*
 * kernel_path.c - Xbox device-path translation
 *
 * Translates Xbox device-style paths to host filesystem paths:
 *   \Device\CdRom0\  -> <game_dir>/
 *   D:\               -> <game_dir>/
 *   T:\               -> <save_dir>/TitleData/
 *   U:\               -> <save_dir>/UserData/
 *   Z:\               -> <save_dir>/Cache/ (the cache partition Z: is on)
 *   \Device\Harddisk0\Partition3-5\ -> <save_dir>/Cache/ or /PartitionN/
 *                       (see "Volumes" at the end)
 *
 * The Win32 build emits UTF-16 paths (for CreateFileW); the Linux build
 * emits UTF-8 paths with '/' separators (for open()).
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* SEEK_DATA / SEEK_HOLE (xbox_shrink_full_size_image) */
#endif
#include "kernel.h"
#include "recomp_env.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>

/*
 * Helper: check if an ANSI string starts with a prefix (case-insensitive).
 * Returns the number of chars consumed from the prefix, or 0 if no match.
 * Platform-independent.
 */
static int match_prefix(const char* path, const char* prefix)
{
    int i = 0;
    while (prefix[i]) {
        if (tolower((unsigned char)path[i]) != tolower((unsigned char)prefix[i]))
            return 0;
        i++;
    }
    return i;
}

/* A device-path translation rule, shared by both backends. */
typedef struct {
    const char* prefix;     /* Xbox path prefix (backslash form)         */
    int         to_save;    /* 1 = under save_dir, 0 = under game_dir,
                               2 = under the user-data root (save_dir, or
                               RECOMP_SAVE_DIR when set), 3 = a cache
                               partition's folder under save_dir (the
                               prefix's last character is its number) */
    const char* sub_win;    /* sub-directory, Win32 backslash form       */
    const char* sub_posix;  /* sub-directory, POSIX slash form           */
} path_rule;

static const path_rule s_rules[] = {
    { "\\Device\\CdRom0\\",                   0, NULL,         NULL          },
    /* Saves. Titles map U: and T: themselves (XapiMapLetterToDirectory) to
     * E:\UDATA\<title id> and E:\TDATA\<title id>, which are under
     * Partition1. Without these two rules the Partition1 rule below put every
     * save in the game dir, shared by all runs and all save dirs: a fresh
     * XDG_DATA_HOME still saw the last run's save game. Listed first so they
     * win over Partition1; no trailing separator, the title opens the bare
     * directories too. RECOMP_SAVE_DIR moves just these two (to_save 2), so a
     * scripted run can start from an empty save without touching the rest of
     * the save dir (partition images, caches). */
    { "\\Device\\Harddisk0\\Partition1\\UDATA", 2, "\\UDATA",  "/UDATA"      },
    { "\\Device\\Harddisk0\\Partition1\\TDATA", 2, "\\TDATA",  "/TDATA"      },
    /* E:\CACHE is the title's own scratch, and it writes there: Burnout 3
     * opens CACHE\LocalCache00.bin with FILE_OPEN_IF, so every run wrote into
     * the extracted game files and every save dir shared one cache (upstream
     * c18d741b). It goes beside UDATA and TDATA instead. Not "Cache": Z: and
     * a cache partition already map to <save_dir>/Cache, and on a case-insensitive
     * host the two names are one folder. The rest of Partition1 stays in the
     * game dir: a title may read its assets through it (Wreckless links Z: to
     * Partition1\). */
    { "\\Device\\Harddisk0\\Partition1\\CACHE", 2, "\\TitleCache", "/TitleCache" },
    { "\\Device\\Harddisk0\\Partition1\\",    0, NULL,         NULL          },
    /* The rest of the disk. Partition 0 is the whole raw device, 2 holds
     * system data, and 3-5 are the per-title caches behind X:, Y: and Z:.
     * Without these the path layer reported "Unrecognized Xbox path" and
     * NtOpenFile returned STATUS_OBJECT_PATH_NOT_FOUND; DSTEAL_JP probes
     * partition0 at startup and treats the failure as fatal.
     *
     * No trailing separator: the probe opens the device itself, with nothing
     * after it. Listed after Partition1 so that keeps its own mapping. */
    /* Partition2 is C:, the system partition. On a console that is where the
     * dashboard and its own assets live, and the dashboard opens them by
     * device path as well as through Y:, so a path *under* partition2 is an
     * ordinary asset read and belongs in the game dir -- the same place Y:
     * already goes. Only the bare device keeps the system-data image, which
     * is why this rule carries the trailing separator and is listed first. */
    { "\\Device\\Harddisk0\\Partition2\\",    0, NULL,         NULL          },
    { "C:\\",                                 0, NULL,         NULL          },
    { "\\??\\C:\\",                           0, NULL,         NULL          },
    { "\\Device\\Harddisk0\\Partition2",     1, "\\SystemData", "/SystemData" },
    /* The cache partitions: each its own folder in the save dir, named by
     * the volume table below (xbox_volume_dir): Cache for the one Z: is
     * mounted on, PartitionN for the other two. */
    { "\\Device\\Harddisk0\\Partition3",     3, NULL,         NULL          },
    { "\\Device\\Harddisk0\\Partition4",     3, NULL,         NULL          },
    { "\\Device\\Harddisk0\\Partition5",     3, NULL,         NULL          },
    { "D:\\",                                 0, NULL,         NULL          },
    { "d:\\",                                 0, NULL,         NULL          },
    /* Y: is the Xbox dashboard partition; the dashboard opens its assets
     * (e.g. "Y:\default.xip") from there. Map it to the game dir. */
    { "Y:\\",                                 0, NULL,         NULL          },
    { "y:\\",                                 0, NULL,         NULL          },
    { "T:\\",                                 1, "\\TitleData","/TitleData"  },
    { "U:\\",                                 1, "\\UserData", "/UserData"   },
    { "Z:\\",                                 1, "\\Cache",    "/Cache"      },
    { "\\??\\D:\\",                           0, NULL,         NULL          },
    { "\\??\\Y:\\",                           0, NULL,         NULL          },
    { "\\??\\y:\\",                           0, NULL,         NULL          },
    { "\\??\\T:\\",                           1, "\\TitleData","/TitleData"  },
};
#define PATH_RULE_COUNT ((int)(sizeof(s_rules) / sizeof(s_rules[0])))

/* Match a rule. The UDATA, TDATA and CACHE rules carry no trailing
 * separator, since a title opens the bare directories too, so they stop at
 * one: otherwise Partition1\UDATAx would be taken for Partition1\UDATA\x,
 * and an asset such as Partition1\cached.dat would move to the cache
 * (upstream c18d741b). */
static int rule_match(const char* path, const path_rule* r)
{
    int skip = match_prefix(path, r->prefix);
    if (skip && r->to_save == 2 && path[skip] && path[skip] != '\\')
        return 0;
    return skip;
}


/*
 * Rewrite a path through a drive letter the title mapped for itself.
 *
 * Titles do their own mounting. Wreckless calls IoCreateSymbolicLink at guest
 * 0x000E9B1D to link "\??\Z:" to "\Device\Harddisk0\Partition1\", then loads
 * every asset through z:\. kernel_io.c has recorded that link since it was
 * written, but nothing ever read the table back, so the static rule below --
 * Z: is the cache partition, which is true of the console in general and wrong
 * for this title -- sent every asset open to the save directory and it failed
 * with ERROR_FILE_NOT_FOUND.
 *
 * Accepts "Z:\rest" and "\??\Z:\rest"; the table is keyed on the "\??\Z:" form
 * the kernel actually registers.
 *
 * Deliberately conservative: the rewritten path is returned only when it
 * matches a static rule. A link whose target this layer has no rule for would
 * otherwise turn a path that translated adequately into one that does not
 * translate at all.
 *
 * Returns 1 and fills `out` on success, 0 to leave the path alone.
 */
static int resolve_symlink(const char* xbox_path, char* out, size_t out_size)
{
    char        link[8];
    const char* rest;
    const char* target;
    size_t      tlen, rlen;
    int         i;

    if (!xbox_path || !out || out_size == 0)
        return 0;

    if (match_prefix(xbox_path, "\\??\\") && xbox_path[4] && xbox_path[5] == ':')
        xbox_path += 4;
    if (!xbox_path[0] || xbox_path[1] != ':')
        return 0;
    rest = xbox_path + 2;

    link[0] = '\\';
    link[1] = '?';
    link[2] = '?';
    link[3] = '\\';
    link[4] = (char)toupper((unsigned char)xbox_path[0]);
    link[5] = ':';
    link[6] = '\0';

    target = xbox_LookupSymbolicLink(link);
    if (!target || !target[0])
        return 0;

    while (*rest == '\\' || *rest == '/')
        rest++;

    tlen = strlen(target);
    rlen = strlen(rest);
    if (tlen + rlen + 2 > out_size)
        return 0;

    memcpy(out, target, tlen);
    if (tlen && target[tlen - 1] != '\\' && target[tlen - 1] != '/')
        out[tlen++] = '\\';
    memcpy(out + tlen, rest, rlen);
    out[tlen + rlen] = '\0';

    for (i = 0; i < PATH_RULE_COUNT; i++) {
        if (match_prefix(out, s_rules[i].prefix))
            return 1;           /* the target is somewhere we can place */
    }
    return 0;
}

/* ======================================================================== */
/* Shared by both backends, for the same reason as xbox_LastFileError: the
 * bridge calls it unconditionally, and a _WIN32-only definition breaks every
 * POSIX link. Both backends fill it at the end of a rule translation. */
static XBOX_THREAD_LOCAL wchar_t s_last_host_path_shared[MAX_PATH];

const wchar_t *xbox_LastHostPath(void)
{
    return s_last_host_path_shared;
}

/*
 * The raw disk device, \Device\Harddisk0\Partition0, and the partition
 * devices after it. Both backends back them with image files in the save dir.
 *
 * A title reads sector 4 (offset 0x800) there: XAPI's utility-drive mount
 * keeps its cache table in it (signature 0x97315286: which title has which of
 * X:, Y:, Z:), and DSTEAL_JP calls HalReturnToFirmware when the read fails. A
 * directory cannot answer a 512-byte read at a file offset, so the device is
 * backed by an image file instead.
 *
 * A new image gets the standard retail geometry as a ****PARTINFO**** table
 * in that sector, and is left alone after: the sector is XAPI's to write. It
 * was written again at every start, so XAPI never found its own table, took
 * the cache for a new title's and formatted it at every boot (and
 * Double-S.T.E.A.L 2's language switch, which formats the cache to install
 * the other language, did nothing; see xbox_PathCacheFormatted).
 */
#define XBOX_PART_TABLE_OFFSET 0x800
#define XBOX_PART_IN_USE       0x80000000u

/* Each partition device's size in 512-byte sectors, matching the table, so a
 * title that asks the device how big it is gets an answer consistent with
 * the table it just read. Partition0 is the whole disk and is not sized. */
static const uint64_t s_part_sectors[6] = {
    0,             /* 0: whole disk                   */
    0x00465400ull, /* 1: E: game and saves            */
    0x000FA000ull, /* 2: C: system                    */
    0x00177000ull, /* 3: X: cache                     */
    0x00177000ull, /* 4: Y: cache                     */
    0x00177000ull, /* 5: Z: cache                     */
};

ULONGLONG xbox_partition_image_bytes(int n)
{
    if (n < 1 || n > 5)
        return 0;
    return s_part_sectors[n] * 512ull;
}

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;         p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

/* The 512-byte sector Partition0 carries at XBOX_PART_TABLE_OFFSET. */
static void xbox_build_partition_table(unsigned char sector[512])
{
    /* name[16], flags, lba_start, lba_size, reserved -- 32 bytes each */
    static const struct { const char *name; uint32_t start, size; } parts[] = {
        { "XBOX_PART_X",  0x00000400, 0x00177000 },  /* X: cache      */
        { "XBOX_PART_Y",  0x00177400, 0x00177000 },  /* Y: cache      */
        { "XBOX_PART_Z",  0x002EE400, 0x00177000 },  /* Z: cache      */
        { "XBOX_PART_C",  0x00465400, 0x000FA000 },  /* C: system     */
        { "XBOX_PART_E",  0x0055F400, 0x00465400 },  /* E: game/save  */
    };
    size_t i;

    memset(sector, 0, 512);
    memcpy(sector, "****PARTINFO****", 16);
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        unsigned char *e = sector + 48 + i * 32;   /* 16 magic + 32 reserved */
        size_t n = strlen(parts[i].name);
        memset(e, ' ', 16);
        memcpy(e, parts[i].name, n < 16 ? n : 16);
        put_le32(e + 16, XBOX_PART_IN_USE);
        put_le32(e + 20, parts[i].start);
        put_le32(e + 24, parts[i].size);
        put_le32(e + 28, 0);
    }
}

/*
 * A partition device, as opposed to a path on one.
 *
 * Matches "\Device\Harddisk0\PartitionN" with nothing below it, which is how
 * a device is opened, and returns the digit N ('0'-'9'); 0 otherwise. Anything
 * with a path under it -- Partition1\TDATA and the like -- is an ordinary
 * filesystem access and falls through to the rules table, which puts it in a
 * directory.
 *
 * Partition0 is the whole disk and carries the partition table. The rest
 * start empty, which is what an unformatted partition looks like, so a title
 * that wants a filesystem there formats one.
 */
static int xbox_partition_device_digit(const char *xbox_path)
{
    static const char *prefix = "\\Device\\Harddisk0\\Partition";
    int len = match_prefix(xbox_path, prefix);
    int digit;
    const char *rest;

    if (!len)
        return 0;
    digit = xbox_path[len];
    if (digit < '0' || digit > '9')
        return 0;

    rest = xbox_path + len + 1;
    /* "PartitionN\" with the separator names the root directory of the
     * volume on it, not the device (NT's rule: the device's name with
     * nothing after it opens the device, a path on it the file system).
     * The cache partitions are volumes in their own folders, so for them
     * that is the folder (the rules table). Partition0-2 keep the single
     * trailing separator as the device: Partition1\ and Partition2\ are
     * what titles probe for free space, and those opens are answered from
     * the image's folder already (kernel_file.c). */
    if (*rest == '\\' || *rest == '/') {
        if (digit >= '3' && digit <= '5')
            return 0;
        rest++;
    }
    return *rest == '\0' ? digit : 0;
}

/*
 * The tree a guest path lands in, for the missing-file report.
 *
 * It walks the same links and the same rules, in the same order, as
 * xbox_translate_path, so the two cannot disagree about where a path goes --
 * but it prints no [PATH] line and creates no directory, which translating a
 * second time would (both backends make the save and cache directories on
 * every call). Shared by both backends: the table, resolve_symlink and the
 * partition-device test are.
 */
int xbox_path_tree(const char *xbox_path)
{
    char linked[2][512];
    const char *p = xbox_path;
    int i, hop;

    if (!p || !p[0])
        return XBOX_TREE_UNKNOWN;
    /* Relative to a RootDirectory handle (XDeleteSaveGame opens each child
     * of a save directory that way): no rule ever sees it. */
    if (p[0] != '\\' && !(isalpha((unsigned char)p[0]) && p[1] == ':'))
        return XBOX_TREE_UNKNOWN;

    /* xbox_translate_path recurses once per link; a title can chain them. */
    for (hop = 0; hop < 8; hop++) {
        if (!resolve_symlink(p, linked[hop & 1], sizeof linked[0]))
            break;
        p = linked[hop & 1];
    }

    if (xbox_partition_device_digit(p))
        return XBOX_TREE_DEVICE;
    {
        const char *d = p;
        int n;
        if (match_prefix(d, "\\??\\"))
            d += 4;
        n = match_prefix(d, "\\Device\\CdRom0");
        if (n && d[n] == '\\' && d[n + 1] == '\0')
            n++;
        if (n && d[n] == '\0')
            return XBOX_TREE_DEVICE;
    }

    for (i = 0; i < PATH_RULE_COUNT; i++) {
        if (match_prefix(p, s_rules[i].prefix))
            return s_rules[i].to_save == 2 ? XBOX_TREE_USER
                 : s_rules[i].to_save     ? XBOX_TREE_HDD : XBOX_TREE_GAME;
    }
    return XBOX_TREE_UNKNOWN;
}

/*
 * 1 when a guest path is on the title media: \Device\CdRom0 or D:, after the
 * redirect hook and the title's links, as xbox_translate_path reads them.
 * The rest of the game folder (Partition1, C:, Y:) is hard disk on a console
 * and is not media. kernel_file.c asks, for the file system name a volume
 * query answers (GDFX for the disc, FATX for the rest) and for the media's
 * read-only rule.
 */
int xbox_path_is_media(const char *xbox_path)
{
    char linked[2][512];
    const char *p = xbox_path, *d;
    int hop, n;

    if (!p || !p[0])
        return 0;
    if (xbox_PathRedirectHook) {
        const char *to = xbox_PathRedirectHook(p);
        if (to)
            p = to;
    }
    for (hop = 0; hop < 8; hop++) {
        if (!resolve_symlink(p, linked[hop & 1], sizeof linked[0]))
            break;
        p = linked[hop & 1];
    }
    d = p;
    if (match_prefix(d, "\\??\\"))
        d += 4;
    n = match_prefix(d, "\\Device\\CdRom0");
    if (n && (d[n] == '\\' || d[n] == '\0'))
        return 1;
    return (d[0] == 'D' || d[0] == 'd') && d[1] == ':' && (d[2] == '\\' || d[2] == '\0');
}

/*
 * A ".." component anywhere in a guest path (either separator).
 *
 * FATX and the Xbox object manager have no "..". Joined to a host directory
 * as it was, "T:\..\..\x" named a host file outside the game and save
 * trees, which a title, or a name read from a damaged or crafted save, could
 * then create, truncate or delete. xbox_translate_path and kernel_file.c's
 * relative joins and renames refuse such a path (MisterAlex95/Xrecomp
 * f413dba4, MIT). "a..b" and "..x" are names, not "..".
 */
int xbox_path_has_dot_dot(const char *p)
{
    const char *c = p;

    if (!p)
        return 0;
    for (;; p++) {
        if (*p == '\\' || *p == '/' || *p == '\0') {
            if (p - c == 2 && c[0] == '.' && c[1] == '.')
                return 1;
            if (*p == '\0')
                return 0;
            c = p + 1;
        }
    }
}

/* Links a title chains are followed this far, as xbox_path_tree does. The
 * translation recursed once per link with no bound, so a link to itself
 * ("\??\Z:" -> "Z:\") recursed until the host stack was gone (Xrecomp
 * f413dba4, MIT). */
#define XBOX_LINK_HOPS 8

/*
 * Names FATX holds and a Windows host cannot: a name that ends in a space or
 * a dot (Windows drops them, so " " and "x." name another file or none),
 * and the DOS device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with any
 * extension: "con.dat" opens the console). RalliSport Challenge's profile
 * creation made a file named " " (xbased ee0d85ad, GPL, idea only; this
 * scheme is AntBox's own). Such a name is kept on the host spelled with
 * =XX escapes, hex of the byte: each trailing space or dot, the first
 * letter of a device name, and any '=' in the name, so "CON.x" is
 * "=43ON.x" and " " is "=20"; only names that need it change. A
 * listing turns a host name back only when it is exactly the escape of a
 * name that needs one, so a file someone named "=41" stays "=41".
 * Win32 backend only (the POSIX host holds every FATX name); shared so it
 * is tested on every host.
 */
static int esc_is_dev(const xbox_host_char *c, size_t n)
{
    static const char *const dev3[] = { "CON", "PRN", "AUX", "NUL" };
    size_t base = 0, i;
    char up[5];
    while (base < n && c[base] != '.')
        base++;
    if (base != 3 && base != 4)
        return 0;
    for (i = 0; i < base; i++) {
        unsigned ch = (unsigned)c[i];
        if (ch > 0x7F) return 0;
        up[i] = (char)toupper((int)ch);
    }
    up[base] = 0;
    if (base == 3) {
        for (i = 0; i < 4; i++)
            if (!strcmp(up, dev3[i])) return 1;
        return 0;
    }
    return (!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && up[3] >= '1' && up[3] <= '9';
}

/* 1 when a name of n characters needs the escape. "." and ".." do not. */
static int esc_needed(const xbox_host_char *c, size_t n)
{
    if (!n || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
        return 0;
    return c[n - 1] == ' ' || c[n - 1] == '.' || esc_is_dev(c, n);
}

/* Escape one name of n characters into out (room characters, NUL included).
 * Returns the length written, or -1 when it does not fit. */
static int esc_one(const xbox_host_char *c, size_t n, xbox_host_char *out, size_t room)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t trail = n, i, o = 0;
    int dev = esc_is_dev(c, n);
    while (trail > 0 && (c[trail - 1] == ' ' || c[trail - 1] == '.'))
        trail--;
    for (i = 0; i < n; i++) {
        unsigned ch = (unsigned)c[i];
        int e = ch == '=' || i >= trail || (dev && i == 0);
        if (e && ch <= 0xFF) {
            if (o + 3 >= room) return -1;
            out[o++] = '=';
            out[o++] = (xbox_host_char)hex[(ch >> 4) & 15];
            out[o++] = (xbox_host_char)hex[ch & 15];
        } else {
            if (o + 1 >= room) return -1;
            out[o++] = c[i];
        }
    }
    out[o] = 0;
    return (int)o;
}

/* A path's names escaped where they need it ('\\' or '/' between them).
 * FALSE when the result does not fit. */
BOOL xbox_host_path_escape(const xbox_host_char *in, xbox_host_char *out, size_t room)
{
    size_t o = 0;
    while (*in) {
        size_t n = 0;
        while (in[n] && in[n] != '\\' && in[n] != '/')
            n++;
        if (esc_needed(in, n)) {
            int w = esc_one(in, n, out + o, room - o);
            if (w < 0) return FALSE;
            o += (size_t)w;
        } else {
            if (o + n >= room) return FALSE;
            memcpy(out + o, in, n * sizeof *in);
            o += n;
        }
        in += n;
        if (*in) {
            if (o + 1 >= room) return FALSE;
            out[o++] = *in++;
        }
    }
    if (o >= room) return FALSE;
    out[o] = 0;
    return TRUE;
}

static int hexval(unsigned ch)
{
    return ch >= '0' && ch <= '9' ? (int)(ch - '0')
         : ch >= 'A' && ch <= 'F' ? (int)(ch - 'A' + 10) : -1;
}

/* A host name (one, no separators) as the title named it: the escape undone
 * when the host name is exactly the escape of a name that needs one, else
 * the name as it is. out has room characters. */
void xbox_host_name_unescape(const xbox_host_char *in, xbox_host_char *out, size_t room)
{
    xbox_host_char dec[256], re[256 * 3 + 1];
    size_t n = 0, i = 0, inlen = 0;
    int ok = 0;
    while (in[inlen]) inlen++;
    for (i = 0; i < inlen && n + 1 < sizeof dec / sizeof dec[0]; ) {
        if (in[i] == '=' && i + 2 < inlen
                && hexval((unsigned)in[i + 1]) >= 0 && hexval((unsigned)in[i + 2]) >= 0) {
            dec[n++] = (xbox_host_char)(hexval((unsigned)in[i + 1]) * 16 + hexval((unsigned)in[i + 2]));
            i += 3;
            ok = 1;
        } else {
            dec[n++] = in[i++];
        }
    }
    dec[n] = 0;
    if (ok && i == inlen && esc_needed(dec, n)
            && esc_one(dec, n, re, sizeof re / sizeof re[0]) >= 0) {
        size_t k = 0;
        while (re[k] && re[k] == in[k]) k++;
        if (!re[k] && !in[k]) {
            if (n + 1 > room) n = room - 1;
            memcpy(out, dec, n * sizeof *dec);
            out[n] = 0;
            return;
        }
    }
    if (inlen + 1 > room) inlen = room - 1;
    memcpy(out, in, inlen * sizeof *in);
    out[inlen] = 0;
}

/* See kernel.h. */
const char *(*xbox_PathRedirectHook)(const char *xbox_path);

/* The cache partitions' volume table (shared code at the end of the file):
 * the partition whose folder is <save_dir>/Cache (0: none yet), the folder
 * a rule of to_save 3 lands in, and the backend's side of it. */
static LONG vol_owner(void);
static const char *vol_sub(const path_rule *r, int posix);
static void vol_init(void);
static int  vol_host_read(const char *name, char *buf, size_t n);
static int  vol_host_write(const char *name, const char *buf, size_t n);
/* 1: the image's first 16 bytes; 0: no image or a shorter one; -1: it is
 * there but could not be opened. */
static int  vol_image_head(int part, unsigned char head[16]);
static void vol_empty_folder(const char *name);
static int  vol_folder_empty(const char *name);

#if defined(_WIN32)
/* ======================================================================== */

#include <shlobj.h>
#include <winioctl.h>

static WCHAR s_game_dir[MAX_PATH];
static WCHAR s_save_dir[MAX_PATH];
static WCHAR s_user_dir[MAX_PATH];   /* UDATA/TDATA root: s_save_dir or RECOMP_SAVE_DIR */
static WCHAR s_user_alt[MAX_PATH];   /* xbox_PathSetUserRoot: in its place while set */
static char  s_user_utf8[MAX_PATH * 3];
static BOOL  s_initialized = FALSE;

#define XBOX_DISK_IMAGE_NAME   L"Partition0.img"

static void xbox_write_partition_table(const WCHAR *path)
{
    unsigned char sector[512];
    HANDLE h;
    DWORD written;
    LARGE_INTEGER off;

    /* A new image only: the sector is XAPI's cache table after that. */
    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    xbox_build_partition_table(sector);
    off.QuadPart = XBOX_PART_TABLE_OFFSET;
    if (SetFilePointerEx(h, off, NULL, FILE_BEGIN))
        WriteFile(h, sector, sizeof(sector), &written, NULL);
    CloseHandle(h);
}

int xbox_partition_image_number(const WCHAR *host_path)
{
    WCHAR prefix[MAX_PATH];
    size_t n;
    WCHAR d;

    if (!host_path || !s_save_dir[0])
        return 0;
    swprintf_s(prefix, MAX_PATH, L"%s\\Partition", s_save_dir);
    n = wcslen(prefix);
    if (_wcsnicmp(host_path, prefix, n) != 0)
        return 0;
    d = host_path[n];
    if (d < L'1' || d > L'5' || _wcsicmp(host_path + n + 1, L".img") != 0)
        return 0;
    return (int)(d - L'0');
}

/* Cut an image from before images were sized by what is written.
 *
 * Only an image exactly the partition's full size is one of those; anything
 * else has been sized by writes already and is left alone. Sparse and as
 * made, its allocated ranges are what a title wrote (the Z: a title formats
 * is ~0.1 MB), so it is cut after the last one and keeps its data. Fully
 * allocated -- a copy wrote the zeros out, or the drive has no sparse files --
 * there is no telling data from zeros without reading gigabytes, so it is
 * left as it is: cdetv's version empties it, but AntBox never throws away
 * what a title wrote (these hold caches, never saves, yet a lost cache can
 * still cost a title's own data). Delete the file by hand to reclaim it.
 * (cdetv/xboxrecomp 702aea61, MIT.) */
static void xbox_shrink_full_size_image(const WCHAR *image, int p)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    LARGE_INTEGER size, cut;
    FILE_ALLOCATED_RANGE_BUFFER query, ranges[64];
    ULONGLONG allocated = 0, last_end = 0;
    BOOL known = TRUE;
    HANDLE h;

    if (!GetFileAttributesExW(image, GetFileExInfoStandard, &fa))
        return;
    size.LowPart = fa.nFileSizeLow;
    size.HighPart = (LONG)fa.nFileSizeHigh;
    if ((ULONGLONG)size.QuadPart != xbox_partition_image_bytes(p))
        return;

    h = CreateFileW(image, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;

    query.FileOffset.QuadPart = 0;
    query.Length.QuadPart = size.QuadPart;
    for (;;) {
        DWORD got = 0, i, count;
        BOOL ok = DeviceIoControl(h, FSCTL_QUERY_ALLOCATED_RANGES, &query,
                                  sizeof(query), ranges, sizeof(ranges), &got,
                                  NULL);
        if (!ok && GetLastError() != ERROR_MORE_DATA) {
            known = FALSE;
            break;
        }
        count = got / sizeof(ranges[0]);
        for (i = 0; i < count; i++) {
            ULONGLONG end = (ULONGLONG)ranges[i].FileOffset.QuadPart +
                            (ULONGLONG)ranges[i].Length.QuadPart;
            allocated += (ULONGLONG)ranges[i].Length.QuadPart;
            if (end > last_end)
                last_end = end;
        }
        if (ok || count == 0)
            break;
        query.FileOffset.QuadPart = (LONGLONG)last_end;
        query.Length.QuadPart = size.QuadPart - (LONGLONG)last_end;
    }

    if (!known || allocated >= (ULONGLONG)size.QuadPart) {
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "Partition%d.img is full size and fully allocated: kept as it is"
                 " (delete it by hand to reclaim the space)", p);
        CloseHandle(h);
        return;
    }
    cut.QuadPart = (LONGLONG)((last_end + 511) & ~511ull);
    if (SetFilePointerEx(h, cut, NULL, FILE_BEGIN) && SetEndOfFile(h))
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "Partition%d.img was full size (%llu MB, %llu MB of it on "
                 "disk): %s, now %llu KB", p,
                 (unsigned long long)(size.QuadPart >> 20),
                 (unsigned long long)((known ? allocated
                                             : (ULONGLONG)size.QuadPart) >> 20),
                 cut.QuadPart ? "cut after its data" : "emptied",
                 (unsigned long long)(cut.QuadPart >> 10));
    CloseHandle(h);
}

static BOOL xbox_partition_device_path(const char *xbox_path, WCHAR *out, DWORD n)
{
    int digit = xbox_partition_device_digit(xbox_path);

    if (!digit)
        return FALSE;
    swprintf_s(out, n, L"%s\\Partition%c.img", s_save_dir, (WCHAR)digit);
    return TRUE;
}

int xbox_path_save_dir(char *out, size_t n)
{
    if (!out || !n || !s_save_dir[0])
        return 0;
    return WideCharToMultiByte(CP_UTF8, 0, s_save_dir, -1, out, (int)n, NULL, NULL) > 0;
}

void xbox_path_init(const char* game_dir, const char* save_dir)
{
    WCHAR save_base[MAX_PATH];

    /* The fallbacks used to name Burnout 3 specifically, so any other title
     * that passed NULL silently pointed its game dir and its saves at another
     * game's folders. Generic now -- a caller that wants a title-specific
     * location should pass one. */
    if (game_dir) {
        MultiByteToWideChar(CP_UTF8, 0, game_dir, -1, s_game_dir, MAX_PATH);
    } else {
        /* Neutral default: the CWD's "game" subdirectory, which is the
         * layout the game projects use (see templates/new-game). */
        GetCurrentDirectoryW(MAX_PATH, s_game_dir);
    }

    if (save_dir) {
        MultiByteToWideChar(CP_UTF8, 0, save_dir, -1, s_save_dir, MAX_PATH);
    } else {
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, save_base))) {
            swprintf_s(s_save_dir, MAX_PATH, L"%s\\xboxrecomp", save_base);
        } else {
            GetCurrentDirectoryW(MAX_PATH, s_save_dir);
            wcscat_s(s_save_dir, MAX_PATH, L"\\SaveData");
        }
    }

    size_t len = wcslen(s_game_dir);
    if (len > 0 && s_game_dir[len - 1] == L'\\')
        s_game_dir[len - 1] = L'\0';

    len = wcslen(s_save_dir);
    if (len > 0 && s_save_dir[len - 1] == L'\\')
        s_save_dir[len - 1] = L'\0';

    /* Absolute, because SHCreateDirectoryExW below only accepts a fully
     * qualified path: handed the relative "saves" a host passes, it fails with
     * ERROR_BAD_PATHNAME and creates nothing. The partition images then cannot
     * be created either, and a title that opens \Device\Harddisk0\Partition1\
     * at boot gets STATUS_OBJECT_PATH_NOT_FOUND and quits to the dashboard.
     * It only ever worked where someone had made the directory by hand. */
    {
        WCHAR full[MAX_PATH];
        if (GetFullPathNameW(s_save_dir, MAX_PATH, full, NULL))
            wcscpy_s(s_save_dir, MAX_PATH, full);
    }

    /* Create the save-side directories. T:/U:/Z: map into subdirectories of
     * save_dir, and a title that opens a file there with a create disposition
     * fails if the parent does not exist -- which reads as "cannot create save
     * file" and sends the title down its init-failure path. Halo asserts
     * exactly that at saved games/game_state_xbox.c:97 and then unwinds,
     * clearing global_d3d_device on the way out, so a missing directory
     * surfaces as a graphics failure.
     *
     * Cheap and idempotent: SHCreateDirectoryExW builds intermediates and is
     * happy if they already exist. */
    {
        static const WCHAR *subs[] = { L"TitleData", L"UserData", L"Cache",
                                       L"SystemData" };
        WCHAR image[MAX_PATH];
        WCHAR dir[MAX_PATH];
        SHCreateDirectoryExW(NULL, s_save_dir, NULL);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            swprintf_s(dir, MAX_PATH, L"%s\\%s", s_save_dir, subs[i]);
            SHCreateDirectoryExW(NULL, dir, NULL);
        }
        swprintf_s(image, MAX_PATH, L"%s\\%s", s_save_dir, XBOX_DISK_IMAGE_NAME);
        xbox_write_partition_table(image);
        /* The other partition devices. Each image is only as long as what a
         * title has written to it: the partition's size comes from the table
         * (xbox_partition_image_bytes, which the size queries answer with),
         * and a read past the image's end returns zeros (kernel_file.c), the
         * way an untouched stretch of a real disk reads.
         *
         * They used to be set to the full partition size here, as sparse
         * files: 4.9 GB listed, ~0 on disk. Copying the folder writes every
         * one of those zeros out, and a drive without sparse files (exFAT,
         * FAT32) holds them in full from the start. Images from then are cut
         * back below. Still marked sparse, so a write far into an image
         * leaves the gap unallocated. (cdetv/xboxrecomp 702aea61, MIT.) */
        for (int p = 1; p <= 5; p++) {
            HANDLE h;
            DWORD ret;

            swprintf_s(image, MAX_PATH, L"%s\\Partition%d.img", s_save_dir, p);
            xbox_shrink_full_size_image(image, p);
            h = CreateFileW(image, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL);
            CloseHandle(h);
        }
    }

    /* RECOMP_SAVE_DIR: the root for the title's UDATA and TDATA, created if
     * missing. Absolute; under Wine a DOS path (Z:\home\...) is safest. */
    {
        const char *ov = recomp_env(RENV_SAVE_DIR);
        /* Room for the longest suffix the rules append (UDATA\<title id>\
         * <save>\<file>); a longer root would only truncate later. */
        int n = (ov && ov[0])
              ? MultiByteToWideChar(CP_UTF8, 0, ov, -1, s_user_dir, MAX_PATH) : 0;
        if (ov && ov[0] && (n == 0 || n > MAX_PATH - 96)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                     "RECOMP_SAVE_DIR %s: %s; using the default save dir",
                     ov, n == 0 ? "conversion failed (longer than MAX_PATH?)" : "too long for the paths under it");
            ov = NULL;
        }
        if (ov && ov[0]) {
            for (WCHAR *p = s_user_dir; *p; p++)
                if (*p == L'/') *p = L'\\';
            len = wcslen(s_user_dir);
            if (len > 3 && s_user_dir[len - 1] == L'\\')
                s_user_dir[len - 1] = L'\0';
            SHCreateDirectoryExW(NULL, s_user_dir, NULL);
        } else {
            wcscpy_s(s_user_dir, MAX_PATH, s_save_dir);
        }
        /* The title opens files straight under E:\CACHE. */
        {
            WCHAR dir[MAX_PATH];
            swprintf_s(dir, MAX_PATH, L"%s\\TitleCache", s_user_dir);
            SHCreateDirectoryExW(NULL, dir, NULL);
        }
    }

    s_initialized = TRUE;
    vol_init();
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%S, save=%S, udata/tdata=%S",
             s_game_dir, s_save_dir, s_user_dir);
}

/* The host path the last translation produced.
 *
 * A caller that wants to act on the file a title just opened -- playing an FMV
 * the host can decode itself, say -- has the guest path but not the host one,
 * and re-deriving it would duplicate every rule above. */
/* Thread-local: several threads open files at once, and a plain static let one
 * thread's translation overwrite another's between the translate and the read.
 * That showed up as the FMV trigger firing on roughly two runs in three. */

static void xbox_remember_host_path(const wchar_t *p)
{
    if (p) wcsncpy_s(s_last_host_path_shared, MAX_PATH, p, _TRUNCATE);
}



static BOOL translate_hops(const char* xbox_path, xbox_host_char* host_path_buf,
                           DWORD buf_size, int hops);

BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    if (xbox_path_has_dot_dot(xbox_path)) {
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Refused Xbox path with a '..' component: %s",
                 xbox_path);
        return FALSE;
    }
    return translate_hops(xbox_path, host_path_buf, buf_size, 0);
}

static BOOL translate_hops(const char* xbox_path, xbox_host_char* host_path_buf,
                           DWORD buf_size, int hops)
{
    const char*  remainder = NULL;
    const WCHAR* base_dir  = NULL;
    const char*  sub_dir   = NULL;
    int          skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);
    if (xbox_PathRedirectHook) {
        const char *to = xbox_PathRedirectHook(xbox_path);
        if (to)
            xbox_path = to;
    }

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked))) {
            if (hops >= XBOX_LINK_HOPS) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "Symbolic links nested deeper than %d (a loop?): %s",
                         XBOX_LINK_HOPS, xbox_path);
                return FALSE;
            }
            return translate_hops(linked, host_path_buf, buf_size, hops + 1);
        }
    }

    if (xbox_partition_device_path(xbox_path, host_path_buf, buf_size)) {
        fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
        fflush(stderr);
        return TRUE;
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = rule_match(xbox_path, &s_rules[i]);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save == 2 ? (s_user_alt[0] ? s_user_alt : s_user_dir)
                      : s_rules[i].to_save     ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].to_save == 3 ? vol_sub(&s_rules[i], 0) : s_rules[i].sub_win;
            goto translate;
        }
    }

    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    MultiByteToWideChar(XBOX_GUEST_CP, 0, xbox_path, -1, host_path_buf, buf_size);
    return TRUE;

translate:
    fprintf(stderr, "  [PATH] %s\n", xbox_path);
    fflush(stderr);
    {
        WCHAR remainder_raw[MAX_PATH], remainder_wide[MAX_PATH];
        MultiByteToWideChar(XBOX_GUEST_CP, 0, remainder, -1, remainder_raw, MAX_PATH);

        for (WCHAR* p = remainder_raw; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }
        /* FATX names Windows cannot hold, escaped (xbox_host_path_escape). */
        if (!xbox_host_path_escape(remainder_raw, remainder_wide, MAX_PATH)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Host path too long: %s", xbox_path);
            return FALSE;
        }

        if (sub_dir) {
            WCHAR sub_wide[MAX_PATH];
            MultiByteToWideChar(XBOX_GUEST_CP, 0, sub_dir, -1, sub_wide, MAX_PATH);
            swprintf_s(host_path_buf, buf_size, L"%s%s\\%s", base_dir, sub_wide, remainder_wide);

            WCHAR dir_path[MAX_PATH];
            swprintf_s(dir_path, MAX_PATH, L"%s%s", base_dir, sub_wide);
            CreateDirectoryW(base_dir, NULL);
            CreateDirectoryW(dir_path, NULL);
        } else {
            swprintf_s(host_path_buf, buf_size, L"%s\\%s", base_dir, remainder_wide);
        }

        /* An empty remainder means the title opened the device itself, so
         * the join above leaves a trailing separator -- which CreateFileW
         * rejects even with FILE_FLAG_BACKUP_SEMANTICS, turning an existing
         * directory into STATUS_OBJECT_PATH_NOT_FOUND. */
        {
            size_t n = wcslen(host_path_buf);
            while (n > 1 && (host_path_buf[n - 1] == L'\\'
                             || host_path_buf[n - 1] == L'/'))
                host_path_buf[--n] = L'\0';
        }

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %S", xbox_path, host_path_buf);
        xbox_remember_host_path(host_path_buf);
        return TRUE;
    }
}

/* ======================================================================== */
void xbox_PathSetUserRoot(const char *utf8)
{
    if (!utf8 || !utf8[0]) {
        s_user_alt[0] = 0;
        return;
    }
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, s_user_alt, MAX_PATH))
        s_user_alt[0] = 0;
    for (WCHAR *p = s_user_alt; *p; p++)
        if (*p == L'/') *p = L'\\';
}

const char *xbox_PathUserRoot(void)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, s_user_dir, -1, s_user_utf8, (int)sizeof s_user_utf8, NULL, NULL))
        s_user_utf8[0] = 0;
    return s_user_utf8;
}

/* Everything under `dir`, not `dir` itself. */
static void empty_dir_w(const WCHAR *dir)
{
    WCHAR pat[MAX_PATH], sub[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;

    swprintf_s(pat, MAX_PATH, L"%s\\*", dir);
    f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        swprintf_s(sub, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            empty_dir_w(sub);
            RemoveDirectoryW(sub);
        } else {
            SetFileAttributesW(sub, FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(sub);
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

/* <save_dir>\name (an ASCII name), or FALSE when there is no save dir. */
static BOOL vol_path_w(WCHAR *out, const char *name, const char *suffix)
{
    WCHAR w[64], x[16];
    if (!s_save_dir[0] || !MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)
            || !MultiByteToWideChar(CP_UTF8, 0, suffix, -1, x, 16)
            || wcslen(s_save_dir) + 1 + wcslen(w) + wcslen(x) >= MAX_PATH)
        return FALSE;              /* refused, never cut: a cut path names another */
    swprintf_s(out, MAX_PATH, L"%s\\%s%s", s_save_dir, w, x);
    return TRUE;
}

/* The volume table's file and image access (see "Volumes" at the end). */
static int vol_host_read(const char *name, char *buf, size_t n)
{
    WCHAR path[MAX_PATH];
    HANDLE h;
    DWORD got = 0;

    if (n > 0x7FFFFFFF || !vol_path_w(path, name, ""))
        return -1;
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    if (!ReadFile(h, buf, (DWORD)n, &got, NULL))
        got = 0;
    CloseHandle(h);
    return (int)got;
}

static int vol_host_write(const char *name, const char *buf, size_t n)
{
    WCHAR path[MAX_PATH], tmp[MAX_PATH];
    HANDLE h;
    DWORD put = 0;
    BOOL ok;

    if (!vol_path_w(path, name, "") || !vol_path_w(tmp, name, ".tmp"))
        return 0;
    h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    ok = WriteFile(h, buf, (DWORD)n, &put, NULL) && put == (DWORD)n;
    ok = FlushFileBuffers(h) && ok;
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return 0;
    }
    return 1;
}

static int vol_image_head(int part, unsigned char head[16])
{
    WCHAR path[MAX_PATH];
    HANDLE h;
    DWORD got = 0;

    if (!s_save_dir[0] || wcslen(s_save_dir) + 16 >= MAX_PATH)
        return 0;
    swprintf_s(path, MAX_PATH, L"%s\\Partition%d.img", s_save_dir, part);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    if (!ReadFile(h, head, 16, &got, NULL))
        got = 0;
    CloseHandle(h);
    return got == 16;
}

static int vol_folder_empty(const char *name)
{
    WCHAR pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    int empty = 1;

    if (!vol_path_w(pat, name, "\\*"))
        return 0;
    f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE)
        return 1;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            empty = 0;
    } while (empty && FindNextFileW(f, &fd));
    FindClose(f);
    return empty;
}

static void vol_empty_folder(const char *name)
{
    WCHAR dir[MAX_PATH];

    if (!vol_path_w(dir, name, ""))
        return;
    empty_dir_w(dir);
    fprintf(stderr, "  [PATH] %ls emptied\n", dir);
}

#else /* !_WIN32  -- POSIX / Linux */
/* ======================================================================== */

#include <unistd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>

static char s_game_dir[MAX_PATH];
static char s_save_dir[MAX_PATH];
static char s_user_dir[MAX_PATH];   /* UDATA/TDATA root: s_save_dir or RECOMP_SAVE_DIR */
static char s_user_alt[MAX_PATH];   /* xbox_PathSetUserRoot: in its place while set */
static BOOL s_initialized = FALSE;

/* Strip a single trailing '/' (but never the root '/'). */
static void strip_trailing_slash(char* s)
{
    size_t len = strlen(s);
    if (len > 1 && s[len - 1] == '/')
        s[len - 1] = '\0';
}

/* Recursively create a directory and all missing parents. */
static void mkdir_p(const char* path)
{
    char tmp[MAX_PATH];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return;
    memcpy(tmp, path, len + 1);

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "mkdir %s: %s", tmp, strerror(errno));
}

#include <dirent.h>
#include <strings.h>
/* The Xbox's file systems ignore case and titles rely on it: a title asks
 * for D:\Data\movies\INTRO.bik where the disc has Movies/intro.bik. Each
 * component of `path` after its first `keep` bytes takes the spelling of the
 * entry in its directory that matches it ignoring case. A component nothing
 * matches -- a file about to be created -- and everything after it stays as
 * asked.
 *
 * Every component is read from its directory, including ones lstat already
 * finds. Returning early when the path exists as spelled is tempting, and was
 * how this was written: the folding is only needed where the open would
 * otherwise fail. True of the open, false of the name. On a case-insensitive
 * host lstat succeeds for any spelling, so macOS handed back whatever the
 * title asked for while Linux handed back what the disc holds, and two hosts
 * disagreeing about a translated path is worse than the readdir. */
void xbox_path_fold_case(char *path, size_t keep)
{
    char *comp;

    /* A buffer shorter than the root cut the root itself: nothing of the
     * title's name is left to fold (fuzz_path: keep past the NUL read on). */
    if (keep >= strlen(path))
        return;
    comp = path + keep;

    while (*comp == '/')
        comp++;

    while (*comp) {
        char *end = strchr(comp, '/');
        char save = end ? *end : '\0';
        char cand[256];
        int exact = 0, folded = 0;
        size_t len;
        DIR *d;
        struct dirent *e;
        char parent_end;

        if (end)
            *end = '\0';
        len = strlen(comp);

        parent_end = comp[-1];
        comp[-1] = '\0';
        d = opendir(comp == path + 1 ? "/" : path);
        comp[-1] = parent_end;

        /* `comp` is left alone until the directory has been read. Folding it
         * in place mid-scan would leave later comparisons matching the
         * spelling this loop just wrote rather than the one the caller asked
         * for, so an exact match after a case-insensitive one would never be
         * seen. */
        while (d && (e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, comp) == 0) {
                exact = 1;                        /* as asked: nothing to do */
                break;
            }
            if (!folded && len < sizeof cand && strlen(e->d_name) == len
                    && strcasecmp(e->d_name, comp) == 0) {
                memcpy(cand, e->d_name, len);
                folded = 1;                       /* keep reading for an exact */
            }
        }
        if (d)
            closedir(d);
        if (!exact && folded)
            memcpy(comp, cand, len);              /* case differs, length does not */

        if (end)
            *end = save;
        if (!(exact || folded) || !end)
            return;
        comp = end + 1;
        /* Doubled separators: Test Drive: Eve of Destruction asks for
         * "d:\data\\uibig.res" (the disc has UIBig.res). An empty
         * component matched nothing and folding stopped short of the name. */
        while (*comp == '/')
            comp++;
    }
}
int xbox_path_save_dir(char *out, size_t n)
{
    if (!out || !n || !s_save_dir[0])
        return 0;
    snprintf(out, n, "%s", s_save_dir);
    return 1;
}

int xbox_partition_image_number(const char *host_path)
{
    char prefix[MAX_PATH];
    size_t n;
    char d;

    if (!host_path || !s_save_dir[0])
        return 0;
    snprintf(prefix, sizeof prefix, "%s/Partition", s_save_dir);
    n = strlen(prefix);
    if (strncmp(host_path, prefix, n) != 0)
        return 0;
    d = host_path[n];
    if (d < '1' || d > '5' || strcmp(host_path + n + 1, ".img") != 0)
        return 0;
    return d - '0';
}

/* Cut an image from before images were sized by what is written: the POSIX
 * side of xbox_shrink_full_size_image above (see there). The data ranges
 * come from SEEK_DATA/SEEK_HOLE; a filesystem without them reports the whole
 * file as data, and a file whose blocks cover its size is a copy. */
static void xbox_shrink_full_size_image(const char *image, int p)
{
    struct stat st;
    unsigned long long size, allocated, last_end = 0, cut;
    int known = 1, fd;

    if (stat(image, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    size = (unsigned long long)st.st_size;
    if (size != xbox_partition_image_bytes(p))
        return;
    fd = open(image, O_RDWR);
    if (fd < 0)
        return;
    allocated = (unsigned long long)st.st_blocks * 512ull;
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    {
        off_t off = 0;
        for (;;) {
            off_t d = lseek(fd, off, SEEK_DATA), h;
            if (d < 0) {
                if (errno != ENXIO)          /* ENXIO: no data after off */
                    known = 0;
                break;
            }
            h = lseek(fd, d, SEEK_HOLE);
            if (h < 0) { known = 0; break; }
            last_end = (unsigned long long)h;
            if ((unsigned long long)h >= size)
                break;
            off = h;
        }
    }
#else
    known = 0;
#endif
    if (!known || allocated >= size) {        /* fully allocated: keep it */
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "Partition%d.img is full size and fully allocated: kept as it is"
                 " (delete it by hand to reclaim the space)", p);
        close(fd);
        return;
    }
    cut = (last_end + 511) & ~511ull;
    if (ftruncate(fd, (off_t)cut) == 0)
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "Partition%d.img was full size (%llu MB, %llu MB of it on "
                 "disk): %s, now %llu KB", p, size >> 20,
                 (known ? allocated : size) >> 20,
                 cut ? "cut after its data" : "emptied", cut >> 10);
    close(fd);
}

void xbox_path_init(const char* game_dir, const char* save_dir)
{
    if (game_dir) {
        snprintf(s_game_dir, sizeof(s_game_dir), "%s", game_dir);
    } else {
        /* Neutral default: CWD/"game", the layout game projects use. */
        char cwd[MAX_PATH];
        if (!getcwd(cwd, sizeof(cwd)))
            snprintf(cwd, sizeof(cwd), ".");
        snprintf(s_game_dir, sizeof(s_game_dir), "%s/game", cwd);
    }

    if (save_dir) {
        snprintf(s_save_dir, sizeof(s_save_dir), "%s", save_dir);
    } else {
        /* XDG base-directory spec: $XDG_DATA_HOME or ~/.local/share */
        const char* xdg = getenv("XDG_DATA_HOME");
        if (xdg && xdg[0]) {
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/xboxrecomp", xdg);
        } else {
            const char* home = getenv("HOME");
            snprintf(s_save_dir, sizeof(s_save_dir), "%s/.local/share/xboxrecomp",
                     (home && home[0]) ? home : ".");
        }
    }

    strip_trailing_slash(s_game_dir);
    strip_trailing_slash(s_save_dir);

    /* The save-side directories and the partition device images, as the
     * Win32 backend makes them. Without Partition0.img a title's
     * utility-drive mount fails to read the partition table, and a title
     * that treats that as fatal quick-reboots. */
    {
        static const char *subs[] = { "TitleData", "UserData", "Cache",
                                      "SystemData" };
        char path[MAX_PATH];
        unsigned char sector[512];
        int fd;

        mkdir_p(s_save_dir);
        for (int i = 0; i < (int)(sizeof(subs) / sizeof(subs[0])); i++) {
            snprintf(path, sizeof(path), "%s/%s", s_save_dir, subs[i]);
            mkdir_p(path);
        }

        snprintf(path, sizeof(path), "%s/Partition0.img", s_save_dir);
        /* A new image only: the sector is XAPI's cache table after that. */
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0 && errno == EEXIST) {
            /* kept as the titles left it */
        } else if (fd >= 0) {
            xbox_build_partition_table(sector);
            if (pwrite(fd, sector, sizeof(sector), XBOX_PART_TABLE_OFFSET)
                    != (ssize_t)sizeof(sector))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "%s: partition table write failed: %s",
                         path, strerror(errno));
            close(fd);
        } else {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "%s: %s",
                     path, strerror(errno));
        }

        /* The other partition devices. Each image is only as long as what a
         * title has written to it; the partition's size comes from the table
         * and a read past the image's end returns zeros (kernel_file.c). They
         * used to be ftruncated to the full size: a hole here, but ~5 GB
         * written out by every copy of the folder (a remote copy crawled on
         * them) and by any drive without sparse files. Images from then are
         * cut back. (cdetv/xboxrecomp 702aea61, MIT; the Win32 side is
         * theirs, this side follows it.) */
        for (int part = 1; part <= 5; part++) {
            snprintf(path, sizeof(path), "%s/Partition%d.img", s_save_dir, part);
            xbox_shrink_full_size_image(path, part);
            fd = open(path, O_WRONLY | O_CREAT, 0644);
            if (fd >= 0)
                close(fd);
        }
    }

    /* RECOMP_SAVE_DIR: the root for the title's UDATA and TDATA, created if
     * missing, so a scripted run can start from an empty save. */
    {
        const char* ov = recomp_env(RENV_SAVE_DIR);
        if (ov && ov[0]) {
            snprintf(s_user_dir, sizeof(s_user_dir), "%s", ov);
            strip_trailing_slash(s_user_dir);
            mkdir_p(s_user_dir);
        } else {
            snprintf(s_user_dir, sizeof(s_user_dir), "%s", s_save_dir);
        }
        /* The title opens files straight under E:\CACHE. */
        {
            char dir[MAX_PATH];
            snprintf(dir, sizeof(dir), "%s/TitleCache", s_user_dir);
            mkdir_p(dir);
        }
    }

    s_initialized = TRUE;
    vol_init();
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%s, save=%s, udata/tdata=%s",
             s_game_dir, s_save_dir, s_user_dir);
}


static BOOL translate_hops(const char* xbox_path, xbox_host_char* host_path_buf,
                           DWORD buf_size, int hops);

BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
{
    if (xbox_path_has_dot_dot(xbox_path)) {
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Refused Xbox path with a '..' component: %s",
                 xbox_path);
        return FALSE;
    }
    return translate_hops(xbox_path, host_path_buf, buf_size, 0);
}

static BOOL translate_hops(const char* xbox_path, xbox_host_char* host_path_buf,
                           DWORD buf_size, int hops)
{
    const char* remainder = NULL;
    const char* base_dir  = NULL;
    const char* sub_dir   = NULL;
    int         skip;

    if (!xbox_path || !host_path_buf || buf_size == 0)
        return FALSE;

    if (!s_initialized)
        xbox_path_init(NULL, NULL);
    if (xbox_PathRedirectHook) {
        const char *to = xbox_PathRedirectHook(xbox_path);
        if (to)
            xbox_path = to;
    }

    {
        char linked[512];
        if (resolve_symlink(xbox_path, linked, sizeof(linked))) {
            if (hops >= XBOX_LINK_HOPS) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                         "Symbolic links nested deeper than %d (a loop?): %s",
                         XBOX_LINK_HOPS, xbox_path);
                return FALSE;
            }
            return translate_hops(linked, host_path_buf, buf_size, hops + 1);
        }
    }

    {
        int digit = xbox_partition_device_digit(xbox_path);
        if (digit) {
            snprintf(host_path_buf, buf_size, "%s/Partition%c.img",
                     s_save_dir, digit);
            fprintf(stderr, "  [PATH] %s -> partition image\n", xbox_path);
            fflush(stderr);
            return TRUE;
        }
    }

    for (int i = 0; i < PATH_RULE_COUNT; i++) {
        skip = rule_match(xbox_path, &s_rules[i]);
        if (skip) {
            remainder = xbox_path + skip;
            base_dir  = s_rules[i].to_save == 2 ? (s_user_alt[0] ? s_user_alt : s_user_dir)
                      : s_rules[i].to_save     ? s_save_dir : s_game_dir;
            sub_dir   = s_rules[i].to_save == 3 ? vol_sub(&s_rules[i], 1) : s_rules[i].sub_posix;
            goto translate;
        }
    }

    /* Unrecognized path: pass through, just normalize separators. */
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Unrecognized Xbox path: %s", xbox_path);
    snprintf(host_path_buf, buf_size, "%s", xbox_path);
    for (char* p = host_path_buf; *p; p++)
        if (*p == '\\') *p = '/';
    return TRUE;

translate:
    {
        char remainder_posix[MAX_PATH];
        int len;
        snprintf(remainder_posix, sizeof(remainder_posix), "%s", remainder);

        /* Xbox paths use backslashes -> POSIX slashes. */
        for (char* p = remainder_posix; *p; p++)
            if (*p == '\\') *p = '/';

        /* A host path that does not fit is refused, never cut: a cut one
         * names a parent folder or another file (Xrecomp 76a620a7, MIT). */
        len = sub_dir ? snprintf(host_path_buf, buf_size, "%s%s/%s",
                                 base_dir, sub_dir, remainder_posix)
                      : snprintf(host_path_buf, buf_size, "%s/%s", base_dir, remainder_posix);
        if (len < 0 || (DWORD)len >= buf_size || strlen(remainder) >= sizeof(remainder_posix)) {
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "Host path too long (%d bytes, %u at most): %s",
                     len, (unsigned)buf_size - 1, xbox_path);
            host_path_buf[0] = '\0';
            return FALSE;
        }

        if (sub_dir) {
            /* Ensure the save directory tree exists. */
            char dir_path[MAX_PATH];
            snprintf(dir_path, sizeof(dir_path), "%s%s", base_dir, sub_dir);
            mkdir_p(dir_path);
        }

        {
            size_t n = strlen(host_path_buf);
            while (n > 1 && host_path_buf[n - 1] == '/')
                host_path_buf[--n] = '\0';
        }
        /* Every host, macOS too (upstream f75bc52): a case-insensitive
         * volume opens any spelling, but the name handed back has to be the
         * disc's, the same on every host. */
        xbox_path_fold_case(host_path_buf, strlen(base_dir) + (sub_dir ? strlen(sub_dir) : 0));

        XBOX_TRACE(XBOX_LOG_PATH, "%s -> %s", xbox_path, host_path_buf);
        /* As the Win32 backend does: the bridge reads back the host path
         * the call it just made translated (the missing-file report, the
         * FMV hook). Bytes widen one to one; the readers narrow them the
         * same way, so ASCII host paths survive and others are out of
         * scope on both backends. */
        {
            size_t k;
            for (k = 0; k + 1 < MAX_PATH && host_path_buf[k]; k++)
                s_last_host_path_shared[k] = (wchar_t)(unsigned char)host_path_buf[k];
            s_last_host_path_shared[k] = 0;
        }
        return TRUE;
    }
}

void xbox_PathSetUserRoot(const char *utf8)
{
    if (!utf8 || !utf8[0])
        s_user_alt[0] = 0;
    else
        snprintf(s_user_alt, sizeof s_user_alt, "%s", utf8);
}

const char *xbox_PathUserRoot(void)
{
    return s_user_dir;
}

/* Everything under `dir`, not `dir` itself; symbolic links are removed,
 * never followed. */
static void empty_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char sub[MAX_PATH];
    struct stat st;

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
            empty_dir(sub);
            rmdir(sub);
        } else {
            unlink(sub);
        }
    }
    closedir(d);
}

/* The volume table's file and image access (see "Volumes" at the end). */
static int vol_host_read(const char *name, char *buf, size_t n)
{
    char path[MAX_PATH];
    int fd;
    ssize_t got;

    if (!s_save_dir[0] || snprintf(path, sizeof path, "%s/%s", s_save_dir, name) >= (int)sizeof path)
        return -1;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    got = read(fd, buf, n);
    close(fd);
    return got < 0 ? -1 : (int)got;
}

static int vol_host_write(const char *name, const char *buf, size_t n)
{
    char path[MAX_PATH], tmp[MAX_PATH];
    int fd, ok;

    if (!s_save_dir[0] || snprintf(tmp, sizeof tmp, "%s/%s.tmp", s_save_dir, name) >= (int)sizeof tmp)
        return 0;                  /* refused, never cut */
    snprintf(path, sizeof path, "%s/%s", s_save_dir, name);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return 0;
    ok = write(fd, buf, n) == (ssize_t)n;
    ok = fsync(fd) == 0 && ok;
    close(fd);
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

static int vol_image_head(int part, unsigned char head[16])
{
    char path[MAX_PATH];
    int fd;
    ssize_t got;

    if (!s_save_dir[0]
            || snprintf(path, sizeof path, "%s/Partition%d.img", s_save_dir, part) >= (int)sizeof path)
        return 0;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    got = pread(fd, head, 16, 0);
    close(fd);
    return got == 16;
}

static int vol_folder_empty(const char *name)
{
    char dir[MAX_PATH];
    DIR *d;
    struct dirent *e;
    int empty = 1;

    if (!s_save_dir[0] || snprintf(dir, sizeof dir, "%s/%s", s_save_dir, name) >= (int)sizeof dir)
        return 0;
    d = opendir(dir);
    if (!d)
        return 1;
    while (empty && (e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            empty = 0;
    closedir(d);
    return empty;
}

static void vol_empty_folder(const char *name)
{
    char dir[MAX_PATH];

    /* Refused, never cut: a cut path is another folder, and this empties it. */
    if (!s_save_dir[0] || snprintf(dir, sizeof dir, "%s/%s", s_save_dir, name) >= (int)sizeof dir)
        return;
    empty_dir(dir);
    fprintf(stderr, "  [PATH] %s emptied\n", dir);
}

#endif /* _WIN32 */

/* ======================================================================== */
/*
 * Volumes: the cache partitions as three volumes (D3, 2026-12-21).
 *
 * On the console the hard disk's Partition3, 4 and 5 are three FATX volumes,
 * each with its own root directory and its own cluster size (the FATX
 * header's sectors-per-cluster, offset 8 [verified: xboxdevwiki "FATX"]),
 * and a title's Z: is the one XAPI's cache table in Partition0's sector 4
 * gives it. AntBox backed all three, and Z:, with one <save_dir>/Cache.
 *
 * Now each has its own folder. The one Z: is mounted on keeps Cache, so an
 * existing install moves nothing; the other two are PartitionN, made on
 * first use. Which partition owns Cache is decided once and kept in
 * <save_dir>/volumes.json, so Cache stays with its partition if Z: later
 * moves (a mapping per volume):
 *   - volumes.json, when there is a valid one;
 *   - else an existing install: exactly one cache image carries a FATX
 *     header (every AntBox game's save dir has Partition5.img formatted and
 *     its files in Cache, 2026-12-21 survey of 55 save dirs [verified]);
 *   - else the first of: a format of a cache partition (XAPI formats only
 *     the utility drive it is about to mount: XFormatUtilityDrive and
 *     XMountUtilityDrive, kernel_bridge.c), or \??\Z: linked to one.
 * Until then a cache partition reached by its device path uses its own
 * PartitionN folder, and an unlinked Z:\ the Cache folder, as before.
 * Nothing is moved, merged or deleted to get there. [guess] A title that
 * formats a second cache partition before mounting its own Z: (Forza's N:
 * is the one known title with a second drive; not an AntBox game) would
 * give that one Cache on a new install.
 */
static volatile LONG s_cache_owner;   /* 3..5, or 0: none yet */

/* Atomics of its own: the fuzz harness links this file alone, without the
 * POSIX shim's Interlocked functions. */
#if defined(_MSC_VER)
#define vol_cas(p, x, c) InterlockedCompareExchange((p), (x), (c))
#define vol_set(p, x)    InterlockedExchange((p), (x))
#else
#define vol_cas(p, x, c) __sync_val_compare_and_swap((p), (c), (x))
#define vol_set(p, x)    __sync_lock_test_and_set((p), (x))
#endif

static LONG vol_owner(void)
{
    return vol_cas(&s_cache_owner, 0, 0);
}

static const char *vol_name(int part)
{
    static const char *const names[] = { "Partition3", "Partition4", "Partition5" };
    if (part < 3 || part > 5)
        return NULL;
    return vol_owner() == part ? "Cache" : names[part - 3];
}

static const char *vol_sub(const path_rule *r, int posix)
{
    static const char *const win[]  = { "\\Cache", "\\Partition3", "\\Partition4", "\\Partition5" };
    static const char *const unix_[] = { "/Cache", "/Partition3", "/Partition4", "/Partition5" };
    int part = r->prefix[strlen(r->prefix) - 1] - '0';
    int k = (part < 3 || part > 5 || vol_owner() == part) ? 0 : part - 2;
    return posix ? unix_[k] : win[k];
}

/* A FATX header's sectors per cluster, or 0 when the image has none (an
 * unformatted partition) or an implausible one. */
static volatile LONG s_vol_spc_seen[6];   /* the last header read, per partition */

static uint32_t vol_cluster_sectors(int part)
{
    unsigned char h[16];
    uint32_t spc;

    if (part < 1 || part > 5)
        return 0;
    /* An image that cannot be opened now (a title's raw handle on it shares
     * no reading, on Win32) answers what its header said last time. */
    switch (vol_image_head(part, h)) {
    case -1: return (uint32_t)vol_cas(&s_vol_spc_seen[part], 0, 0);
    case 0:  vol_set(&s_vol_spc_seen[part], 0); return 0;
    default: break;
    }
    spc = memcmp(h, "FATX", 4) ? 0
        : (uint32_t)h[8] | (uint32_t)h[9] << 8 | (uint32_t)h[10] << 16 | (uint32_t)h[11] << 24;
    if (!(spc && spc <= 1024 && !(spc & (spc - 1))))
        spc = 0;
    vol_set(&s_vol_spc_seen[part], (LONG)spc);
    return spc;
}

static void vol_save(void)
{
    char buf[1024];
    int n, p;

    n = snprintf(buf, sizeof buf,
                 "{\n"
                 "  \"version\": 1,\n"
                 "  \"about\": \"AntBox: the folder behind each cache partition. Cache is the one the"
                 " title's Z: was first mounted on. Change it only while the game is closed.\",\n"
                 "  \"volumes\": [\n");
    for (p = 3; p <= 5; p++)
        n += snprintf(buf + n, sizeof buf - (size_t)n,
                      "    { \"partition\": %d, \"dir\": \"%s\", \"bytes\": %llu }%s\n",
                      p, vol_name(p), (unsigned long long)xbox_partition_image_bytes(p),
                      p < 5 ? "," : "");
    n += snprintf(buf + n, sizeof buf - (size_t)n, "  ]\n}\n");
    if (!vol_host_write("volumes.json", buf, (size_t)n))
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH, "volumes.json could not be written");
}

/* Partition `part` takes Cache if nothing has yet. 1 when it did. */
static int vol_claim(int part, const char *why)
{
    if (part < 3 || part > 5
            || vol_cas(&s_cache_owner, part, 0) != 0)
        return 0;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
             "cache partition %d is the Cache folder (%s)", part, why);
    vol_save();
    return 1;
}

/* volumes.json, as vol_save writes it. Only the names vol_name can give are
 * taken ("Cache", or PartitionN for partition N): the file names folders
 * under the save dir and nothing else. 1 when it was valid. */
static int vol_load(void)
{
    char buf[4096];
    const char *c = buf;
    int n = vol_host_read("volumes.json", buf, sizeof buf - 1);
    int owner = 0, seen = 0, bad = 0;

    if (n <= 0)
        return 0;
    buf[n] = '\0';
    while (!bad && (c = strstr(c, "\"partition\"")) != NULL) {
        const char *d, *q, *e;
        char want[16];
        int part;

        c += 11;
        while (*c == ' ' || *c == '\t' || *c == ':')
            c++;
        part = (*c >= '0' && *c <= '9' && !(c[1] >= '0' && c[1] <= '9')) ? *c - '0' : -1;
        d = strstr(c, "\"dir\"");
        q = d ? strchr(d + 5, '"') : NULL;
        e = q ? strchr(q + 1, '"') : NULL;
        if (part < 3 || part > 5 || !e || (seen & (1 << part))) {
            bad = 1;
            break;
        }
        snprintf(want, sizeof want, "Partition%d", part);
        if ((size_t)(e - q - 1) == 5 && !memcmp(q + 1, "Cache", 5)) {
            if (owner)
                bad = 1;
            owner = part;
        } else if ((size_t)(e - q - 1) != strlen(want) || memcmp(q + 1, want, strlen(want))) {
            bad = 1;
        }
        seen |= 1 << part;
        c = e + 1;
    }
    if (bad || seen != 0x38 || !owner) {
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                 "volumes.json is not one AntBox wrote (or was edited wrongly): ignored,"
                 " and written again once Cache's partition is known");
        return 0;
    }
    vol_set(&s_cache_owner, owner);
    return 1;
}

static void vol_init(void)
{
    int p, formatted = 0, count = 0;

    vol_set(&s_cache_owner, 0);
    for (p = 0; p < 6; p++)
        vol_set(&s_vol_spc_seen[p], 0);
    if (vol_load())
        return;
    for (p = 3; p <= 5; p++)
        if (vol_cluster_sectors(p)) {
            formatted = p;
            count++;
        }
    if (count == 1)
        vol_claim(formatted, "the only formatted cache partition: an existing install");
    else if (count > 1)
        xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH,
                 "%d cache partitions are formatted: Cache goes to the one Z: is mounted on",
                 count);
}

/* "\Device\Harddisk0\PartitionN", N 3..5, with at most a trailing
 * separator after it, or followed by `more` when more is set: N, else 0. */
static int vol_device_number(const char *p, int more)
{
    int n = match_prefix(p, "\\Device\\Harddisk0\\Partition");
    char d;

    if (!n)
        return 0;
    d = p[n];
    if (d < '3' || d > '5')
        return 0;
    p += n + 1;
    if (*p == '\0')
        return d - '0';
    if (*p != '\\' && *p != '/')
        return 0;
    return (more || p[1] == '\0') ? d - '0' : 0;
}

void xbox_PathDriveLinked(const char *link, const char *target)
{
    int part;

    if (!link || !target)
        return;
    if (match_prefix(link, "\\??\\"))
        link += 4;
    if (!((link[0] == 'Z' || link[0] == 'z') && link[1] == ':' && link[2] == '\0'))
        return;
    part = vol_device_number(target, 0);
    if (part)
        vol_claim(part, "the title mounted Z: on it");
}

void xbox_PathCacheFormatted(int part)
{
    if (part < 3 || part > 5)
        return;
    /* A format claims Cache only while Cache is empty (a new install). One
     * holding files belongs to a partition not known yet (several images
     * formatted, no volumes.json): it is left for Z:'s mount to claim, and
     * this format empties only PartitionN, never files of unknown owner. */
    if (!vol_owner()) {
        if (vol_folder_empty("Cache"))
            vol_claim(part, "the title formatted it first, on a new install");
        else
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_PATH,
                     "cache partition %d formatted while Cache holds files of a partition"
                     " not known yet: Cache is left alone until Z: is mounted", part);
    }
    fprintf(stderr, "  [PATH] cache partition %d formatted\n", part);
    vol_empty_folder(vol_name(part));
}

int xbox_path_cache_partition(const char *xbox_path)
{
    char linked[2][512];
    const char *p = xbox_path, *d;
    int hop, part;

    if (!p || !p[0])
        return 0;
    if (xbox_PathRedirectHook) {
        const char *to = xbox_PathRedirectHook(p);
        if (to)
            p = to;
    }
    for (hop = 0; hop < 8; hop++) {
        if (!resolve_symlink(p, linked[hop & 1], sizeof linked[0]))
            break;
        p = linked[hop & 1];
    }
    if (xbox_partition_device_digit(p))
        return 0;                       /* the raw device: its image */
    part = vol_device_number(p, 1);
    if (part)
        return part;
    d = match_prefix(p, "\\??\\") ? p + 4 : p;
    if ((d[0] == 'Z' || d[0] == 'z') && d[1] == ':'
            && (d[2] == '\\' || d[2] == '/' || d[2] == '\0')) {
        LONG owner = vol_owner();
        return owner ? (int)owner : XBOX_VOL_UTILITY;
    }
    return 0;
}

int xbox_volume_describe(int part, xbox_volume_desc *out)
{
    const char *name;

    if (!out || part < 1 || part > 5)
        return 0;
    memset(out, 0, sizeof *out);
    out->partition = part;
    name = part >= 3 ? vol_name(part) : "";      /* 1 and 2: not folders of their own */
    snprintf(out->dir, sizeof out->dir, "%s", name ? name : "");
    out->bytes = xbox_partition_image_bytes(part);
    out->sectors_per_cluster = vol_cluster_sectors(part);
    out->holds_cache = part >= 3 && vol_owner() == part;
    return 1;
}

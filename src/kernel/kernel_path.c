/*
 * kernel_path.c - Xbox device-path translation
 *
 * Translates Xbox device-style paths to host filesystem paths:
 *   \Device\CdRom0\  -> <game_dir>/
 *   D:\               -> <game_dir>/
 *   T:\               -> <save_dir>/TitleData/
 *   U:\               -> <save_dir>/UserData/
 *   Z:\               -> <save_dir>/Cache/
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
                               RECOMP_SAVE_DIR when set)                  */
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
     * Partition3-5 already map to <save_dir>/Cache, and on a case-insensitive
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
    { "\\Device\\Harddisk0\\Partition3",     1, "\\Cache",   "/Cache"      },
    { "\\Device\\Harddisk0\\Partition4",     1, "\\Cache",   "/Cache"      },
    { "\\Device\\Harddisk0\\Partition5",     1, "\\Cache",   "/Cache"      },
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
    /* Nothing below it, allowing for a single trailing separator. */
    if (*rest == '\\' || *rest == '/')
        rest++;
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

/* See kernel.h. */
const char *(*xbox_PathRedirectHook)(const char *xbox_path);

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



BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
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
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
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
            sub_dir   = s_rules[i].sub_win;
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
        WCHAR remainder_wide[MAX_PATH];
        MultiByteToWideChar(XBOX_GUEST_CP, 0, remainder, -1, remainder_wide, MAX_PATH);

        for (WCHAR* p = remainder_wide; *p; p++) {
            if (*p == L'/') *p = L'\\';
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

void xbox_PathCacheFormatted(int part)
{
    WCHAR dir[MAX_PATH];

    if (!s_save_dir[0] || part < 3 || part > 5)
        return;
    swprintf_s(dir, MAX_PATH, L"%s\\Cache", s_save_dir);
    empty_dir_w(dir);
    fprintf(stderr, "  [PATH] cache partition %d formatted: %ls emptied\n", part, dir);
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
static void fold_case(char *path, size_t keep)
{
    char *comp = path + keep;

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
         * written out by every copy of the folder (t7 --back crawled on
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
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_PATH, "Path init: game=%s, save=%s, udata/tdata=%s",
             s_game_dir, s_save_dir, s_user_dir);
}


BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size)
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
        if (resolve_symlink(xbox_path, linked, sizeof(linked)))
            return xbox_translate_path(linked, host_path_buf, buf_size);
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
            sub_dir   = s_rules[i].sub_posix;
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
        snprintf(remainder_posix, sizeof(remainder_posix), "%s", remainder);

        /* Xbox paths use backslashes -> POSIX slashes. */
        for (char* p = remainder_posix; *p; p++)
            if (*p == '\\') *p = '/';

        if (sub_dir) {
            snprintf(host_path_buf, buf_size, "%s%s/%s",
                     base_dir, sub_dir, remainder_posix);

            /* Ensure the save directory tree exists. */
            char dir_path[MAX_PATH];
            snprintf(dir_path, sizeof(dir_path), "%s%s", base_dir, sub_dir);
            mkdir_p(dir_path);
        } else {
            snprintf(host_path_buf, buf_size, "%s/%s", base_dir, remainder_posix);
        }

        {
            size_t n = strlen(host_path_buf);
            while (n > 1 && host_path_buf[n - 1] == '/')
                host_path_buf[--n] = '\0';
        }
        /* Every host, macOS too (upstream f75bc52): a case-insensitive
         * volume opens any spelling, but the name handed back has to be the
         * disc's, the same on every host. */
        fold_case(host_path_buf, strlen(base_dir) + (sub_dir ? strlen(sub_dir) : 0));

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

void xbox_PathCacheFormatted(int part)
{
    char dir[MAX_PATH];

    if (!s_save_dir[0] || part < 3 || part > 5)
        return;
    snprintf(dir, sizeof dir, "%s/Cache", s_save_dir);
    empty_dir(dir);
    fprintf(stderr, "  [PATH] cache partition %d formatted: %s emptied\n", part, dir);
}

#endif /* _WIN32 */

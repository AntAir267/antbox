/*
 * kernel_file.c - Xbox File I/O
 *
 * Implements the Nt*File kernel functions. All Xbox device paths are
 * translated through kernel_path.c before use.
 *
 * The Xbox kernel uses NT-style file I/O with ANSI strings in
 * OBJECT_ATTRIBUTES (unlike Windows NT, which uses Unicode).
 *
 * Two backends:
 *   _WIN32  -> Win32 CreateFileW / ReadFile / FindFirstFileW ...
 *   POSIX   -> open / read / write / stat / opendir ...
 * The Xbox semantics (disposition mapping, IO_STATUS_BLOCK, info classes)
 * are identical on both; only the host syscalls differ.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* FNM_CASEFOLD */
#endif
#include "kernel.h"
#include "kernel_saveguard.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */
#include "../platform/xr_log.h"
#include <stddef.h>     /* offsetof */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <strings.h>    /* strcasecmp */
#include <dirent.h>
#include <fnmatch.h>
#endif

/* The guest call site of the kernel call in progress (kernel_bridge.c). */
extern RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* The backends below define these; the wrappers at the end of the file are
 * the xbox_* entry points and add what both backends need alike: one
 * request at a time on a synchronous file object (BO-221). */
#define xbox_NtCreateFile            be_NtCreateFile
#define xbox_NtReadFile              be_NtReadFile
#define xbox_NtWriteFile             be_NtWriteFile
#define xbox_NtClose                 be_NtClose
#define xbox_NtQueryInformationFile  be_NtQueryInformationFile
#define xbox_NtSetInformationFile    be_NtSetInformationFile
static NTSTATUS __stdcall be_NtCreateFile(PHANDLE, ACCESS_MASK, PXBOX_OBJECT_ATTRIBUTES,
    PXBOX_IO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG);
static NTSTATUS __stdcall be_NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
    PXBOX_IO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER);
static NTSTATUS __stdcall be_NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
    PXBOX_IO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER);
static NTSTATUS __stdcall be_NtClose(HANDLE);
static NTSTATUS __stdcall be_NtQueryInformationFile(HANDLE, PXBOX_IO_STATUS_BLOCK, PVOID,
    ULONG, XBOX_FILE_INFORMATION_CLASS);
static NTSTATUS __stdcall be_NtSetInformationFile(HANDLE, PXBOX_IO_STATUS_BLOCK, PVOID,
    ULONG, XBOX_FILE_INFORMATION_CLASS);

/* Get the ANSI path from OBJECT_ATTRIBUTES (platform-independent). */
static const char* get_xbox_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    if (!ObjectAttributes || !ObjectAttributes->ObjectName ||
        !ObjectAttributes->ObjectName->Buffer)
        return NULL;
    return ObjectAttributes->ObjectName->Buffer;
}

/* Xbox volume geometry.
 *
 * FATX uses 16 KB clusters: 512-byte sectors, 32 sectors per cluster. That is
 * not cosmetic. A title's CRT startup asks for FileFsSizeInformation and
 * multiplies SectorsPerAllocationUnit by BytesPerSector, then *requires* the
 * product to equal the cluster size it was built for. Half-Life 2 checks for
 * 0x4000 and returns STATUS_DEVICE_NOT_READY (0xC000014F) otherwise, which
 * aborts CRT init before main ever runs -- the process then exits cleanly,
 * which reads as a title that did nothing rather than one that failed.
 *
 * Reporting the host's PC-typical 4 KB cluster (512 x 8) fails that check. */
#define XBOX_BYTES_PER_SECTOR       512u
#define XBOX_SECTORS_PER_CLUSTER    32u      /* 512 * 32 = 16384 */

/* The utility drive is the exception. XAPI formats a title's cache partition
 * (Harddisk0\Partition3-5, the Z: drive) with the cluster size the XBE asks
 * for: the top two bits of the header's init flags (0x10124) scale 16 KB, so
 * 0, 1, 2 give 16, 32 and 64 KB. After formatting, XMountUtilityDrive checks
 * SectorsPerAllocationUnit * BytesPerSector against that same size and fails
 * with STATUS_UNRECOGNIZED_VOLUME otherwise, and XAPI then boots to the
 * dashboard with an error before the title's main runs. Turok: Evolution
 * (init flags 0x80000007, 64 KB) does exactly that against a fixed 16 KB.
 *
 * A title whose flags leave those bits clear gets 16 KB, as before. Only the
 * cache partitions get it; E: and the rest keep the 16 KB above. */
static ULONG s_utility_sectors_per_cluster = XBOX_SECTORS_PER_CLUSTER;

/* Called by xbox_MemoryLayoutInit with the XBE header's init flags, so this
 * file needs no guest memory of its own. Until then, 16 KB. */
void xbox_file_set_init_flags(uint32_t init_flags)
{
    /* 0..2 name 16, 32 and 64 KB; 3 names nothing, so it gets the largest. */
    uint32_t shift = init_flags >> 30;
    s_utility_sectors_per_cluster = XBOX_SECTORS_PER_CLUSTER << (shift > 2 ? 2 : shift);
}

/* FileFsSizeInformation's totals, from the host's bytes, in clusters of cs.
 *
 * Titles keep the byte counts XAPI's GetDiskFreeSpaceEx derives from these
 * in 32 bits: Ratatouille takes the low dword, and a helper shifts by 10 and
 * back, so 4 GiB or more free reads as little or none and saving is refused
 * (CharlieSteal 39ee039c4b and paulohenriquesn 382c1fd82a, XboxXBERecomp,
 * MIT). The console's partitions never get there: the table AntBox gives
 * them (kernel_path.c) makes E: 2.2 GiB and each cache partition 750 MiB.
 * The host's drive does. So both counts stay under 2 GiB, which a signed
 * 32-bit count holds too: 2 GiB less 64 KiB, the cap their fix uses. A host
 * with less room than that still says so, down to none. host_ok 0 (the host
 * query failed) reports the cap rather than the 16 GiB / 8 GiB it used to. */
#define XBOX_FS_REPORT_CAP (0x80000000ull - 0x10000ull)

static void xbox_fs_size_fill(PXBOX_FILE_FS_SIZE_INFORMATION info, ULONGLONG cs,
                              int host_ok, ULONGLONG total, ULONGLONG avail)
{
    if (!host_ok)
        total = avail = XBOX_FS_REPORT_CAP;
    if (total > XBOX_FS_REPORT_CAP) total = XBOX_FS_REPORT_CAP;
    if (avail > total)              avail = total;
    info->TotalAllocationUnits.QuadPart     = (LONGLONG)(total / cs);
    info->AvailableAllocationUnits.QuadPart = (LONGLONG)(avail / cs);
}

static ULONG xbox_utility_sectors_per_cluster(void)
{
    return s_utility_sectors_per_cluster;
}

/* "PartitionN.img" with N in 3..5: the image kernel_path.c backs
 * \Device\Harddisk0\PartitionN with, i.e. a cache partition. `name` is the
 * last path component. N, or 0. */
static int xbox_is_cache_partition_image(const char *name)
{
    static const char head[] = "partition";
    static const char tail[] = ".img";
    int i;
    for (i = 0; i < 9; i++)
        if ((name[i] | 0x20) != head[i]) return 0;
    if (name[9] < '3' || name[9] > '5') return 0;
    for (i = 0; i < 4; i++)
        if ((name[10 + i] | (tail[i] == '.' ? 0 : 0x20)) != tail[i]) return 0;
    return name[14] == '\0' ? name[9] - '0' : 0;
}

/* Open handles on partition device images (kernel_path.c), with the size of
 * the partition behind each. An image holds only what has been written to
 * it, so the size a title is told and where a read stops come from here, not
 * from the file. A handful at most are ever open; a full table only means a
 * handle answers like a plain file. (cdetv/xboxrecomp 702aea61, MIT.) */
#define XBOX_PART_HANDLE_MAX 16
static PVOID volatile s_part_handle[XBOX_PART_HANDLE_MAX];
static ULONGLONG      s_part_handle_bytes[XBOX_PART_HANDLE_MAX];

static void part_handle_add(HANDLE h, ULONGLONG bytes)
{
    int i;
    if (!bytes)
        return;
    for (i = 0; i < XBOX_PART_HANDLE_MAX; i++) {
        if (s_part_handle[i] == NULL) {
            s_part_handle_bytes[i] = bytes;      /* before the slot is visible */
            if (InterlockedCompareExchangePointer(&s_part_handle[i], (PVOID)h, NULL) == NULL)
                return;
        }
    }
}

static void part_handle_drop(HANDLE h)
{
    int i;
    for (i = 0; i < XBOX_PART_HANDLE_MAX; i++)
        if (s_part_handle[i] == (PVOID)h)
            InterlockedCompareExchangePointer(&s_part_handle[i], NULL, (PVOID)h);
}

ULONGLONG xbox_PartitionHandleBytes(HANDLE h)
{
    int i;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    for (i = 0; i < XBOX_PART_HANDLE_MAX; i++)
        if (s_part_handle[i] == (PVOID)h)
            return s_part_handle_bytes[i];
    return 0;
}

/* After a read that came up short at start + got: zeros up to `want`, or
 * the partition's end, whichever is first. Returns the bytes filled. */
static ULONG part_zero_fill(ULONGLONG part_bytes, ULONGLONG start, ULONG got,
                            ULONG want, void *buf)
{
    ULONGLONG at = start + got, room;
    ULONG fill;
    if (!part_bytes || got >= want || at >= part_bytes)
        return 0;
    room = part_bytes - at;
    fill = want - got;
    if (fill > room)
        fill = (ULONG)room;
    memset((uint8_t *)buf + got, 0, fill);
    return fill;
}

/* Handles on a cache partition (3-5, or XBOX_VOL_UTILITY for an unlinked
 * Z:), with the partition: a file or folder on it, its root, or the raw
 * device's free-space open, which is redirected to the directory holding
 * its image (see NtCreateFile), so by the time NtQueryVolumeInformationFile
 * sees the handle nothing about it says which partition it was.
 * NtCreateFile records it here while it still knows, and NtClose forgets it
 * before the handle value can be reused. A full table only means a later
 * query reports 16 KB, which is what every handle got before D3; it is said
 * once. */
#define XBOX_CACHE_VOL_MAX 512
static PVOID volatile s_cache_vol[XBOX_CACHE_VOL_MAX];
static volatile LONG  s_cache_vol_part[XBOX_CACHE_VOL_MAX];

static void cache_vol_mark(HANDLE h, int part)
{
    static volatile LONG said;
    int i;
    if (!part || !h || h == INVALID_HANDLE_VALUE)
        return;
    /* The slot is taken first and its number written after: a thread that
     * loses the slot never writes over the winner's number. Only the opener
     * has the handle yet, so nobody reads the slot in between. */
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (s_cache_vol[i] == NULL
                && InterlockedCompareExchangePointer(&s_cache_vol[i], (PVOID)h, NULL) == NULL) {
            InterlockedExchange(&s_cache_vol_part[i], part);
            return;
        }
    if (InterlockedExchange(&said, 1) == 0)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "more than %d handles open on the cache partitions: later ones answer 16 KB",
                 XBOX_CACHE_VOL_MAX);
}

/* The handle's cache partition, or 0. */
static int cache_vol_take(HANDLE h, int remove)
{
    int i;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (s_cache_vol[i] == (PVOID)h) {
            int part = (int)s_cache_vol_part[i];
            if (remove)
                InterlockedCompareExchangePointer(&s_cache_vol[i], NULL, (PVOID)h);
            return part;
        }
    return 0;
}

/* The cache partition an open lands on: by its path (kernel_path.c), or,
 * relative to a directory handle, that handle's. */
static int cache_vol_open(PXBOX_OBJECT_ATTRIBUTES oa, const char *xbox_path)
{
    if (oa && oa->RootDirectory && xbox_path && xbox_path[0] != '\\'
            && !(xbox_path[0] && xbox_path[1] == ':'))
        return cache_vol_take(oa->RootDirectory, 0);
    return xbox_path_cache_partition(xbox_path);
}

/* A cache partition's cluster, in sectors: what its own FATX header says
 * (a title formats it, kernel_path.c reads it back), else the size the XBE
 * would have XAPI format it with (xbox_utility_sectors_per_cluster), which
 * is also the answer for Z: before its partition is known. Anything else
 * (part 0) is FATX's 16 KB. */
static ULONG cache_vol_sectors(int part)
{
    xbox_volume_desc d;
    if (!part)
        return XBOX_SECTORS_PER_CLUSTER;
    if (part >= 3 && part <= 5 && xbox_volume_describe(part, &d) && d.sectors_per_cluster)
        return d.sectors_per_cluster;
    return xbox_utility_sectors_per_cluster();
}

#ifndef STATUS_SHARING_VIOLATION
#define STATUS_SHARING_VIOLATION        ((NTSTATUS)0xC0000043L)
#endif
#ifndef STATUS_DISK_FULL
#define STATUS_DISK_FULL                ((NTSTATUS)0xC000007FL)
#endif

/* kernel_path.c: the guest path is on the title media (CdRom0, D:); it has
 * a ".." component, which FATX has not. */
int xbox_path_is_media(const char *xbox_path);
int xbox_path_has_dot_dot(const char *path);
#if !defined(_WIN32)
/* kernel_path.c: the names after the first `keep` bytes as the disk spells
 * them (FATX ignores case). */
void xbox_path_fold_case(char *path, size_t keep);
#endif
/* kernel_path.c: FATX names a Windows host cannot hold, escaped and back. */
BOOL xbox_host_path_escape(const xbox_host_char *in, xbox_host_char *out, size_t room);
void xbox_host_name_unescape(const xbox_host_char *in, xbox_host_char *out, size_t room);

/* Handles opened on the title media. A volume query answers GDFX for them
 * and FATX for the rest; the media is read only (see media_open_refused).
 * Marked by NtCreateFile while it still has the guest path, dropped by
 * NtClose before the value can be reused. A full table only means a handle
 * answers like the hard disk; it is said once. */
#define XBOX_MEDIA_HANDLE_MAX 512
static PVOID volatile s_media_handle[XBOX_MEDIA_HANDLE_MAX];

static void media_mark(HANDLE h)
{
    static volatile LONG said;
    int i;
    for (i = 0; i < XBOX_MEDIA_HANDLE_MAX; i++)
        if (InterlockedCompareExchangePointer(&s_media_handle[i], (PVOID)h, NULL) == NULL)
            return;
    if (InterlockedExchange(&said, 1) == 0)
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "more than %d media handles open: later ones answer as FATX",
                 XBOX_MEDIA_HANDLE_MAX);
}

static void media_drop(HANDLE h)
{
    int i;
    for (i = 0; i < XBOX_MEDIA_HANDLE_MAX; i++)
        if (s_media_handle[i] == (PVOID)h)
            InterlockedCompareExchangePointer(&s_media_handle[i], NULL, (PVOID)h);
}

static int media_handle(HANDLE h)
{
    int i;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    for (i = 0; i < XBOX_MEDIA_HANDLE_MAX; i++)
        if (s_media_handle[i] == (PVOID)h)
            return 1;
    return 0;
}

/* The open is on the media: by its name, or, relative to a directory handle
 * (XAPI opens a folder's children that way), by that handle. */
static int media_open(PXBOX_OBJECT_ATTRIBUTES oa, const char *xbox_path)
{
    if (oa && oa->RootDirectory && xbox_path && xbox_path[0] != '\\'
            && !(xbox_path[0] && xbox_path[1] == ':'))
        return media_handle(oa->RootDirectory);
    return xbox_path_is_media(xbox_path);
}

/* The title media is read only, as the console's DVD is. D: is the game
 * folder here, and the host would let a title create, replace, rename into
 * or delete files there: a title misled by bad data (a save, a patch) could
 * change its own files for good. So on the media nothing is created,
 * replaced, overwritten, renamed or deleted (STATUS_ACCESS_DENIED), and an
 * open that asks for write access is opened for reading only: the open
 * works, a read works, a write or a size change is then refused by the host
 * handle (ACCESS_DENIED). CaiusCodes' MechAssault recomp acf679d4
 * (Unlicense) does the same; the console's own answer for a write-access
 * open of a disc file is [guess: refused outright, as NT's CDFS does], and
 * opening it read-only is the gentler reading of that. The rest of the game
 * folder (Partition1, C:, Y:) is hard disk and stays writable. */
static int media_open_refused(ULONG disposition, int exists)
{
    return disposition != XBOX_FILE_OPEN && !(disposition == XBOX_FILE_OPEN_IF && exists);
}

static ACCESS_MASK media_read_access(ACCESS_MASK access)
{
    ACCESS_MASK w = XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL | XBOX_FILE_WRITE_DATA
                  | XBOX_FILE_APPEND_DATA | XBOX_FILE_WRITE_ATTRIBUTES | XBOX_DELETE;
    if (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL))
        access |= XBOX_GENERIC_READ;
    return access & ~w;
}

/* NtDeleteFile, a rename onto the media, the delete mark. */
static NTSTATUS media_refuse(const char *what, const char *xbox_path)
{
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "%s on the read-only media refused: %s",
             what, xbox_path ? xbox_path : "(handle)");
    return STATUS_ACCESS_DENIED;
}

/* A rename's new name is on the media: beside the file, under a directory
 * handle, or by its own path. */
static int media_rename_target(HANDLE file, PXBOX_OBJECT_ATTRIBUTES new_name)
{
    const char *name = get_xbox_path(new_name);
    if (media_handle(file))
        return 1;
    if (!name)
        return 0;
    if (new_name->RootDirectory)
        return media_open(new_name, name);
    if (!strchr(name, '\\') && !strchr(name, ':'))
        return 0;                      /* beside the file: not media */
    return xbox_path_is_media(name);
}

/* FILE_FS_ATTRIBUTE_INFORMATION (class 5): FileSystemAttributes,
 * MaximumComponentNameLength, FileSystemNameLength, then the name in OCHAR
 * (one byte a character; nxdk xboxkrnl.h). XAPI's GetVolumeInformation
 * reads it, and Conker: Live and Reloaded asks it of D:\ until the name is
 * GDFX, FATX or UDFX: with NOT_IMPLEMENTED it kept asking (Xermu 1304331d,
 * GPL, idea only). GDFX for the disc and FATX for the hard disk are what
 * Xermu answers [guess: not checked on a console]; so are the 42-character
 * names (FATX's limit) and attributes 0. A name that does not fit is cut and
 * the call says BUFFER_OVERFLOW, as NT does. */
static NTSTATUS fs_attribute_info(HANDLE h, void *out, ULONG Length,
                                  PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    const char *name = media_handle(h) ? "GDFX" : "FATX";
    uint8_t *b = (uint8_t *)out;
    uint32_t attrs = 0, max_name = 42, name_len = 4;
    ULONG copy;
    NTSTATUS st;

    if (Length < 12)
        return STATUS_INFO_LENGTH_MISMATCH;
    memcpy(b, &attrs, 4);
    memcpy(b + 4, &max_name, 4);
    memcpy(b + 8, &name_len, 4);
    copy = Length - 12 < name_len ? Length - 12 : name_len;
    memcpy(b + 12, name, copy);
    st = copy < name_len ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
    IoStatusBlock->Status = st;
    IoStatusBlock->Information = 12 + copy;
    return st;
}

/* ======================================================================== */
/* Shared by both backends. kernel_bridge.c calls xbox_LastFileError()
 * unconditionally, so defining it only under _WIN32 leaves every POSIX link
 * with an undefined symbol -- invisible until something links an executable,
 * because a static archive never resolves its own references.
 *
 * Both backends set it on a failed open: the Win32 error, or on POSIX the
 * Win32 code its errno corresponds to (NtCreateFile only). */
uint32_t g_xbox_last_file_error;

uint32_t xbox_LastFileError(void)
{
    return g_xbox_last_file_error;
}

/* NtQueryDirectoryFile, shared by both backends.
 *
 * The fixed part of FILE_DIRECTORY_INFORMATION, before the name. It was
 * computed as &((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName, a member
 * access through a null pointer: undefined behaviour, and what UBSan's
 * "member access within null pointer of type XBOX_FILE_DIRECTORY_INFORMATION"
 * at this line was about. The buffer itself was never null (both callers
 * check it); offsetof is the defined way to say the same thing. */
#define XBOX_DIRINFO_HEADER \
    ((ULONG)offsetof(XBOX_FILE_DIRECTORY_INFORMATION, FileName))

/* "*.*" lists every entry, directories without a dot included: Cxbx-Reloaded
 * rewrites it to "*" for the same reason ("Xbox expects directories to be
 * listed when *.* is passed", src/core/kernel/exports/EmuKrnlNt.cpp,
 * NtQueryDirectoryFile). FindFirstFileW already reads it that way; fnmatch
 * does not, so on POSIX that mask skipped every name without a dot (a save
 * folder's, for one). Burnout 3 passes "*", NULL and a name; this is for a
 * title that passes "*.*". */
/* What xbox_saveguard_open is told about an open (kernel_saveguard.h):
 * whether it can change the file's bytes (write access, or an open that
 * empties or replaces it), or delete or rename it. An open-if without write
 * access only makes an empty file that is not there: in place, as before. */
static int guard_mode(ACCESS_MASK access, ULONG disposition)
{
    if (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL | XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA))
        return XBOX_SAVE_OPEN_WRITE;
    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:
        case XBOX_FILE_CREATE:
        case XBOX_FILE_OVERWRITE:
        case XBOX_FILE_OVERWRITE_IF: return XBOX_SAVE_OPEN_WRITE;
        default:                     return access & XBOX_DELETE ? XBOX_SAVE_OPEN_DELETE : XBOX_SAVE_OPEN_READ;
    }
}

static int dirinfo_mask_is_all(const XBOX_ANSI_STRING *mask)
{
    return mask->Length == 3 && !memcmp(mask->Buffer, "*.*", 3);
}

/* The name after the fixed fields, and the status. A name longer than the
 * buffer is cut to fit and the call says STATUS_BUFFER_OVERFLOW, as NT does
 * for one entry, with FileNameLength still the full length. It used to
 * leave the name out entirely and report success, with Information past the
 * end of the caller's buffer. */
static NTSTATUS dirinfo_finish(PXBOX_FILE_DIRECTORY_INFORMATION entry, ULONG Length,
                               const char *name, int name_len,
                               PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    ULONG room = Length - XBOX_DIRINFO_HEADER;   /* Length >= header: checked */
    ULONG copy = (ULONG)name_len <= room ? (ULONG)name_len : room;
    NTSTATUS st = copy < (ULONG)name_len ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;

    entry->FileNameLength = (ULONG)name_len;
    if (copy)
        memcpy(entry->FileName, name, copy);
    IoStatusBlock->Status = st;
    IoStatusBlock->Information = XBOX_DIRINFO_HEADER + copy;
    return st;
}

/* IoStatusBlock.Information for a successful NtCreateFile: what the open
 * did, not what was asked (NT's FILE_SUPERSEDED 0, FILE_OPENED 1,
 * FILE_CREATED 2, FILE_OVERWRITTEN 3; ZwCreateFile's documentation). XAPI's
 * CreateFile reads it: OPEN_ALWAYS and CREATE_ALWAYS on a file that was
 * already there set ERROR_ALREADY_EXISTS, which a title's save code can ask
 * for. Both backends said 2 for FILE_CREATE and 1 for everything else
 * (MisterAlex95/Xrecomp 6e6a7c50, rtaranu/xboxrecomp 3663722e; MIT).
 * existed: the name was there before the open. */
static ULONG_PTR create_information(ULONG disposition, int existed)
{
    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:    return existed ? 0 : 2;
        case XBOX_FILE_OPEN:         return 1;
        case XBOX_FILE_CREATE:       return 2;
        case XBOX_FILE_OPEN_IF:      return existed ? 1 : 2;
        case XBOX_FILE_OVERWRITE:    return 3;
        case XBOX_FILE_OVERWRITE_IF: return existed ? 3 : 2;
        default:                     return 1;
    }
}

#if defined(_WIN32)
/* ====================  Win32 backend  =================================== */
/* ======================================================================== */

/* Convert Xbox create disposition to Win32 */
static DWORD xbox_disposition_to_win32(ULONG Disposition)
{
    switch (Disposition) {
        case XBOX_FILE_SUPERSEDE:    return CREATE_ALWAYS;
        case XBOX_FILE_OPEN:         return OPEN_EXISTING;
        case XBOX_FILE_CREATE:       return CREATE_NEW;
        case XBOX_FILE_OPEN_IF:      return OPEN_ALWAYS;
        /* Not TRUNCATE_EXISTING: it needs GENERIC_WRITE, which a title's
         * FILE_WRITE_DATA access is not, and fails with
         * ERROR_INVALID_PARAMETER even on a missing file. NtCreateFile
         * truncates after the open (rtaranu/xboxrecomp bd95c2b1, MIT). */
        case XBOX_FILE_OVERWRITE:    return OPEN_EXISTING;
        case XBOX_FILE_OVERWRITE_IF: return CREATE_ALWAYS;
        default:                     return OPEN_EXISTING;
    }
}

/* Convert Xbox access mask to Win32 */
static DWORD xbox_access_to_win32(ACCESS_MASK Access)
{
    DWORD result = 0;
    if (Access & XBOX_GENERIC_READ)           result |= GENERIC_READ;
    if (Access & XBOX_GENERIC_WRITE)          result |= GENERIC_WRITE;
    if (Access & XBOX_GENERIC_ALL)            result |= GENERIC_ALL;
    if (Access & XBOX_FILE_READ_DATA)         result |= FILE_READ_DATA;
    if (Access & XBOX_FILE_WRITE_DATA)        result |= FILE_WRITE_DATA;
    if (Access & XBOX_FILE_APPEND_DATA)       result |= FILE_APPEND_DATA;
    if (Access & XBOX_FILE_READ_ATTRIBUTES)   result |= FILE_READ_ATTRIBUTES;
    if (Access & XBOX_FILE_WRITE_ATTRIBUTES)  result |= FILE_WRITE_ATTRIBUTES;
    if (Access & XBOX_SYNCHRONIZE)            result |= SYNCHRONIZE;
    if (Access & XBOX_DELETE)                  result |= DELETE;
    if (result == 0 || result == SYNCHRONIZE)
        result |= GENERIC_READ;
    return result;
}

/* Convert Xbox share access to Win32 */
static DWORD xbox_share_to_win32(ULONG Share)
{
    DWORD result = 0;
    if (Share & 0x01) result |= FILE_SHARE_READ;
    if (Share & 0x02) result |= FILE_SHARE_WRITE;
    if (Share & 0x04) result |= FILE_SHARE_DELETE;
    return result;
}

/* The status for what a host file call failed with. A title branches on
 * these and XAPI turns them into GetLastError codes; STATUS_UNSUCCESSFUL
 * matches none of them. A sharing conflict is 0xC0000043 (nxdk PR #788
 * names it, MIT/CC0), CREATE_NEW's ERROR_FILE_EXISTS a name collision, and
 * reads and writes map too (rtaranu/xboxrecomp bd95c2b1, MIT, from its
 * "kernel lab v9"). The POSIX backend's errno_to_status is the twin. */
static NTSTATUS win32_file_status(DWORD err)
{
    switch (err) {
        case ERROR_FILE_NOT_FOUND:      return STATUS_OBJECT_NAME_NOT_FOUND;
        case ERROR_PATH_NOT_FOUND:      return STATUS_OBJECT_PATH_NOT_FOUND;
        case ERROR_ACCESS_DENIED:       return STATUS_ACCESS_DENIED;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:         return STATUS_OBJECT_NAME_COLLISION;
        case ERROR_SHARING_VIOLATION:   return STATUS_SHARING_VIOLATION;
        case ERROR_INVALID_HANDLE:      return STATUS_INVALID_HANDLE;
        case ERROR_TOO_MANY_OPEN_FILES: return STATUS_TOO_MANY_OPENED_FILES;
        case ERROR_DIR_NOT_EMPTY:       return STATUS_DIRECTORY_NOT_EMPTY;
        case ERROR_HANDLE_EOF:          return STATUS_END_OF_FILE;
        case ERROR_DISK_FULL:           return STATUS_DISK_FULL;
        default:                        return STATUS_UNSUCCESSFUL;
    }
}

/* FATX overwrite semantics (Win32 side; the POSIX backend below has the
 * same rule and the long story, at s_overwrite_pending).
 *
 * An overwrite open (FILE_SUPERSEDE, FILE_OVERWRITE, FILE_OVERWRITE_IF) of an
 * existing file sets its size to 0 on FATX, but FATX keeps no valid-data
 * length, so a later SetEndOfFile that grows the file brings back the bytes
 * already on disk. A utility-drive texture cache can depend on it: it writes x.tmp,
 * reopens it with CREATE_ALWAYS, only sets the end of file to the true size,
 * and renames it to x.dat. CREATE_ALWAYS / TRUNCATE_EXISTING on NTFS (and
 * Wine's ftruncate) zero-fill on the regrow, so every cache file came out as
 * zeros of the right length.
 *
 * So an overwrite of an existing non-empty file opens it with OPEN_EXISTING
 * and marks the handle pending. If the first thing done with it is setting
 * the end of file, that is a plain SetEndOfFile to the new size, which keeps
 * the bytes below it. Anything else (read, write, size query, allocation,
 * close) first truncates to 0, the normal overwrite. A position query does
 * not settle: XAPI SetEndOfFile makes one before it sets the end of file. */
#define FATX_PENDING_MAX 64
static HANDLE s_overwrite_pending[FATX_PENDING_MAX];
static SRWLOCK s_overwrite_lock = SRWLOCK_INIT;

static int disposition_overwrites(ULONG disposition)
{
    return disposition == XBOX_FILE_SUPERSEDE
        || disposition == XBOX_FILE_OVERWRITE
        || disposition == XBOX_FILE_OVERWRITE_IF;
}

/* Mark h pending. Returns 0 if the table is full. */
static int overwrite_mark(HANDLE h)
{
    int i, ok = 0;
    AcquireSRWLockExclusive(&s_overwrite_lock);
    for (i = 0; i < FATX_PENDING_MAX; i++)
        if (!s_overwrite_pending[i]) { s_overwrite_pending[i] = h; ok = 1; break; }
    ReleaseSRWLockExclusive(&s_overwrite_lock);
    return ok;
}

/* Take the pending mark without truncating. Returns 1 if h was pending. */
static int overwrite_take(HANDLE h)
{
    int i, was = 0;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    AcquireSRWLockExclusive(&s_overwrite_lock);
    for (i = 0; i < FATX_PENDING_MAX; i++)
        if (s_overwrite_pending[i] == h) { s_overwrite_pending[i] = NULL; was = 1; break; }
    ReleaseSRWLockExclusive(&s_overwrite_lock);
    return was;
}

/* Truncate to 0, keeping the file pointer where it was. */
static void truncate_to_zero(HANDLE h)
{
    LARGE_INTEGER cur, zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT))
        cur.QuadPart = 0;
    SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
    if (!SetEndOfFile(h))
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "overwrite: truncate failed err=%u", GetLastError());
    SetFilePointerEx(h, cur, NULL, FILE_BEGIN);
}

/* Finish a pending overwrite: truncate to 0. */
static void overwrite_settle(HANDLE h)
{
    if (overwrite_take(h))
        truncate_to_zero(h);
}

/* The access a handle was granted (0 if it cannot be read), for failure
 * reports: ERROR_ACCESS_DENIED on a handle says little without it. */
static ULONG handle_granted_access(HANDLE h)
{
    typedef LONG (WINAPI *query_object_fn)(HANDLE, int, PVOID, ULONG, PULONG);
    static query_object_fn query;
    ULONG info[14];                 /* PUBLIC_OBJECT_BASIC_INFORMATION */
    if (!query)
        query = (query_object_fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                "NtQueryObject");
    if (!query || query(h, 0 /* ObjectBasicInformation */, info, sizeof info, NULL) < 0)
        return 0;
    return info[1];                 /* GrantedAccess */
}

/* Setting a file's end or its allocation needs write access, on the Xbox as
 * on NT: the I/O manager answers STATUS_ACCESS_DENIED for a handle opened
 * without FILE_WRITE_DATA before the file system sees the call. XAPI's
 * SetEndOfFile on a save a title opened only to read (one did that for every
 * slot it loaded) used to reach the host call, fail with err=5 and print a
 * warning each time. Unknown access (the query failed) is treated as
 * writable, so the host call still decides. */
static int handle_may_write(HANDLE h)
{
    ULONG granted = handle_granted_access(h);
    return !granted || (granted & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)) != 0;
}

/* The missing-file report's high/low split: a miss under a directory that
 * exists is a file the dump lacks; one under a directory that does not is
 * usually a title probing a loose-file layout it never shipped. Same answer
 * as the POSIX version below for the same tree. */
int xbox_host_parent_exists(const xbox_host_char *host_path)
{
    WCHAR dir[MAX_PATH];
    const WCHAR *cut;
    DWORD attrs;

    if (!host_path)
        return 0;
    cut = wcsrchr(host_path, L'\\');
    {
        const WCHAR *fwd = wcsrchr(host_path, L'/');
        if (fwd && (!cut || fwd > cut)) cut = fwd;
    }
    if (!cut || cut == host_path || (size_t)(cut - host_path) >= MAX_PATH)
        return 0;
    memcpy(dir, host_path, (size_t)(cut - host_path) * sizeof(WCHAR));
    dir[cut - host_path] = 0;
    attrs = GetFileAttributesW(dir);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

/* Translate an Xbox OBJECT_ATTRIBUTES path to a Win32 wide path */
static BOOL translate_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                               WCHAR* win_path, DWORD buf_size)
{
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path)
        return FALSE;
    if (ObjectAttributes->RootDirectory && xbox_path[0] != '\\' &&
        !(xbox_path[0] && xbox_path[1] == ':')) {
        /* XDeleteSaveGame opens each child relative to its save directory.
         * A ".." would climb out of it (see xbox_path_has_dot_dot). */
        if (xbox_path_has_dot_dot(xbox_path))
            return FALSE;
        DWORD used = GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory,
            win_path, buf_size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!used || used >= buf_size || used + 1 >= buf_size) return FALSE;
        if (win_path[used - 1] != L'\\') win_path[used++] = L'\\';
        WCHAR rel[MAX_PATH];
        int count = MultiByteToWideChar(XBOX_GUEST_CP, 0, xbox_path, -1, rel, MAX_PATH);
        /* Names Windows cannot hold, escaped as the path layer does. */
        return count != 0 && xbox_host_path_escape(rel, win_path + used, buf_size - used);
    }
    return xbox_translate_path(xbox_path, win_path, buf_size);
}

static NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    WCHAR win_path[MAX_PATH];
    HANDLE h;
    void *guard;
    DWORD flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
    (void)AllocationSize;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    int media = media_open(ObjectAttributes, get_xbox_path(ObjectAttributes));

    /* A partition device opened as a directory.
     *
     * The path layer maps \Device\Harddisk0\PartitionN to a PartitionN.img
     * backing file, but a title asking for free space opens the partition with
     * FILE_DIRECTORY_FILE | FILE_OPEN_FOR_FREE_SPACE_QUERY -- it wants the
     * volume, not the bytes. Opening a regular file as a directory fails, and
     * the title reads STATUS_OBJECT_PATH_NOT_FOUND as "no such volume".
     *
     * Half-Life 2's CRT probes partition0 this way during startup and treats
     * the failure as fatal. Redirecting to the directory that holds the image
     * gives a handle that is valid for exactly what the caller is going to do
     * with it, which is NtQueryVolumeInformationFile. */
    int cache_volume = 0;
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES &&
        !(GetFileAttributesW(win_path) & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR *slash = wcsrchr(win_path, L'\\');
        if (slash && slash != win_path) {
            /* Partition3-5.img: the utility drive, whose cluster size the
             * title chose (see xbox_utility_sectors_per_cluster). */
            char leaf[16];
            if (wcslen(slash + 1) < sizeof leaf &&
                WideCharToMultiByte(CP_ACP, 0, slash + 1, -1, leaf, sizeof leaf, NULL, NULL))
                cache_volume = xbox_is_cache_partition_image(leaf);
            *slash = 0;
            xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                     "NtCreateFile: directory open of a device image, "
                     "using its containing directory instead");
        }
    }

    /* An existing directory opens with neither FILE_DIRECTORY_FILE nor
     * FILE_NON_DIRECTORY_FILE too, as on POSIX (open() takes a directory),
     * but CreateFileW only opens one with backup semantics, so it failed
     * with ERROR_ACCESS_DENIED (MisterAlex95/Xrecomp f2fa37e2, MIT).
     * FILE_NON_DIRECTORY_FILE still refuses one. */
    if (!(CreateOptions & (XBOX_FILE_DIRECTORY_FILE | XBOX_FILE_NON_DIRECTORY_FILE))) {
        DWORD existing = GetFileAttributesW(win_path);
        if (existing != INVALID_FILE_ATTRIBUTES && (existing & FILE_ATTRIBUTE_DIRECTORY))
            CreateOptions |= XBOX_FILE_DIRECTORY_FILE;
    }

    /* What the open did, for IoStatusBlock.Information: the name as the
     * title sees it, before a save's shadow stands in for it. */
    int existed = GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES;
    if (media) {
        if (media_open_refused(CreateDisposition, existed)) {
            g_xbox_last_file_error = 5u;    /* ERROR_ACCESS_DENIED */
            if (IoStatusBlock) {
                IoStatusBlock->Status = media_refuse("NtCreateFile", get_xbox_path(ObjectAttributes));
                IoStatusBlock->Information = 0;
            }
            return STATUS_ACCESS_DENIED;
        }
        DesiredAccess = media_read_access(DesiredAccess);
        CreateDisposition = XBOX_FILE_OPEN;     /* it exists, or was refused */
    }

    /* A save file opened for writing is a new file beside it (kernel_saveguard.h). */
    guard = xbox_saveguard_open(win_path, MAX_PATH, guard_mode(DesiredAccess, CreateDisposition),
                                (CreateOptions & XBOX_FILE_DIRECTORY_FILE) != 0);
    /* The guard reads that new file by name at a flush, with the title's
     * handle open: a title that shares nothing would refuse it. */
    if (guard && guard_mode(DesiredAccess, CreateDisposition) == XBOX_SAVE_OPEN_WRITE)
        ShareAccess |= 0x01;            /* FILE_SHARE_READ */

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF) {
            if (CreateDirectoryW(win_path, NULL))
                existed = 0;
            else if (GetLastError() == ERROR_ALREADY_EXISTS) {
                existed = 1;
                /* FILE_CREATE of a directory that is there collides, as
                 * for a file: XAPI's CreateDirectory reports
                 * ERROR_ALREADY_EXISTS from it. */
                if (CreateDisposition == XBOX_FILE_CREATE) {
                    xbox_saveguard_opened(guard, NULL, 0);
                    g_xbox_last_file_error = ERROR_ALREADY_EXISTS;
                    if (IoStatusBlock) {
                        IoStatusBlock->Status = STATUS_OBJECT_NAME_COLLISION;
                        IoStatusBlock->Information = 0;
                    }
                    return STATUS_OBJECT_NAME_COLLISION;
                }
            }
        }
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess), NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
    } else {
        /* FILE_NO_INTERMEDIATE_BUFFERING is not passed on as
         * FILE_FLAG_NO_BUFFERING. The title sizes unbuffered reads for the
         * console (2048-byte DVD sectors); on a host volume with 4096-byte
         * sectors (4Kn drives) Windows rejects such a read, it returns 0 bytes
         * and the game reports a dirty disc. Buffered host I/O returns the same
         * data on any volume. */
        if (FileAttributes & XBOX_FILE_ATTRIBUTE_READONLY)
            flags_and_attrs |= FILE_ATTRIBUTE_READONLY;
        DWORD access = xbox_access_to_win32(DesiredAccess);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        /* An overwrite of an existing non-empty file is deferred (see
         * s_overwrite_pending). It needs write access to settle later. */
        int defer = disposition_overwrites(CreateDisposition)
                 && (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA))
                 && GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)
                 && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                 && (fad.nFileSizeHigh || fad.nFileSizeLow);
        h = INVALID_HANDLE_VALUE;
        if (defer) {
            h = CreateFileW(win_path, access, xbox_share_to_win32(ShareAccess),
                NULL, OPEN_EXISTING, flags_and_attrs, NULL);
            if (h != INVALID_HANDLE_VALUE && !overwrite_mark(h))
                truncate_to_zero(h);        /* no slot to defer in */
            else if (h != INVALID_HANDLE_VALUE)
                XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: overwrite of %S deferred", win_path);
        }
        if (h == INVALID_HANDLE_VALUE) {    /* not deferred, or it vanished */
            h = CreateFileW(win_path, access,
                xbox_share_to_win32(ShareAccess), NULL,
                xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
            if (h != INVALID_HANDLE_VALUE && CreateDisposition == XBOX_FILE_OVERWRITE)
                truncate_to_zero(h);        /* OPEN_EXISTING above */
        }
    }

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        xbox_saveguard_opened(guard, NULL, 0);
        /* Kept for the caller's trace. An NTSTATUS says "it did not open";
         * only the Win32 error distinguishes a title probing for a file that
         * is genuinely absent from one it cannot open because this runtime
         * already holds it open with a share mode the second open forbids --
         * and those need opposite responses. */
        g_xbox_last_file_error = (uint32_t)err;
        /* A warning, not a compiled-out trace: a failed open is how a title
         * silently decides a volume or asset is missing, and in a Release
         * build that decision was invisible. */
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "NtCreateFile FAILED: %S (err=%u)", win_path, err);
        NTSTATUS st = win32_file_status(err);
        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }
        return st;
    }

    *FileHandle = h;
    xbox_saveguard_opened(guard, h, 1);
    if (media)
        media_mark(h);
    cache_vol_mark(h, cache_volume ? cache_volume
                                   : cache_vol_open(ObjectAttributes, get_xbox_path(ObjectAttributes)));
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE))
        part_handle_add(h, xbox_partition_image_bytes(xbox_partition_image_number(win_path)));
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = create_information(CreateDisposition, existed);
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %S -> handle=%p", win_path, h);
    return STATUS_SUCCESS;
}

static NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_read = 0;
    BOOL result;
    OVERLAPPED ov;
    ULONGLONG part_bytes = xbox_PartitionHandleBytes(FileHandle);
    LARGE_INTEGER start;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    overwrite_settle(FileHandle);
    start.QuadPart = 0;
    if (ByteOffset && ByteOffset->QuadPart >= 0)
        start = *ByteOffset;
    else if (part_bytes) {
        LARGE_INTEGER zero = {0};
        SetFilePointerEx(FileHandle, zero, &start, FILE_CURRENT);
    }
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        /* Only a read that delivered moves the position (NT: a failed
         * request, END_OF_FILE included, leaves CurrentByteOffset alone).
         * Put it back if this one did not (BO-221, see the POSIX backend). */
        LARGE_INTEGER zero = {0}, was;
        BOOL have = SetFilePointerEx(FileHandle, zero, &was, FILE_CURRENT);
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, &ov);
        if (have && (!result || bytes_read == 0))
            SetFilePointerEx(FileHandle, was, NULL, FILE_BEGIN);
    } else {
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, NULL);
    }

    /* A partition image holds only what has been written to it, so the rest
     * of the partition reads as zeros, as an untouched disk does. */
    if (part_bytes && (result || GetLastError() == ERROR_HANDLE_EOF)) {
        ULONG fill = part_zero_fill(part_bytes, (ULONGLONG)start.QuadPart,
                                    bytes_read, Length, Buffer);
        if (fill) {
            LARGE_INTEGER pos;
            bytes_read += fill;
            pos.QuadPart = start.QuadPart + bytes_read;
            SetFilePointerEx(FileHandle, pos, NULL, FILE_BEGIN);
            result = TRUE;
        }
    }

    if (result || GetLastError() == ERROR_HANDLE_EOF) {
        IoStatusBlock->Information = bytes_read;
        if (bytes_read == 0 && Length > 0) {
            IoStatusBlock->Status = STATUS_END_OF_FILE;
            return STATUS_END_OF_FILE;
        }
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    {
        DWORD err = GetLastError();
        NTSTATUS st = win32_file_status(err);
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p, len=%u) failed err=%u",
                   FileHandle, Length, err);
        IoStatusBlock->Status = st;
        IoStatusBlock->Information = 0;
        return st;
    }
}

static NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_written = 0;
    BOOL result;
    OVERLAPPED ov;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    overwrite_settle(FileHandle);
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        LARGE_INTEGER zero = {0}, was;   /* as in NtReadFile (BO-221) */
        BOOL have = SetFilePointerEx(FileHandle, zero, &was, FILE_CURRENT);
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, &ov);
        if (have && (!result || bytes_written == 0))
            SetFilePointerEx(FileHandle, was, NULL, FILE_BEGIN);
    } else {
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, NULL);
    }

    if (result) {
        xbox_saveguard_wrote(FileHandle, bytes_written, ByteOffset && ByteOffset->QuadPart >= 0
                                                        ? (long long)ByteOffset->QuadPart : -1);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = bytes_written;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    {
        DWORD err = GetLastError();
        NTSTATUS st = win32_file_status(err);
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p, len=%u) failed err=%u",
                   FileHandle, Length, err);
        xbox_saveguard_failed(FileHandle, ByteOffset && ByteOffset->QuadPart >= 0
                                          ? (long long)ByteOffset->QuadPart : -1, Length, err, 0);
        IoStatusBlock->Status = st;
        IoStatusBlock->Information = 0;
        return st;
    }
}

static void dir_context_release(HANDLE FileHandle);

static NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        overwrite_settle(Handle);
        dir_context_release(Handle);
        xbox_saveguard_close(Handle);
        cache_vol_take(Handle, 1);
        part_handle_drop(Handle);
        media_drop(Handle);
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    WCHAR win_path[MAX_PATH];
    if (media_open(ObjectAttributes, get_xbox_path(ObjectAttributes)))
        return media_refuse("NtDeleteFile", get_xbox_path(ObjectAttributes));
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %S", win_path);
    xbox_saveguard_deleting(win_path);
    if (DeleteFileW(win_path)) {
        xbox_saveguard_name_deleted(win_path);
        return STATUS_SUCCESS;
    }
    if (GetLastError() == ERROR_FILE_NOT_FOUND && xbox_saveguard_name_deleted(win_path))
        return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    /* Why it failed, not "no such name" for everything: a directory with
     * something in it says so (MisterAlex95/Xrecomp f6775f90, MIT). */
    switch (GetLastError()) {
        case ERROR_DIR_NOT_EMPTY:  return STATUS_DIRECTORY_NOT_EMPTY;
        case ERROR_ACCESS_DENIED:  return STATUS_ACCESS_DENIED;
        case ERROR_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
        default:                   return STATUS_OBJECT_NAME_NOT_FOUND;
    }
}

static NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    /* Not for a position query: XAPI SetEndOfFile makes one before it
     * sets the end of file, and a pending overwrite must survive it. */
    if (FileInformationClass != XboxFilePositionInformation)
        overwrite_settle(FileHandle);

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->AllocationSize.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->AllocationSize.QuadPart + 4095) & ~4095LL;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            /* A partition image: the partition's size, not what is written. */
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->NumberOfLinks = fi.nNumberOfLinks;
            info->DeletePending = FALSE;
            info->Directory = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            LARGE_INTEGER pos, zero;
            zero.QuadPart = 0;
            if (!SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT))
                return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileInternalInformation: {
            /* FILE_INTERNAL_INFORMATION: the file's index. XAPI's
             * GetFileInformationByHandle asks for it (its nFileIndex), and
             * fails as a whole when it is refused. */
            BY_HANDLE_FILE_INFORMATION fi;
            if (Length < 8)
                return STATUS_INFO_LENGTH_MISMATCH;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            ((PLARGE_INTEGER)FileInformation)->LowPart  = fi.nFileIndexLow;
            ((PLARGE_INTEGER)FileInformation)->HighPart = (LONG)fi.nFileIndexHigh;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 8;
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

static NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (!SetFilePointerEx(FileHandle, info->CurrentByteOffset, NULL, FILE_BEGIN)) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetFilePosition failed: offset=%lld err=%u",
                    (long long)info->CurrentByteOffset.QuadPart, GetLastError());
                return STATUS_UNSUCCESSFUL;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            LARGE_INTEGER cur, zero = {0};
            if (!handle_may_write(FileHandle)) {
                XBOX_TRACE(XBOX_LOG_FILE, "SetEndOfFile on a read-only handle: access denied");
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            /* A pending overwrite ends here: SetEndOfFile to the new size
             * keeps the old bytes below it (see s_overwrite_pending). */
            overwrite_take(FileHandle);
            SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
            SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
            if (!SetEndOfFile(FileHandle)) {
                DWORD err = GetLastError();
                WCHAR p[MAX_PATH];
                if (!GetFinalPathNameByHandleW(FileHandle, p, MAX_PATH, 0))
                    wcscpy_s(p, MAX_PATH, L"?");
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetEndOfFile failed: size=%lld err=%u access=0x%08X %S",
                    (long long)info->EndOfFile.QuadPart, err,
                    (unsigned)handle_granted_access(FileHandle), p);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
                if (GetFileSizeEx(FileHandle, &cur))
                    xbox_saveguard_failed(FileHandle, cur.QuadPart,
                                          info->EndOfFile.QuadPart - cur.QuadPart, err, 1);
                return err == ERROR_ACCESS_DENIED ? STATUS_ACCESS_DENIED
                     : err == ERROR_DISK_FULL     ? STATUS_DISK_FULL
                                                  : STATUS_UNSUCCESSFUL;
            }
            if (cur.QuadPart <= info->EndOfFile.QuadPart)
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            xbox_saveguard_resized(FileHandle, info->EndOfFile.QuadPart);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            /* Reserve space for a file. Halo's save path calls this before
             * writing, and an unimplemented class here returned
             * STATUS_NOT_IMPLEMENTED, which the title turned into DOS error
             * 317 and reported as "couldn't open or create saved game file".
             *
             * Same payload shape as EndOfFile: one LARGE_INTEGER. Windows
             * FileAllocationInfo is the direct equivalent; if the filesystem
             * declines it, fall back to setting the size, since the caller
             * only needs the space to exist. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            FILE_ALLOCATION_INFO fai;
            LARGE_INTEGER before;
            if (!handle_may_write(FileHandle)) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_settle(FileHandle);
            before.QuadPart = 0;
            GetFileSizeEx(FileHandle, &before);
            fai.AllocationSize = info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo,
                                            &fai, sizeof(fai))) {
                LARGE_INTEGER cur, zero = {0};
                SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
                SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
                SetEndOfFile(FileHandle);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            }
            {
                LARGE_INTEGER now;      /* below the end it cuts the file */
                if (GetFileSizeEx(FileHandle, &now) && now.QuadPart != before.QuadPart)
                    xbox_saveguard_resized(FileHandle, now.QuadPart);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            if (info->DeleteFile && media_handle(FileHandle)) {
                IoStatusBlock->Status = media_refuse("delete mark", NULL);
                return STATUS_ACCESS_DENIED;
            }
            FILE_DISPOSITION_INFO fdi;
            fdi.DeleteFile = info->DeleteFile;
            if (!info->DeleteFile)
                xbox_saveguard_undeleted(FileHandle);
            if (info->DeleteFile)
                xbox_saveguard_deleted(FileHandle);
            if (!SetFileInformationByHandle(FileHandle, FileDispositionInfo, &fdi, sizeof(fdi))) {
                DWORD err = GetLastError();
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "SetFileDispositionInfo failed: err=%u", err);
                /* A directory with something in it refuses the mark, as
                 * the FAT/FATX file systems do (fastfat FatSetDispositionInfo):
                 * the caller learns it now, not from a directory that stays. */
                if (err == ERROR_DIR_NOT_EMPTY && info->DeleteFile) {
                    xbox_saveguard_undeleted(FileHandle);
                    IoStatusBlock->Status = STATUS_DIRECTORY_NOT_EMPTY;
                    return STATUS_DIRECTORY_NOT_EMPTY;
                }
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            FILETIME ct, at, wt;
            ct.dwLowDateTime = info->CreationTime.LowPart;
            ct.dwHighDateTime = info->CreationTime.HighPart;
            at.dwLowDateTime = info->LastAccessTime.LowPart;
            at.dwHighDateTime = info->LastAccessTime.HighPart;
            wt.dwLowDateTime = info->LastWriteTime.LowPart;
            wt.dwHighDateTime = info->LastWriteTime.HighPart;
            SetFileTime(FileHandle, &ct, &at, &wt);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

/* The folder to ask for the free space of the volume h is on: its own, or
 * the one its file is in; for a handle without a path the save folder. The
 * current directory's volume, asked before, is where the game was started,
 * and the saves can be on another drive (kernel_fs_size test). */
BOOL xbox_volume_query_dir(HANDLE h, WCHAR *dir, DWORD n)
{
    BY_HANDLE_FILE_INFORMATION fi;
    char save[MAX_PATH * 3];
    DWORD used = GetFinalPathNameByHandleW(h, dir, n, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (used && used + 1 < n && GetFileInformationByHandle(h, &fi)) {
        if (!(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            while (used && dir[used - 1] != L'\\')
                used--;
        else if (dir[used - 1] != L'\\')
            dir[used++] = L'\\';      /* a share's root needs it */
        dir[used] = 0;
        return used > 0;
    }
    return xbox_path_save_dir(save, sizeof save)
        && MultiByteToWideChar(CP_UTF8, 0, save, -1, dir, (int)n) > 0;
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsVolumeInformation: {
            /* FILE_FS_VOLUME_INFORMATION: creation time (8), serial (4),
             * label length (4), SupportsObjects (1), label. XAPI's
             * GetFileInformationByHandle asks for it first (its
             * dwVolumeSerialNumber) and fails as a whole when it is refused:
             * Double-S.T.E.A.L 2's XFONT_OpenBitmapFont did, and the title
             * put up its disc error screen. No label. */
            BY_HANDLE_FILE_INFORMATION fi;
            uint8_t *b = (uint8_t *)FsInformation;
            uint32_t serial = 0x44533200u;
            if (Length < 0x11)
                return STATUS_INFO_LENGTH_MISMATCH;
            if (GetFileInformationByHandle(FileHandle, &fi))
                serial = fi.dwVolumeSerialNumber;
            memset(b, 0, Length < 0x18 ? Length : 0x18);
            memcpy(b + 8, &serial, 4);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 0x11;
            return STATUS_SUCCESS;
        }
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            ULARGE_INTEGER free_bytes, total_bytes, total_free;
            if (Length < sizeof(XBOX_FILE_FS_SIZE_INFORMATION)) {
                IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
                IoStatusBlock->Information = 0;
                return STATUS_INFO_LENGTH_MISMATCH;
            }
            ULONG spc = cache_vol_sectors(cache_vol_take(FileHandle, 0));
            WCHAR dir[1024];
            BOOL ok = GetDiskFreeSpaceExW(xbox_volume_query_dir(FileHandle, dir, 1024) ? dir : NULL,
                                          &free_bytes, &total_bytes, &total_free);
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = spc;
            xbox_fs_size_fill(info, (ULONGLONG)XBOX_BYTES_PER_SECTOR * spc, ok != 0,
                              ok ? total_bytes.QuadPart : 0, ok ? free_bytes.QuadPart : 0);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileFsAttributeInformation:
            return fs_attribute_info(FileHandle, FsInformation, Length, IoStatusBlock);
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    if (!FlushFileBuffers(FileHandle)) {
        /* Said once: the guard's own flush at the close would not hear it. */
        DWORD err = GetLastError();
        LARGE_INTEGER size;
        if (GetFileSizeEx(FileHandle, &size))
            xbox_saveguard_failed(FileHandle, 0, size.QuadPart, err, 0);
    }
    xbox_saveguard_flushed(FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    WCHAR win_path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    xbox_saveguard_settle(win_path);

    /* A missing name in a folder that is there is NAME_NOT_FOUND, a missing
     * folder on the way PATH_NOT_FOUND, as NtCreateFile answers: Conker:
     * Live and Reloaded makes a Z: folder's parents only when told the path
     * is missing (Xermu a68158f7, GPL, idea only). Both were NAME_NOT_FOUND. */
    if (!GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err == ERROR_PATH_NOT_FOUND
                || (err == ERROR_FILE_NOT_FOUND && !xbox_host_parent_exists(win_path)))
            return STATUS_OBJECT_PATH_NOT_FOUND;
        if (err == ERROR_FILE_NOT_FOUND)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        return STATUS_UNSUCCESSFUL;
    }

    FileInformation->CreationTime.LowPart    = fad.ftCreationTime.dwLowDateTime;
    FileInformation->CreationTime.HighPart   = fad.ftCreationTime.dwHighDateTime;
    FileInformation->LastAccessTime.LowPart  = fad.ftLastAccessTime.dwLowDateTime;
    FileInformation->LastAccessTime.HighPart = fad.ftLastAccessTime.dwHighDateTime;
    FileInformation->LastWriteTime.LowPart   = fad.ftLastWriteTime.dwLowDateTime;
    FileInformation->LastWriteTime.HighPart  = fad.ftLastWriteTime.dwHighDateTime;
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    FileInformation->AllocationSize.QuadPart = (FileInformation->EndOfFile.QuadPart + 4095) & ~4095LL;
    FileInformation->FileAttributes = fad.dwFileAttributes;
    return STATUS_SUCCESS;
}

/* Directory scans: see the POSIX version for the rules (a scan stays with
 * its handle past its end, the first call's mask is kept, a first call that
 * matches nothing is NO_SUCH_FILE, a file handle is refused). Ported from
 * rtaranu/xboxrecomp 0c391fea (MIT), with this file's saveguard names and
 * "*.*" reading kept. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE file_handle;             /* the slot's owner; NULL when free */
    HANDLE find_handle;             /* NULL before the first call and after the end */
    BOOL   first_done;
    BOOL   ended;                   /* past the end: NO_MORE_FILES until a restart */
    WCHAR  mask[MAX_PATH];          /* the scan's mask, kept for later calls */
    WIN32_FIND_DATAW find_data;
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

static void dir_context_reset(DIR_CONTEXT *c, HANDLE owner)
{
    if (c->find_handle && c->find_handle != INVALID_HANDLE_VALUE)
        FindClose(c->find_handle);
    c->file_handle = owner;
    c->find_handle = NULL;
    c->first_done = FALSE;
    c->ended = FALSE;
    c->mask[0] = 0;
}

/* The handle is being closed: its enumeration ends with it. An enumeration
 * the title stopped before STATUS_NO_MORE_FILES used to stay in the table,
 * keyed by a handle value the host hands out again, so the next directory
 * opened under that value continued the old listing with the old mask; see
 * the POSIX version. */
static void dir_context_release(HANDLE FileHandle)
{
    if (!s_dir_cs_init)
        return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].file_handle == FileHandle)
            dir_context_reset(&s_dir_contexts[i], NULL);
    LeaveCriticalSection(&s_dir_cs);
}

/* The handle's scan, or a new one: a free slot, else one whose scan ended
 * (that handle then starts afresh, all a full table can offer). */
static DIR_CONTEXT* find_or_create_dir_context(HANDLE FileHandle, BOOL create)
{
    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    if (!create) { LeaveCriticalSection(&s_dir_cs); return NULL; }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
            DIR_CONTEXT *c = &s_dir_contexts[i];
            if (pass == 0 ? c->file_handle == NULL : c->find_handle == NULL) {
                dir_context_reset(c, FileHandle);
                LeaveCriticalSection(&s_dir_cs);
                return c;
            }
        }
    }
    LeaveCriticalSection(&s_dir_cs);
    return NULL;
}

/* Step to the next entry that is neither a host dot directory (FATX has
 * none) nor a saveguard file. FALSE at the end, with the search closed. */
static BOOL dir_next_entry(DIR_CONTEXT *ctx, BOOL have_one)
{
    for (;;) {
        if (!have_one && !FindNextFileW(ctx->find_handle, &ctx->find_data))
            break;
        have_one = FALSE;
        if (wcscmp(ctx->find_data.cFileName, L".") &&
            wcscmp(ctx->find_data.cFileName, L"..") &&
            !xbox_saveguard_hidden_name(ctx->find_data.cFileName))
            return TRUE;
    }
    FindClose(ctx->find_handle);
    ctx->find_handle = NULL;
    ctx->ended = TRUE;
    return FALSE;
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    DIR_CONTEXT* ctx;
    PXBOX_FILE_DIRECTORY_INFORMATION entry;
    NTSTATUS st;
    BOOL first;
    (void)Event; (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }
    /* Too small for the fixed part: refused before an entry is consumed. */
    if (Length < XBOX_DIRINFO_HEADER) {
        IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    if (!FileHandle || FileHandle == INVALID_HANDLE_VALUE) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;    /* a NULL owner marks a free slot */
    }

    ctx = find_or_create_dir_context(FileHandle, FALSE);
    if (!ctx) {
        BY_HANDLE_FILE_INFORMATION fi;
        if (GetFileInformationByHandle(FileHandle, &fi)
                && !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
            return STATUS_INVALID_PARAMETER;
        }
        ctx = find_or_create_dir_context(FileHandle, TRUE);
        if (!ctx)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    first = !ctx->first_done;

    if (first || RestartScan) {
        WCHAR search_path[MAX_PATH];
        WCHAR dir_path[MAX_PATH];
        DWORD path_len;
        if (ctx->find_handle) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
        }
        /* A restart may name a new mask; without one it keeps the old. A
         * zero-length mask is no mask, even with a buffer: it built "dir\"
         * here, which matches nothing (Crimson Skies indexes the disc root
         * with one and called it a dirty disc; nacholuver1 021fb1b1, MIT). */
        if (FileName && FileName->Buffer && FileName->Length > 0
                && FileName->Length < MAX_PATH) {
            if (dirinfo_mask_is_all(FileName)) {
                wcscpy_s(ctx->mask, MAX_PATH, L"*");
            } else {
                WCHAR raw[MAX_PATH];
                int n = MultiByteToWideChar(XBOX_GUEST_CP, 0, FileName->Buffer,
                                            FileName->Length, raw, MAX_PATH - 1);
                raw[n > 0 ? n : 0] = L'\0';
                /* An exact name (no wildcard) is looked for as it is kept. */
                if (wcspbrk(raw, L"*?<>\"") || !xbox_host_path_escape(raw, ctx->mask, MAX_PATH))
                    wcscpy_s(ctx->mask, MAX_PATH, raw);
            }
        }
        if (!ctx->mask[0])
            wcscpy_s(ctx->mask, MAX_PATH, L"*");
        path_len = GetFinalPathNameByHandleW(FileHandle, dir_path, MAX_PATH,
                                             FILE_NAME_NORMALIZED);
        if (path_len == 0 || path_len >= MAX_PATH) {
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        WCHAR* clean_path = dir_path;
        if (wcsncmp(clean_path, L"\\\\?\\", 4) == 0)
            clean_path += 4;
        swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, ctx->mask);
        xbox_saveguard_settle(search_path);
        ctx->first_done = TRUE;
        ctx->ended = FALSE;
        ctx->find_handle = FindFirstFileW(search_path, &ctx->find_data);
        if (ctx->find_handle == INVALID_HANDLE_VALUE) {
            ctx->find_handle = NULL;
            ctx->ended = TRUE;
        }
        if (!ctx->find_handle || !dir_next_entry(ctx, TRUE)) {
            st = first ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
            IoStatusBlock->Status = st;
            return st;
        }
    } else if (ctx->ended || !ctx->find_handle || !dir_next_entry(ctx, FALSE)) {
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        return STATUS_NO_MORE_FILES;
    }

    entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);
    char filename_ansi[MAX_PATH];
    WCHAR title_name[MAX_PATH];
    xbox_host_name_unescape(ctx->find_data.cFileName, title_name, MAX_PATH);
    int name_len = WideCharToMultiByte(XBOX_GUEST_CP, 0, title_name, -1,
                                       filename_ansi, MAX_PATH, NULL, NULL);
    if (name_len > 0) name_len--;

    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    entry->CreationTime.LowPart   = ctx->find_data.ftCreationTime.dwLowDateTime;
    entry->CreationTime.HighPart  = ctx->find_data.ftCreationTime.dwHighDateTime;
    entry->LastAccessTime.LowPart = ctx->find_data.ftLastAccessTime.dwLowDateTime;
    entry->LastAccessTime.HighPart = ctx->find_data.ftLastAccessTime.dwHighDateTime;
    entry->LastWriteTime.LowPart  = ctx->find_data.ftLastWriteTime.dwLowDateTime;
    entry->LastWriteTime.HighPart = ctx->find_data.ftLastWriteTime.dwHighDateTime;
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = ((LONGLONG)ctx->find_data.nFileSizeHigh << 32) | ctx->find_data.nFileSizeLow;
    entry->AllocationSize.QuadPart = (entry->EndOfFile.QuadPart + 4095) & ~4095LL;
    entry->FileAttributes = ctx->find_data.dwFileAttributes;
    return dirinfo_finish(entry, Length, filename_ansi, name_len > 0 ? name_len : 0,
                          IoStatusBlock);
}

/* Rename an open file. See the POSIX version for the cases; this one asks
 * the handle to do it (FileRenameInfo), which needs DELETE access, and falls
 * back to MoveFileExW on the path the handle names.
 * ponytail: untested on a Windows host. */
NTSTATUS __stdcall xbox_RenameFileByHandle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists)
{
    WCHAR src[MAX_PATH], dst[MAX_PATH];
    const char *name = get_xbox_path(NewName);
    DWORD n;

    if (!name || !*name)
        return STATUS_INVALID_PARAMETER;
    if (xbox_path_has_dot_dot(name))
        return STATUS_OBJECT_NAME_INVALID;
    if (media_rename_target(FileHandle, NewName))
        return media_refuse("rename", name);
    n = GetFinalPathNameByHandleW(FileHandle, src, MAX_PATH,
                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= MAX_PATH)
        return STATUS_INVALID_HANDLE;

    if (!NewName->RootDirectory && !strchr(name, '\\') && !strchr(name, ':')) {
        WCHAR *slash = wcsrchr(src, L'\\');
        size_t dir = slash ? (size_t)(slash - src) + 1 : 0;
        memcpy(dst, src, dir * sizeof(WCHAR));
        WCHAR raw[MAX_PATH];
        if (!MultiByteToWideChar(XBOX_GUEST_CP, 0, name, -1, raw, MAX_PATH)
                || !xbox_host_path_escape(raw, dst + dir, MAX_PATH - dir))
            return STATUS_OBJECT_NAME_INVALID;
    } else if (!translate_obj_path(NewName, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    xbox_saveguard_renaming(dst);

    {
        size_t len = wcslen(dst);
        size_t bytes = sizeof(FILE_RENAME_INFO) + len * sizeof(WCHAR);
        FILE_RENAME_INFO *fri = (FILE_RENAME_INFO *)calloc(1, bytes);
        BOOL ok = FALSE;
        if (fri) {
            fri->ReplaceIfExists = ReplaceIfExists ? TRUE : FALSE;
            fri->RootDirectory = NULL;
            fri->FileNameLength = (DWORD)(len * sizeof(WCHAR));
            memcpy(fri->FileName, dst, (len + 1) * sizeof(WCHAR));
            ok = SetFileInformationByHandle(FileHandle, FileRenameInfo, fri,
                                            (DWORD)bytes);
            free(fri);
        }
        if (!ok)
            ok = MoveFileExW(src, dst,
                             ReplaceIfExists ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!ok)
            return win32_file_status(GetLastError());
    }
    xbox_saveguard_renamed(FileHandle, dst);
    fprintf(stderr, "  [FILE] rename %S -> %S\n", src, dst);
    fflush(stderr);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  POSIX backend  =================================== */
/* ======================================================================== */

/* Convert Xbox access mask + disposition to POSIX open() flags. */
static int posix_open_flags(ACCESS_MASK access, ULONG disposition)
{
    int wantWrite = (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL |
                               XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA)) != 0;
    int rw = wantWrite ? O_RDWR : O_RDONLY;
    int extra;

    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:    extra = O_CREAT | O_TRUNC; break;
        case XBOX_FILE_OPEN:         extra = 0;                 break;
        case XBOX_FILE_CREATE:       extra = O_CREAT | O_EXCL;  break;
        case XBOX_FILE_OPEN_IF:      extra = O_CREAT;           break;
        case XBOX_FILE_OVERWRITE:    extra = O_TRUNC;           break;
        case XBOX_FILE_OVERWRITE_IF: extra = O_CREAT | O_TRUNC; break;
        default:                     extra = 0;                 break;
    }
    /* O_TRUNC / O_CREAT imply write intent */
    if ((extra & (O_TRUNC | O_CREAT)) && rw == O_RDONLY)
        rw = O_RDWR;
    /* Append access alone writes at the end whatever the offset (NT); with
     * write access too (FILE_ALL_ACCESS) the offset counts, and Linux's
     * pwrite ignores it on an O_APPEND descriptor. */
    if ((access & XBOX_FILE_APPEND_DATA)
            && !(access & (XBOX_FILE_WRITE_DATA | XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL)))
        extra |= O_APPEND;
    return rw | extra;
}

/* FATX overwrite semantics.
 *
 * An overwrite open (FILE_SUPERSEDE, FILE_OVERWRITE, FILE_OVERWRITE_IF) of an
 * existing file sets its size to 0 on FATX, but FATX keeps no valid-data
 * length: growing the file again with SetEndOfFile, without writing, brings
 * back the bytes already on disk. A title can rely on this to build a
 * utility-drive texture cache:
 *
 *   CreateFile(x.tmp, CREATE_ALWAYS, NO_BUFFERING|OVERLAPPED)
 *   SetEndOfFile(size rounded up to 512); WriteFile(all of it); CloseHandle
 *   CreateFile(x.tmp, CREATE_ALWAYS)      <- the second overwrite
 *   SetEndOfFile(true size); CloseHandle; rename x.tmp -> x.dat
 *
 * The second open only trims the sector padding. With O_TRUNC the host
 * filesystem zero-fills on the regrow, so every cache file came out as zeros
 * of the right length, and the game later loaded zero textures from them.
 *
 * So an overwrite of an existing non-empty file is opened without O_TRUNC
 * and marked pending. If the first thing done with the handle is setting
 * the end of file, that is a plain ftruncate to the new size, which keeps
 * the old bytes below it as FATX does. Anything else (read, write, size
 * query, allocation, close) first truncates to 0, which is the normal
 * overwrite. The table is indexed by host fd. */
#define FATX_PENDING_MAX 4096
static volatile unsigned char s_overwrite_pending[FATX_PENDING_MAX];

static int disposition_overwrites(ULONG disposition)
{
    return disposition == XBOX_FILE_SUPERSEDE
        || disposition == XBOX_FILE_OVERWRITE
        || disposition == XBOX_FILE_OVERWRITE_IF;
}

/* Finish a pending overwrite: truncate to 0. */
static void overwrite_settle(int fd)
{
    if (fd >= 0 && fd < FATX_PENDING_MAX && s_overwrite_pending[fd]) {
        s_overwrite_pending[fd] = 0;
        if (ftruncate(fd, 0) != 0) { /* nothing more to do */ }
    }
}

/* Take the pending mark without truncating (end-of-file set). Returns 1 if
 * the handle was pending. */
static int overwrite_take(int fd)
{
    if (fd >= 0 && fd < FATX_PENDING_MAX && s_overwrite_pending[fd]) {
        s_overwrite_pending[fd] = 0;
        return 1;
    }
    return 0;
}

static void unix_to_filetime(time_t sec, long nsec, LARGE_INTEGER* out)
{
    /* 100-ns ticks since 1601-01-01 */
    ULONGLONG t = 116444736000000000ULL
                + (ULONGLONG)sec * 10000000ULL
                + (ULONGLONG)nsec / 100ULL;
    out->LowPart  = (DWORD)(t & 0xFFFFFFFFULL);
    out->HighPart = (LONG)(t >> 32);
}

static ULONG mode_to_xbox_attrs(mode_t m)
{
    ULONG a = 0;
    if (S_ISDIR(m))      a |= XBOX_FILE_ATTRIBUTE_DIRECTORY;
    if (!(m & S_IWUSR))  a |= XBOX_FILE_ATTRIBUTE_READONLY;
    if (a == 0)          a = XBOX_FILE_ATTRIBUTE_NORMAL;
    return a;
}

/* See the Win32 version: the same test, the same answer. */
int xbox_host_parent_exists(const xbox_host_char *host_path)
{
    char dir[MAX_PATH];
    const char *cut;
    struct stat st;

    if (!host_path)
        return 0;
    cut = strrchr(host_path, '/');
    if (!cut || cut == host_path || (size_t)(cut - host_path) >= sizeof dir)
        return 0;
    memcpy(dir, host_path, (size_t)(cut - host_path));
    dir[cut - host_path] = '\0';
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

/* 0 for a handle on a directory that has entries; 1 for an empty one and
 * for anything that is not a directory. */
static int posix_dir_empty(HANDLE h)
{
    int fd = w32_handle_fd(h), dfd, empty = 1;
    struct stat st;
    DIR *d;
    struct dirent *e;

    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode))
        return 1;
    dfd = openat(fd, ".", O_RDONLY | O_DIRECTORY);
    if (dfd < 0 || !(d = fdopendir(dfd))) {
        if (dfd >= 0) close(dfd);
        return 1;
    }
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            empty = 0;
            break;
        }
    closedir(d);
    return empty;
}

static NTSTATUS errno_to_status(int e)
{
    switch (e) {
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case ENOMEM:  return STATUS_NO_MEMORY;
        case EMFILE:
        case ENFILE:  return STATUS_TOO_MANY_OPENED_FILES;
        default:      return STATUS_UNSUCCESSFUL;
    }
}

/* A failed read or write on a handle that is open: EBADF there is a read
 * through a write-only handle or the reverse, which the console and the
 * Win32 backend answer ACCESS_DENIED; a full disk is DISK_FULL. It was
 * STATUS_UNSUCCESSFUL for everything (rtaranu/xboxrecomp bd95c2b1, MIT, for
 * the Win32 side). */
static NTSTATUS io_errno_status(int e)
{
    switch (e) {
        case EBADF:  return STATUS_ACCESS_DENIED;
        case ENOSPC:
        case EDQUOT:                    /* the player's quota is the disk */
        case EFBIG:  return STATUS_DISK_FULL;
        default:     return errno_to_status(e);
    }
}

/* An Xbox OBJECT_ATTRIBUTES path to a host path, relative to its
 * RootDirectory handle when it has one and the name is not absolute, as the
 * Win32 backend's translate_obj_path does. XAPI opens a save's files that
 * way: MechAssault 2 creates U:\<save>\ and then opens "SaveMeta.xbx" on
 * the directory's handle; resolved against the current directory it failed
 * (path not found), the profile was never made, and the front end ran with
 * an unconstructed menu object (null vtable) and drew no menus. */
static BOOL posix_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                           char *host_path, size_t size)
{
    const char *xbox_path = get_xbox_path(ObjectAttributes);
    const char *base;
    size_t n, keep, i;

    if (!xbox_path)
        return FALSE;
    if (!ObjectAttributes->RootDirectory || xbox_path[0] == '\\'
            || (xbox_path[0] && xbox_path[1] == ':'))
        return xbox_translate_path(xbox_path, host_path, (DWORD)size);
    /* A ".." would climb out of the directory (see xbox_path_has_dot_dot). */
    if (xbox_path_has_dot_dot(xbox_path))
        return FALSE;
    base = w32_handle_path(ObjectAttributes->RootDirectory);
    if (!base)
        return FALSE;
    n = keep = strlen(base);
    if (n + 1 + strlen(xbox_path) >= size)
        return FALSE;
    memcpy(host_path, base, n);
    if (n && host_path[n - 1] != '/')
        host_path[n++] = '/';
    for (i = 0; xbox_path[i]; i++)
        host_path[n++] = xbox_path[i] == '\\' ? '/' : xbox_path[i];
    host_path[n] = 0;
    xbox_path_fold_case(host_path, keep);   /* as for a full path */
    return TRUE;
}

static NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    char host_path[MAX_PATH];
    (void)AllocationSize; (void)FileAttributes; (void)ShareAccess;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    if (!posix_obj_path(ObjectAttributes, host_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    int media = media_open(ObjectAttributes, get_xbox_path(ObjectAttributes));

    int fd;
    int cache_volume = 0;

    /* FILE_NON_DIRECTORY_FILE means "fail if this is a directory", and
     * nothing here enforced it. Win32 gets the refusal for free: CreateFileW
     * without FILE_FLAG_BACKUP_SEMANTICS cannot open one. POSIX open() opens a
     * directory read-only quite happily, so the caller got a handle it was
     * promised it would not, and found out later.
     *
     * STATUS_ACCESS_DENIED, not the STATUS_FILE_IS_A_DIRECTORY a real NT
     * kernel returns here: the Win32 backend reaches this through
     * CreateFileW failing with ERROR_ACCESS_DENIED, which maps to
     * STATUS_ACCESS_DENIED above. Matching the other backend matters more
     * than matching NT, because a title that switches on the status would
     * otherwise take a different branch per host. */
    if (CreateOptions & XBOX_FILE_NON_DIRECTORY_FILE) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISDIR(st.st_mode)) {
            XBOX_TRACE(XBOX_LOG_FILE,
                       "NtCreateFile: %s is a directory, refused for "
                       "FILE_NON_DIRECTORY_FILE", host_path);
            if (IoStatusBlock) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                IoStatusBlock->Information = 0;
            }
            return STATUS_ACCESS_DENIED;
        }
    }

    /* A partition device opened as a directory: the volume, for a free-space
     * query, rather than the image's bytes. As in the Win32 backend, the
     * directory holding the image answers that. */
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            char *slash = strrchr(host_path, '/');
            if (slash && slash != host_path) {
                cache_volume = xbox_is_cache_partition_image(slash + 1);
                *slash = '\0';
                xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                         "NtCreateFile: directory open of a device image, "
                         "using its containing directory instead");
            }
        }
    }
    /* What the open did, for IoStatusBlock.Information: the name as the
     * title sees it, before a save's shadow stands in for it. */
    struct stat pre;
    int existed = stat(host_path, &pre) == 0;
    if (media) {
        if (media_open_refused(CreateDisposition, existed)) {
            g_xbox_last_file_error = 5u;    /* ERROR_ACCESS_DENIED */
            if (IoStatusBlock) {
                IoStatusBlock->Status = media_refuse("NtCreateFile", get_xbox_path(ObjectAttributes));
                IoStatusBlock->Information = 0;
            }
            return STATUS_ACCESS_DENIED;
        }
        DesiredAccess = media_read_access(DesiredAccess);
        CreateDisposition = XBOX_FILE_OPEN;     /* it exists, or was refused */
    }

    /* A save file opened for writing is a new file beside it (kernel_saveguard.h). */
    void *guard = xbox_saveguard_open(host_path, MAX_PATH, guard_mode(DesiredAccess, CreateDisposition),
                                      (CreateOptions & XBOX_FILE_DIRECTORY_FILE) != 0);
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF) {
            if (mkdir(host_path, 0755) == 0)
                existed = 0;
            else if (errno == EEXIST) {
                existed = 1;
                /* FILE_CREATE of a directory that is there collides, as
                 * for a file: XAPI's CreateDirectory reports
                 * ERROR_ALREADY_EXISTS from it. */
                if (CreateDisposition == XBOX_FILE_CREATE) {
                    xbox_saveguard_opened(guard, NULL, 0);
                    g_xbox_last_file_error = 80u;   /* ERROR_FILE_EXISTS */
                    if (IoStatusBlock) {
                        IoStatusBlock->Status = STATUS_OBJECT_NAME_COLLISION;
                        IoStatusBlock->Information = 0;
                    }
                    return STATUS_OBJECT_NAME_COLLISION;
                }
            }
        }
        fd = open(host_path, O_RDONLY | O_DIRECTORY);
    } else {
        int flags = posix_open_flags(DesiredAccess, CreateDisposition);
        struct stat st;
        int defer = disposition_overwrites(CreateDisposition)
                 && stat(host_path, &st) == 0 && S_ISREG(st.st_mode)
                 && st.st_size > 0;
        if (defer)
            flags &= ~O_TRUNC;
        fd = open(host_path, flags, 0644);
            if (fd >= 0 && fd < FATX_PENDING_MAX)
            s_overwrite_pending[fd] = (unsigned char)defer;
        else if (fd >= 0 && defer && ftruncate(fd, 0) != 0) {
            /* no slot to defer in: truncate now */
        }
    }

    if (fd < 0) {
        int e = errno;
        NTSTATUS st = errno_to_status(e);
        xbox_saveguard_opened(guard, NULL, 0);
        /* ENOENT covers a missing file and a missing directory alike. The
         * console and the Win32 backend (ERROR_PATH_NOT_FOUND) tell them
         * apart, and a title may branch on which, so POSIX does too. */
        int no_dir = e == ENOTDIR || (e == ENOENT && !xbox_host_parent_exists(host_path));
        if (no_dir)
            st = STATUS_OBJECT_PATH_NOT_FOUND;
        /* The Win32 code, as the Win32 backend keeps it, for the bridge's
         * FAILED line: it read win32 err=0 on every POSIX failure. */
        g_xbox_last_file_error = no_dir ? 3u
                               : e == ENOENT ? 2u
                               : (e == EACCES || e == EPERM) ? 5u
                               : e == EEXIST ? 80u
                               : (e == EMFILE || e == ENFILE) ? 4u : 0u;
        /* Not the title's fault, and easy to mistake for a missing file:
         * on stderr, where a tester's log has it. */
        if (e == EMFILE || e == ENFILE) {
            static volatile LONG warned;
            if (InterlockedExchange(&warned, 1) == 0) {
                fprintf(stderr, "  [FILE] out of host file descriptors (%s): "
                        "raise the open-file limit\n", host_path);
                fflush(stderr);
            }
        }
        XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile FAILED: %s (errno=%d)", host_path, e);
        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }
        return st;
    }

    *FileHandle = w32_open_handle(fd, host_path);
    xbox_saveguard_opened(guard, *FileHandle, 1);
    if (media && *FileHandle && *FileHandle != INVALID_HANDLE_VALUE)
        media_mark(*FileHandle);
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE))
        part_handle_add(*FileHandle, xbox_partition_image_bytes(xbox_partition_image_number(host_path)));
    cache_vol_mark(*FileHandle, cache_volume ? cache_volume
                                             : cache_vol_open(ObjectAttributes, get_xbox_path(ObjectAttributes)));
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = create_information(CreateDisposition, existed);
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %s -> handle=%p", host_path, *FileHandle);
    return STATUS_SUCCESS;
}

/* A position asked for past the end of a read-only file: the read or the
 * seek is going nowhere a title means to go, and whatever it reads next
 * there is the end. Said through XR_ERROR, so a release build with
 * diagnostic logging off keeps it too, sixteen times a run: the file, where
 * the position was, where it was asked to go, the size and the guest call
 * site (BO-221). */
static void file_note_past_end(HANDLE h, int fd, const char *what, long long to)
{
    static volatile LONG said;
    struct stat st;
    if (fstat(fd, &st) != 0 || to <= (long long)st.st_size
        || (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY
        || InterlockedIncrement(&said) > 16)
        return;
    XR_ERROR("  [FD] %s past the end: fd %d %s pos %lld -> %lld, size %lld, from=0x%08X\n",
             what, fd, w32_handle_path(h) ? w32_handle_path(h) : "?",
             (long long)lseek(fd, 0, SEEK_CUR), to, (long long)st.st_size,
             g_xbox_kernel_caller);
}

static NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    overwrite_settle(fd);

    /* BO-221: the descriptor still names the file this handle opened (one
     * fstat; a mismatch is logged once per handle, with a backtrace). */
    w32_handle_check(FileHandle, "read");
    /* An explicit offset reads there without touching the position, and
     * only a read that delivered moves it, to the end of what it read: on
     * a synchronous file object NT sets CurrentByteOffset when the request
     * succeeds, and a read at or past the end (STATUS_END_OF_FILE) leaves it
     * where it was. lseek-then-read left the position at the offset asked
     * for, so one read at a garbage offset put the handle there for good and
     * every later sequential read hit the end: the bank loader's loop on
     * sound\Ident2.awd at 0x282844A6 (BO-221). */
    ssize_t n;
    ULONGLONG part_bytes = xbox_PartitionHandleBytes(FileHandle);
    off_t start = 0;
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        off_t at = (off_t)ByteOffset->QuadPart;
        start = at;
        if (!part_bytes)
            file_note_past_end(FileHandle, fd, "read", (long long)at);
        n = pread(fd, Buffer, Length, at);
        if (n > 0)
            lseek(fd, at + n, SEEK_SET);
    } else {
        if (part_bytes)
            start = lseek(fd, 0, SEEK_CUR);
        n = read(fd, Buffer, Length);
    }
    /* A partition image holds only what has been written to it, so the rest
     * of the partition reads as zeros, as an untouched disk does. */
    if (part_bytes && n >= 0 && start >= 0) {
        ULONG fill = part_zero_fill(part_bytes, (ULONGLONG)start, (ULONG)n,
                                    Length, Buffer);
        if (fill) {
            n += fill;
            lseek(fd, start + n, SEEK_SET);
        }
    }
    if (n == 0 && Length > 0) {
        struct stat est;
        off_t pos = lseek(fd, 0, SEEK_CUR);
        int ok = w32_handle_check(FileHandle, "read at EOF");
        if (w32_fd_trace_on() || !ok)
            fprintf(stderr, "  [FD] EOF read: fd %d %s pos %lld size %lld\n", fd,
                    w32_handle_path(FileHandle) ? w32_handle_path(FileHandle) : "?",
                    (long long)pos, fstat(fd, &est) == 0 ? (long long)est.st_size : -1LL);
    }
    if (n < 0) {
        NTSTATUS st = io_errno_status(errno);
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = st;
        IoStatusBlock->Information = 0;
        return st;
    }

    IoStatusBlock->Information = (ULONG_PTR)n;
    if (n == 0 && Length > 0) {
        IoStatusBlock->Status = STATUS_END_OF_FILE;
        return STATUS_END_OF_FILE;
    }
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

static NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    overwrite_settle(fd);
    /* As in NtReadFile: an explicit offset writes there, and only a write
     * that went through moves the position (BO-221). FILE_WRITE_TO_END_OF_FILE
     * and FILE_USE_FILE_POINTER_POSITION are negative and take the plain
     * write at the position. */
    int own = ByteOffset && ByteOffset->QuadPart >= 0;
    off_t at = own ? (off_t)ByteOffset->QuadPart : 0;
    ULONG done = 0;
    /* A disk that fills part way gives a short count first and ENOSPC only
     * for the rest: the request failed then (NT writes all of it or fails),
     * and a title that looks only at the result must hear so. */
    do {
        const char *from = (const char *)Buffer + done;
        ssize_t n = own ? pwrite(fd, from, Length - done, at + (off_t)done)
                        : write(fd, from, Length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || (n == 0 && Length)) {
            int e = n < 0 ? errno : ENOSPC;
            NTSTATUS st = io_errno_status(e);
            XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d after %u of %u",
                       FileHandle, e, done, Length);
            if (done && !own)
                lseek(fd, -(off_t)done, SEEK_CUR);
            xbox_saveguard_failed(FileHandle, own ? (long long)at : -1, Length, (unsigned)e, 0);
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
            return st;
        }
        done += (ULONG)n;
    } while (done < Length);
    if (own && done)
        lseek(fd, at + (off_t)done, SEEK_SET);

    xbox_saveguard_wrote(FileHandle, done, own ? (long long)at : -1);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = done;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

static void dir_context_release(HANDLE FileHandle);

static NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        overwrite_settle(w32_handle_fd(Handle));
        dir_context_release(Handle);
        xbox_saveguard_close(Handle);
        cache_vol_take(Handle, 1);
        part_handle_drop(Handle);
        media_drop(Handle);
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    if (media_open(ObjectAttributes, get_xbox_path(ObjectAttributes)))
        return media_refuse("NtDeleteFile", get_xbox_path(ObjectAttributes));
    if (!posix_obj_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %s", host_path);
    xbox_saveguard_deleting(host_path);
    if (unlink(host_path) == 0) {
        xbox_saveguard_name_deleted(host_path);
        return STATUS_SUCCESS;
    }
    if (errno == ENOENT)
        return xbox_saveguard_name_deleted(host_path) ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
    if (errno != EISDIR && errno != EPERM)
        return errno_to_status(errno);
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    /* Why it failed, not "no such name" for everything: a directory with
     * something in it says so (MisterAlex95/Xrecomp f6775f90, MIT). */
    if (errno == ENOTEMPTY || errno == EEXIST) return STATUS_DIRECTORY_NOT_EMPTY;
    return errno == ENOENT ? STATUS_OBJECT_NAME_NOT_FOUND : errno_to_status(errno);
}

static NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    struct stat st;
    if (FileInformationClass != XboxFilePositionInformation) {
        /* Not for a position query: XAPI SetEndOfFile makes one before it
         * sets the end of file, and a pending overwrite must survive it. */
        overwrite_settle(fd);
        if (fstat(fd, &st) != 0)
            return STATUS_UNSUCCESSFUL;
    }

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            info->EndOfFile.QuadPart = st.st_size;
            /* A partition image: the partition's size, not what is written. */
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->NumberOfLinks = (ULONG)st.st_nlink;
            info->DeletePending = FALSE;
            info->Directory = S_ISDIR(st.st_mode) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            off_t pos = lseek(fd, 0, SEEK_CUR);
            if (pos < 0) return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset.QuadPart = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileInternalInformation:
            /* FILE_INTERNAL_INFORMATION: the file's index. XAPI's
             * GetFileInformationByHandle asks for it (its nFileIndex), and
             * fails as a whole when it is refused. */
            if (Length < 8)
                return STATUS_INFO_LENGTH_MISMATCH;
            ((PLARGE_INTEGER)FileInformation)->QuadPart = (LONGLONG)st.st_ino;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 8;
            return STATUS_SUCCESS;
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = st.st_size;
            if (xbox_PartitionHandleBytes(FileHandle) > (ULONGLONG)info->EndOfFile.QuadPart)
                info->EndOfFile.QuadPart = (LONGLONG)xbox_PartitionHandleBytes(FileHandle);
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

static NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            /* BO-221: a read-only file put past its end (a few lines,
             * whatever the diagnostic setting). */
            w32_handle_check(FileHandle, "seek");
            file_note_past_end(FileHandle, fd, "seek", (long long)info->CurrentByteOffset.QuadPart);
            if (lseek(fd, (off_t)info->CurrentByteOffset.QuadPart, SEEK_SET) < 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            /* A pending overwrite ends here: ftruncate to the new size keeps
             * the old bytes below it (see s_overwrite_pending). */
            /* Needs write access, as on the Xbox (see handle_may_write in
             * the Win32 backend). */
            if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_take(fd);
            if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0) {
                int e = errno;
                struct stat st;
                if (fstat(fd, &st) == 0)
                    xbox_saveguard_failed(FileHandle, st.st_size,
                                          info->EndOfFile.QuadPart - st.st_size, (unsigned)e, 1);
                return io_errno_status(e);
            }
            xbox_saveguard_resized(FileHandle, info->EndOfFile.QuadPart);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            /* Reserve space before writing. The Win32 backend has handled this
             * since Halo's save path needed it; POSIX fell through to
             * STATUS_NOT_IMPLEMENTED. Titles call it on
             * a z:\ .tmp file as they copy textures into the
             * utility-drive cache. (That
             * failure was not what stopped it there -- the D3DX JPEG loader's
             * setjmp was, see translator._func_has_offset_frame -- but the
             * call should succeed as it does on Win32.)
             *
             * NT semantics: an allocation below the end of file truncates to
             * it; one above only reserves space and leaves the size alone.
             * POSIX has no portable reservation, and the caller only needs the
             * write that follows to succeed, so growing is a no-op. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            struct stat st;
            if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_settle(fd);
            if (fstat(fd, &st) == 0 && (off_t)info->EndOfFile.QuadPart < st.st_size) {
                if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                    return STATUS_UNSUCCESSFUL;
                xbox_saveguard_resized(FileHandle, info->EndOfFile.QuadPart);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            if (info->DeleteFile && media_handle(FileHandle)) {
                IoStatusBlock->Status = media_refuse("delete mark", NULL);
                return STATUS_ACCESS_DENIED;
            }
            /* NT: the file is marked, its name stays until the last handle
             * closes, and DeleteFile=FALSE takes the mark back. An unlink
             * here took the name at once: Halo 2 marks its cache maps, then
             * probes them by name, and rebuilt its cache at every boot
             * (Tiptup300/xboxrecomp-halo-2 40218a1c18, MIT). */
            /* A directory with something in it refuses the mark, as the
             * FAT/FATX file systems check at the set (fastfat
             * FatSetDispositionInfo): XAPI's RemoveDirectory then fails with
             * ERROR_DIR_NOT_EMPTY. An empty one is removed at the last
             * close (w32 obj_release; it used to unlink() it, which a
             * directory refuses, so XDeleteSaveGame left the save's folder
             * behind: MisterAlex95/Xrecomp f6775f90, Duron27 d38fbe58; MIT). */
            if (info->DeleteFile && !posix_dir_empty(FileHandle)) {
                IoStatusBlock->Status = STATUS_DIRECTORY_NOT_EMPTY;
                return STATUS_DIRECTORY_NOT_EMPTY;
            }
            w32_handle_set_delete(FileHandle, info->DeleteFile ? 1 : 0);
            if (info->DeleteFile)
                xbox_saveguard_deleted(FileHandle);
            else
                xbox_saveguard_undeleted(FileHandle);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation:
            /* Setting file times is non-essential for the game; accept it. */
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

/* Rename an open file (NtSetInformationFile, FileRenameInformation).
 *
 * A title may build each utility-drive texture cache as z:\...\name.tmp,
 * rename it to its final name (a game archive file, name.dat here), and
 * later open that. With this class unimplemented the rename failed, so
 * every open of the final name failed with
 * STATUS_OBJECT_NAME_NOT_FOUND and the title rebuilt the cache instead.
 *
 * The new name is resolved the way NT does:
 *   RootDirectory set    relative to that directory handle
 *   bare name, no root   within the file's own directory
 *   anything else        a full Xbox path, through the path table
 * POSIX rename() replaces an existing target, so ReplaceIfExists = FALSE is
 * checked first. The handle keeps working (the fd follows the inode), and its
 * recorded path is updated so a later delete-on-close removes the new name. */
NTSTATUS __stdcall xbox_RenameFileByHandle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists)
{
    char dst[MAX_PATH];
    const char *src = w32_handle_path(FileHandle);
    const char *name = get_xbox_path(NewName);
    struct stat st, own;

    if (!src)
        return STATUS_INVALID_HANDLE;
    if (!name || !*name)
        return STATUS_INVALID_PARAMETER;
    if (xbox_path_has_dot_dot(name))
        return STATUS_OBJECT_NAME_INVALID;
    if (media_rename_target(FileHandle, NewName))
        return media_refuse("rename", name);

    if (NewName->RootDirectory
            || (!strchr(name, '\\') && !strchr(name, ':'))) {
        const char *base = NewName->RootDirectory
                         ? w32_handle_path(NewName->RootDirectory) : src;
        const char *slash;
        size_t dir;
        char *p;

        if (!base)
            return STATUS_INVALID_HANDLE;
        if (NewName->RootDirectory) {
            dir = strlen(base);
        } else {
            slash = strrchr(base, '/');
            dir = slash ? (size_t)(slash - base) : 0;
        }
        if (dir + 1 + strlen(name) >= sizeof dst)
            return STATUS_OBJECT_NAME_INVALID;
        memcpy(dst, base, dir);
        dst[dir] = '/';
        strcpy(dst + dir + 1, name[0] == '\\' ? name + 1 : name);
        for (p = dst + dir + 1; *p; p++)
            if (*p == '\\') *p = '/';
        /* A file already there under another case is the one meant. */
        xbox_path_fold_case(dst, dir);
    } else if (!xbox_translate_path(name, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    if (strcmp(src, dst) == 0) {
        /* The one there is this file: the new name may differ in case. */
        const char *leaf = strrchr(name, '\\');
        char *to = strrchr(dst, '/');
        leaf = leaf ? leaf + 1 : name;
        if (to && strcasecmp(to + 1, leaf) == 0)
            memcpy(to + 1, leaf, strlen(leaf));
    }

    xbox_saveguard_renaming(dst);
    if (strcmp(src, dst) != 0) {
        /* Itself, on a host that ignores case, is no collision. */
        if (!ReplaceIfExists && stat(dst, &st) == 0
                && !(stat(src, &own) == 0 && own.st_dev == st.st_dev && own.st_ino == st.st_ino))
            return STATUS_OBJECT_NAME_COLLISION;
        if (rename(src, dst) != 0) {
            int e = errno;
            fprintf(stderr, "  [FILE] rename %s -> %s FAILED (%s)\n",
                    src, dst, strerror(e));
            fflush(stderr);
            return errno_to_status(e);
        }
        xbox_saveguard_renamed(FileHandle, dst);
    }
    fprintf(stderr, "  [FILE] rename %s -> %s\n", src, dst);
    fflush(stderr);
    w32_handle_set_path(FileHandle, dst);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsVolumeInformation: {
            /* FILE_FS_VOLUME_INFORMATION: creation time (8), serial (4),
             * label length (4), SupportsObjects (1), label. XAPI's
             * GetFileInformationByHandle asks for it first (its
             * dwVolumeSerialNumber) and fails as a whole when it is refused:
             * Double-S.T.E.A.L 2's XFONT_OpenBitmapFont did, and the title
             * put up its disc error screen. No label. */
            struct stat vst;
            uint8_t *b = (uint8_t *)FsInformation;
            uint32_t serial = 0x44533200u;
            int fd = w32_handle_fd(FileHandle);
            if (Length < 0x11)
                return STATUS_INFO_LENGTH_MISMATCH;
            if (fd >= 0 && fstat(fd, &vst) == 0)
                serial = (uint32_t)vst.st_dev;
            memset(b, 0, Length < 0x18 ? Length : 0x18);
            memcpy(b + 8, &serial, 4);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 0x11;
            return STATUS_SUCCESS;
        }
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            struct statvfs vfs;
            int fd = w32_handle_fd(FileHandle);
            if (Length < sizeof(XBOX_FILE_FS_SIZE_INFORMATION)) {
                IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
                IoStatusBlock->Information = 0;
                return STATUS_INFO_LENGTH_MISMATCH;
            }
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = cache_vol_sectors(cache_vol_take(FileHandle, 0));
            {
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                int ok = fd >= 0 && fstatvfs(fd, &vfs) == 0;
                xbox_fs_size_fill(info, cs, ok,
                                  ok ? (ULONGLONG)vfs.f_blocks * vfs.f_frsize : 0,
                                  ok ? (ULONGLONG)vfs.f_bavail * vfs.f_frsize : 0);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileFsAttributeInformation:
            return fs_attribute_info(FileHandle, FsInformation, Length, IoStatusBlock);
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    int fd = w32_handle_fd(FileHandle);
    struct stat st;
    if (fd >= 0 && fsync(fd) != 0) {
        /* Said once: the guard's own flush at the close would not hear it. */
        int e = errno;
        if (fstat(fd, &st) == 0)
            xbox_saveguard_failed(FileHandle, 0, st.st_size, (unsigned)e, 0);
    }
    xbox_saveguard_flushed(FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    char host_path[MAX_PATH];
    struct stat st;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!posix_obj_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    xbox_saveguard_settle(host_path);
    /* NAME_NOT_FOUND for a missing name, PATH_NOT_FOUND for a missing folder
     * on the way; see the Win32 version. */
    if (stat(host_path, &st) != 0)
        return errno == ENOTDIR || !xbox_host_parent_exists(host_path)
             ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;

    unix_to_filetime(st.st_ctime, 0, &FileInformation->CreationTime);
    unix_to_filetime(st.st_atime, 0, &FileInformation->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &FileInformation->LastWriteTime);
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = st.st_size;
    FileInformation->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    FileInformation->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return STATUS_SUCCESS;
}

/* Directory enumeration state, keyed by the directory's Nt handle.
 *
 * A scan stays with its handle until NtClose, past its end too: after the
 * last entry every call answers NO_MORE_FILES until a restart, and the first
 * call's mask is kept for calls that give none. It used to be dropped at the
 * end, so the next call on the handle started the listing again, and under
 * "*" when that call gave no mask: a title that loops until NO_MORE_FILES
 * with a stale restart flag read the folder twice. The first call of a scan
 * that matches nothing answers NO_SUCH_FILE, not NO_MORE_FILES (XAPI's
 * FindFirstFile then says ERROR_FILE_NOT_FOUND); a restart that matches
 * nothing is NO_MORE_FILES, as fastfat's InitialQuery rule has it. A file
 * handle is refused with INVALID_PARAMETER. rtaranu/xboxrecomp 0c391fea
 * (MIT; Win32 only there, "kernel lab v9"), and Xermu a3178894 (GPL, idea
 * only) for NO_SUCH_FILE [guess: neither names a console test]. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE handle;          /* the slot's owner; NULL when free */
    DIR*   dir;             /* NULL before the first call and after the end */
    int    started;         /* a first call was made */
    char   pattern[64];     /* the scan's mask */
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

/* The handle is being closed: its enumeration ends with it.
 *
 * An enumeration the title stops early (XAPI's save-game search reads the
 * U: root until it has what it wants, then closes the handle) used to stay
 * here, keyed by the handle value, with its DIR still open. The host hands
 * that value out again, so a later NtQueryDirectoryFile on another directory
 * opened under it continued the old root listing, and its own mask was never
 * read: Burnout 3's autosave asked its save folder for "Profile 1", got
 * STATUS_NO_MORE_FILES and showed "Autosave Failed", so the records and
 * totals of that session were never written, or were, depending on which
 * handle values earlier listings happened to leave behind. Sixty-four
 * abandoned listings also filled the table for good. NT ties the scan to the
 * file object, which the close destroys (Cxbx-Reloaded passes it through to
 * the host's NtQueryDirectoryFile on the handle for the same reason). */
static void dir_context_release(HANDLE FileHandle)
{
    if (!s_dir_cs_init)
        return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].handle == FileHandle) {
            if (s_dir_contexts[i].dir)
                closedir(s_dir_contexts[i].dir);
            s_dir_contexts[i].dir = NULL;
            s_dir_contexts[i].handle = NULL;
            s_dir_contexts[i].started = 0;
        }
    }
    LeaveCriticalSection(&s_dir_cs);
}

/* The DOS readings of a mask that fnmatch lacks, for a name with no dot:
 * "x.*" matches it as "x" does, as FindFirstFileW (the Windows path) reads
 * it: "~*.*" finds "~save". 50 Cent: Bulletproof listed its saves as damaged
 * without it (hk21x's XboxXBERecomp 60fc186, MIT). And "x." matches it as
 * "x" does: Trivial Pursuit: Unhinged finds its language folders with
 * d:\Data\*. (xbemu d31e1bca, GPL, idea only); fnmatch matched only names
 * that end in a dot. */
static int dir_mask_dos_match(const char *pattern, const char *name)
{
    size_t pl = strlen(pattern), cut;
    char stem[64];

    if (strchr(name, '.'))
        return 0;
    if (pl >= 2 && !strcmp(pattern + pl - 2, ".*"))
        cut = 2;
    else if (pl >= 2 && pattern[pl - 1] == '.')
        cut = 1;
    else
        return 0;
    if (pl - cut >= sizeof stem)
        return 0;
    memcpy(stem, pattern, pl - cut);
    stem[pl - cut] = 0;
    return fnmatch(stem, name, FNM_CASEFOLD) == 0;
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    (void)Event; (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }
    /* Too small for the fixed part: refused before an entry is consumed. */
    if (Length < XBOX_DIRINFO_HEADER) {
        IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    if (!FileHandle || FileHandle == INVALID_HANDLE_VALUE) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;    /* a NULL owner marks a free slot */
    }

    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);

    /* Locate or create the per-handle enumeration context. */
    DIR_CONTEXT* ctx = NULL;
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].handle == FileHandle) { ctx = &s_dir_contexts[i]; break; }
    if (!ctx) {
        /* Only a directory lists. */
        struct stat hst;
        int hfd = w32_handle_fd(FileHandle);
        if (hfd >= 0 && fstat(hfd, &hst) == 0 && !S_ISDIR(hst.st_mode)) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
            return STATUS_INVALID_PARAMETER;
        }
        /* A free slot, else one whose scan has ended (its handle then
         * starts afresh, which is all a full table can offer). */
        for (int pass = 0; pass < 2 && !ctx; pass++)
            for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
                DIR_CONTEXT *c = &s_dir_contexts[i];
                if (pass == 0 ? c->handle == NULL : c->dir == NULL) {
                    ctx = c;
                    break;
                }
            }
        if (!ctx) { LeaveCriticalSection(&s_dir_cs); return STATUS_INSUFFICIENT_RESOURCES; }
        if (ctx->dir) closedir(ctx->dir);
        ctx->handle = FileHandle;
        ctx->dir = NULL;
        ctx->started = 0;
    }

    int first = !ctx->started;
    if (first || RestartScan) {
        if (ctx->dir) { closedir(ctx->dir); ctx->dir = NULL; }
        /* A restart may name a new mask; without one it keeps the old. An
         * empty mask lists everything, as "*" does. */
        if (FileName && FileName->Buffer && FileName->Length > 0) {
            if (dirinfo_mask_is_all(FileName)) {
                strcpy(ctx->pattern, "*");
            } else {
                USHORT n = FileName->Length;
                if (n >= sizeof(ctx->pattern)) n = sizeof(ctx->pattern) - 1;
                memcpy(ctx->pattern, FileName->Buffer, n);
                ctx->pattern[n] = '\0';
            }
        } else if (first) {
            strcpy(ctx->pattern, "*");
        }
        ctx->started = 1;
        const char* dpath = w32_handle_path(FileHandle);
        if (!dpath) { LeaveCriticalSection(&s_dir_cs); return STATUS_UNSUCCESSFUL; }
        xbox_saveguard_settle(dpath);
        ctx->dir = opendir(dpath);
        if (ctx->dir)
            w32_fd_note_foreign(dirfd(ctx->dir), "opendir");
        if (!ctx->dir) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    } else if (!ctx->dir) {
        /* Past the end: until a restart. */
        LeaveCriticalSection(&s_dir_cs);
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        return STATUS_NO_MORE_FILES;
    }

    /* Advance to the next entry matching the search pattern. */
    struct dirent* de;
    const char* dpath = w32_handle_path(FileHandle);
    struct stat st;
    for (;;) {
        de = readdir(ctx->dir);
        if (!de) {
            NTSTATUS end = first ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
            closedir(ctx->dir);
            ctx->dir = NULL;
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = end;
            return end;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")
            || xbox_saveguard_hidden_name(de->d_name))
            continue;
        if (fnmatch(ctx->pattern, de->d_name, FNM_CASEFOLD) == 0
            || dir_mask_dos_match(ctx->pattern, de->d_name))
            break;
    }

    /* The name is copied while the lock is held: the dirent lives in the
     * DIR's buffer, which the next caller's readdir or closedir reuses. */
    char name[256];
    char full[MAX_PATH];
    snprintf(name, sizeof(name), "%s", de->d_name);
    snprintf(full, sizeof(full), "%s/%s", dpath ? dpath : ".", name);
    if (stat(full, &st) != 0)
        memset(&st, 0, sizeof(st));
    LeaveCriticalSection(&s_dir_cs);

    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);

    int name_len = (int)strlen(name);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(st.st_ctime, 0, &entry->CreationTime);
    unix_to_filetime(st.st_atime, 0, &entry->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = st.st_size;
    entry->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    entry->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return dirinfo_finish(entry, Length, name, name_len, IoStatusBlock);
}

#endif /* _WIN32 */

/* ======================================================================== */
/* ====  One request at a time on a synchronous file object (BO-221)  ===== */
/* ======================================================================== */
#undef xbox_NtCreateFile
#undef xbox_NtReadFile
#undef xbox_NtWriteFile
#undef xbox_NtClose
#undef xbox_NtQueryInformationFile
#undef xbox_NtSetInformationFile

/*
 * NT serialises the requests on a file object opened for synchronous I/O
 * (FILE_SYNCHRONOUS_IO_ALERT/NONALERT, FO_SYNCHRONOUS_IO): a read, a write,
 * a position query or set waits for the one in progress, so each sees the
 * position the last one left. Here every request is a host call on its own
 * thread, so each takes the handle's lock for the whole of it. Asynchronous
 * handles take no lock: their requests carry their offset and NT does not
 * serialise them either.
 *
 * XAPI SetFilePointer(FILE_CURRENT, d) is two of those requests, a position
 * query and a set to that + d. On the console nothing runs between the two
 * (one CPU, and the title's threads do not preempt each other there), and
 * Burnout 3 counts on it: its main thread asks a stream handle where it is
 * (0x1CECAF) while its file thread seeks and reads the same handle. With
 * the threads running at once the set lands after the file thread's seek
 * and before its read, and that read gets the wrong sector (Fe.awd's header
 * buffer got sector 2, the bank loader looped: the race-start hang), or a
 * position the stream never meant. So a set that follows the same thread's
 * query of the same handle, with the position moved by another thread in
 * between, moves by what the caller added to the answer: the order in which
 * the query and set ran together, before the other thread's requests.
 */
typedef struct {
    HANDLE           h;
    int              ready;
    unsigned         gen;          /* bumped at each change of the position */
    CRITICAL_SECTION cs;
} file_sync_t;

#define FILE_SYNC_MAX 1024
static file_sync_t s_fsync[FILE_SYNC_MAX];
static volatile LONG s_fsync_spin;

static RECOMP_TLS HANDLE    t_q_handle;   /* this thread's last position query */
static RECOMP_TLS long long t_q_pos;
static RECOMP_TLS unsigned  t_q_gen;

static void fsync_spin_lock(void)
{
    while (InterlockedCompareExchange(&s_fsync_spin, 1, 0) != 0) { }
}
static void fsync_spin_unlock(void) { InterlockedExchange(&s_fsync_spin, 0); }

static unsigned fsync_hash(HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    return (unsigned)((v >> 4) ^ (v >> 14)) % FILE_SYNC_MAX;
}

static void fsync_add(HANDLE h)
{
    unsigned i, k = fsync_hash(h);
    fsync_spin_lock();
    for (i = 0; i < FILE_SYNC_MAX; i++, k = (k + 1) % FILE_SYNC_MAX)
        if (!s_fsync[k].h) {
            if (!s_fsync[k].ready) { InitializeCriticalSection(&s_fsync[k].cs); s_fsync[k].ready = 1; }
            s_fsync[k].gen = 0;
            s_fsync[k].h = h;
            break;
        }
    fsync_spin_unlock();
}

/* The handle's entry, locked; NULL for a handle that takes no lock. */
static file_sync_t *fsync_enter(HANDLE h)
{
    file_sync_t *e = NULL;
    unsigned i, k;
    if (!h || h == INVALID_HANDLE_VALUE)
        return NULL;
    k = fsync_hash(h);
    fsync_spin_lock();
    for (i = 0; i < FILE_SYNC_MAX; i++, k = (k + 1) % FILE_SYNC_MAX)
        if (s_fsync[k].h == h) { e = &s_fsync[k]; break; }
    fsync_spin_unlock();
    if (!e)
        return NULL;
    EnterCriticalSection(&e->cs);
    if (e->h != h) {                 /* closed while this one waited */
        LeaveCriticalSection(&e->cs);
        return NULL;
    }
    return e;
}

static void fsync_leave(file_sync_t *e)
{
    if (e) LeaveCriticalSection(&e->cs);
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    NTSTATUS st = be_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                                  AllocationSize, FileAttributes, ShareAccess,
                                  CreateDisposition, CreateOptions);
    /* FILE_SYNCHRONOUS_IO_ALERT 0x10, FILE_SYNCHRONOUS_IO_NONALERT 0x20 */
    if (NT_SUCCESS(st) && FileHandle && *FileHandle && (CreateOptions & 0x30u)
        && !(CreateOptions & XBOX_FILE_DIRECTORY_FILE))
        fsync_add(*FileHandle);
    return st;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    file_sync_t *e = fsync_enter(FileHandle);
    NTSTATUS st = be_NtReadFile(FileHandle, Event, ApcRoutine, ApcContext,
                                IoStatusBlock, Buffer, Length, ByteOffset);
    /* RECOMP_READ_PAD_EOF=1: a read that starts inside the file and runs
     * past its end comes back full length, zeros past the end. MechAssault
     * 2 streams its archives in 16 KB blocks from 2 KB boundaries and
     * treats any short read as "the disc is dirty"; Mission 5's cache file
     * ends 4 KB into its last block. The console evidently hands over the
     * whole block and the bytes past the end are never used. Only for
     * sector-style reads (an explicit offset, offset and length whole
     * 512-byte sectors): a short read at the end of a file is what a
     * title's small sequential reads expect. From LegendaryXP's
     * MechAssault2-recomp (MIT). */
    {
        static int pad = -1;
        if (pad < 0) {
            const char *pe = getenv("RECOMP_READ_PAD_EOF");
            pad = pe && *pe && *pe != '0';
        }
        if (pad && NT_SUCCESS(st) && IoStatusBlock && ByteOffset && Buffer
                && IoStatusBlock->Information > 0
                && IoStatusBlock->Information < Length
                && !(ByteOffset->LowPart & 511) && !(Length & 511)) {
            memset((uint8_t *)Buffer + IoStatusBlock->Information, 0,
                   Length - IoStatusBlock->Information);
            IoStatusBlock->Information = Length;
        }
    }
    if (e && NT_SUCCESS(st) && IoStatusBlock && IoStatusBlock->Information)
        e->gen++;
    fsync_leave(e);
    t_q_handle = NULL;
    return st;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    file_sync_t *e = fsync_enter(FileHandle);
    NTSTATUS st = be_NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext,
                                 IoStatusBlock, Buffer, Length, ByteOffset);
    if (e && NT_SUCCESS(st) && IoStatusBlock && IoStatusBlock->Information)
        e->gen++;
    fsync_leave(e);
    t_q_handle = NULL;
    return st;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    /* The fixed-size classes need room for the whole record: the backends
     * write it whole, and Length was not looked at, so a short guest buffer
     * (IoQueryFileInformation's or NtQueryInformationFile's) was written
     * past. NT answers STATUS_INFO_LENGTH_MISMATCH and writes nothing. */
    {
        ULONG need = 0;
        switch (FileInformationClass) {
        case XboxFileBasicInformation:       need = sizeof(XBOX_FILE_BASIC_INFORMATION); break;
        case XboxFileStandardInformation:    need = sizeof(XBOX_FILE_STANDARD_INFORMATION); break;
        case XboxFileInternalInformation:    need = 8; break;
        case XboxFilePositionInformation:    need = sizeof(XBOX_FILE_POSITION_INFORMATION); break;
        case XboxFileNetworkOpenInformation: need = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION); break;
        default: break;
        }
        if (Length < need) {
            if (IoStatusBlock) {
                IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
                IoStatusBlock->Information = 0;
            }
            return STATUS_INFO_LENGTH_MISMATCH;
        }
    }
    file_sync_t *e = fsync_enter(FileHandle);
    NTSTATUS st = be_NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation,
                                            Length, FileInformationClass);
    t_q_handle = NULL;
    if (e && NT_SUCCESS(st) && FileInformationClass == XboxFilePositionInformation) {
        t_q_handle = FileHandle;
        t_q_pos = (long long)((PXBOX_FILE_POSITION_INFORMATION)FileInformation)->CurrentByteOffset.QuadPart;
        t_q_gen = e->gen;
    }
    fsync_leave(e);
    return st;
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    file_sync_t *e = fsync_enter(FileHandle);
    NTSTATUS st;
    if (e && FileInformationClass == XboxFilePositionInformation && FileInformation
        && t_q_handle == FileHandle && t_q_gen != e->gen) {
        /* A query-then-set split by another thread's requests (above): move
         * by the caller's distance from where the position is now. */
        PXBOX_FILE_POSITION_INFORMATION want = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
        XBOX_FILE_POSITION_INFORMATION now, rel;
        XBOX_IO_STATUS_BLOCK qios;
        static volatile LONG said;
        st = be_NtQueryInformationFile(FileHandle, &qios, &now, sizeof now, XboxFilePositionInformation);
        if (NT_SUCCESS(st)) {
            long long d = (long long)want->CurrentByteOffset.QuadPart - t_q_pos;
            rel.CurrentByteOffset.QuadPart = now.CurrentByteOffset.QuadPart + d;
            if (XR_DIAG_ON() && InterlockedIncrement(&said) <= 16)
                XR_ERROR("  [FD] position set after a query, split by another thread: "
                         "asked %lld (queried %lld), now %lld -> %lld, from=0x%08X\n",
                         (long long)want->CurrentByteOffset.QuadPart, t_q_pos,
                         (long long)now.CurrentByteOffset.QuadPart,
                         (long long)rel.CurrentByteOffset.QuadPart, g_xbox_kernel_caller);
            st = be_NtSetInformationFile(FileHandle, IoStatusBlock, &rel, sizeof rel,
                                         FileInformationClass);
        } else {
            st = be_NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length,
                                         FileInformationClass);
        }
    } else {
        st = be_NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length,
                                     FileInformationClass);
    }
    if (e && NT_SUCCESS(st) && FileInformationClass == XboxFilePositionInformation)
        e->gen++;
    fsync_leave(e);
    t_q_handle = NULL;
    return st;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    /* Wait for a request in progress on the handle; then it takes no lock. */
    file_sync_t *e = fsync_enter(Handle);
    if (e) {
        fsync_spin_lock();
        e->h = NULL;
        fsync_spin_unlock();
        LeaveCriticalSection(&e->cs);
    }
    if (t_q_handle == Handle)
        t_q_handle = NULL;
    return be_NtClose(Handle);
}


long long xbox_FileHandleTell(HANDLE FileHandle)
{
#if defined(_WIN32)
    LARGE_INTEGER zero = {0}, at;
    if (!FileHandle || FileHandle == INVALID_HANDLE_VALUE
        || !SetFilePointerEx(FileHandle, zero, &at, FILE_CURRENT))
        return -1;
    return (long long)at.QuadPart;
#else
    int fd = w32_handle_fd(FileHandle);
    return fd < 0 ? -1 : (long long)lseek(fd, 0, SEEK_CUR);
#endif
}

int xbox_FileHandleIsFile(HANDLE FileHandle)
{
    if (!FileHandle || FileHandle == INVALID_HANDLE_VALUE)
        return 0;
#if defined(_WIN32)
    /* Files, directories and the partition images; events, threads and the
     * rest are FILE_TYPE_UNKNOWN. */
    return GetFileType(FileHandle) == FILE_TYPE_DISK;
#else
    return w32_handle_fd(FileHandle) >= 0;
#endif
}

const char *xbox_FileHandlePath(HANDLE FileHandle)
{
#if defined(_WIN32)
    /* The file the handle is open on (\\?\C:\...), for the [READ] lines
     * and a format of a cache partition's image (kernel_bridge.c). */
    static char path[1024];
    DWORD n;
    if (!FileHandle || FileHandle == INVALID_HANDLE_VALUE)
        return NULL;
    n = GetFinalPathNameByHandleA(FileHandle, path, sizeof path, FILE_NAME_NORMALIZED);
    return n && n < sizeof path ? path : NULL;
#else
    return w32_handle_path(FileHandle);
#endif
}


/* ======================================================================== */
/* ====================  Platform-independent  ============================ */
/* ======================================================================== */

NTSTATUS __stdcall xbox_NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG ShareAccess, ULONG OpenOptions)
{
    /* NtOpenFile is NtCreateFile with FILE_OPEN disposition */
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes,
        IoStatusBlock, NULL, 0, ShareAccess, XBOX_FILE_OPEN, OpenOptions);
}

NTSTATUS __stdcall xbox_IoCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG Disposition, ULONG CreateOptions, ULONG Options)
{
    (void)Options;
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
        AllocationSize, FileAttributes, ShareAccess, Disposition, CreateOptions);
}

NTSTATUS __stdcall xbox_NtFsControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG FsControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtFsControlFile(0x%X) - stub", FsControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtDeviceIoControlFile(0x%X) - stub", IoControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtOpenSymbolicLinkObject(
    PHANDLE LinkHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    /*
     * Xbox uses symbolic links for drive-letter mapping (D: -> \Device\CdRom0).
     * Path translation handles this transparently, so return a dummy handle.
     */
    if (LinkHandle)
        *LinkHandle = (HANDLE)(ULONG_PTR)0xDEAD0001;
    XBOX_TRACE(XBOX_LOG_FILE, "NtOpenSymbolicLinkObject(%s) - stub",
        get_xbox_path(ObjectAttributes) ? get_xbox_path(ObjectAttributes) : "?");
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQuerySymbolicLinkObject(
    HANDLE LinkHandle, PXBOX_ANSI_STRING LinkTarget, PULONG ReturnedLength)
{
    (void)LinkHandle;
    const char* target = "\\Device\\CdRom0";
    if (LinkTarget && LinkTarget->Buffer) {
        USHORT len = (USHORT)strlen(target);
        if (len < LinkTarget->MaximumLength) {
            memcpy(LinkTarget->Buffer, target, len + 1);
            LinkTarget->Length = len;
        }
    }
    if (ReturnedLength)
        *ReturnedLength = (ULONG)strlen(target);
    return STATUS_SUCCESS;
}

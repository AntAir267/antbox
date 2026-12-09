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
 * last path component. */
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
    return name[14] == '\0';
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

/* Volume handles opened on a cache partition. The free-space open of a
 * partition is redirected to the directory holding its image (see
 * NtCreateFile), so by the time NtQueryVolumeInformationFile sees the handle
 * nothing about it says which partition it was. NtCreateFile records it here
 * while it still knows, and NtClose forgets it before the handle value can be
 * reused. A full table only means a later query reports 16 KB, which is what
 * every handle got before. */
#define XBOX_CACHE_VOL_MAX 16
static PVOID volatile s_cache_vol[XBOX_CACHE_VOL_MAX];

static void cache_vol_mark(HANDLE h)
{
    int i;
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (InterlockedCompareExchangePointer(&s_cache_vol[i], (PVOID)h, NULL) == NULL)
            return;
}

static int cache_vol_take(HANDLE h, int remove)
{
    int i;
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (s_cache_vol[i] == (PVOID)h) {
            if (remove)
                InterlockedCompareExchangePointer(&s_cache_vol[i], NULL, (PVOID)h);
            return 1;
        }
    return 0;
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
/* What xbox_saveguard_open is told about an open (kernel_saveguard.h): 1
 * when it can change the file's bytes (write access, or an open that
 * empties or replaces it). An open-if without write access only makes an
 * empty file that is not there: in place, as before. */
static int guard_mode(ACCESS_MASK access, ULONG disposition)
{
    if (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL | XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA))
        return 1;
    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:
        case XBOX_FILE_CREATE:
        case XBOX_FILE_OVERWRITE:
        case XBOX_FILE_OVERWRITE_IF: return 1;
        default:                     return 0;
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
        case XBOX_FILE_OVERWRITE:    return TRUNCATE_EXISTING;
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
        /* XDeleteSaveGame opens each child relative to its save directory. */
        DWORD used = GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory,
            win_path, buf_size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!used || used >= buf_size || used + 1 >= buf_size) return FALSE;
        if (win_path[used - 1] != L'\\') win_path[used++] = L'\\';
        int count = MultiByteToWideChar(XBOX_GUEST_CP, 0, xbox_path, -1,
            win_path + used, (int)(buf_size - used));
        return count != 0;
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

    /* A save file opened for writing is a new file beside it (kernel_saveguard.h). */
    guard = xbox_saveguard_open(win_path, MAX_PATH, guard_mode(DesiredAccess, CreateDisposition),
                                (CreateOptions & XBOX_FILE_DIRECTORY_FILE) != 0);

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            CreateDirectoryW(win_path, NULL);
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess), NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (cache_volume && h != INVALID_HANDLE_VALUE)
            cache_vol_mark(h);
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
        if (h == INVALID_HANDLE_VALUE)      /* not deferred, or it vanished */
            h = CreateFileW(win_path, access,
                xbox_share_to_win32(ShareAccess), NULL,
                xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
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
        NTSTATUS st;
        switch (err) {
            case ERROR_FILE_NOT_FOUND: st = STATUS_OBJECT_NAME_NOT_FOUND; break;
            case ERROR_PATH_NOT_FOUND: st = STATUS_OBJECT_PATH_NOT_FOUND; break;
            case ERROR_ACCESS_DENIED:  st = STATUS_ACCESS_DENIED; break;
            case ERROR_ALREADY_EXISTS: st = STATUS_OBJECT_NAME_COLLISION; break;
            case ERROR_TOO_MANY_OPEN_FILES: st = STATUS_TOO_MANY_OPENED_FILES; break;
            default:                   st = STATUS_UNSUCCESSFUL; break;
        }
        if (IoStatusBlock) {
            IoStatusBlock->Status = st;
            IoStatusBlock->Information = 0;
        }
        return st;
    }

    *FileHandle = h;
    xbox_saveguard_opened(guard, h, 1);
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE))
        part_handle_add(h, xbox_partition_image_bytes(xbox_partition_image_number(win_path)));
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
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

    XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, GetLastError());
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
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
        xbox_saveguard_wrote(FileHandle, bytes_written);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = bytes_written;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, GetLastError());
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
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
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    WCHAR win_path[MAX_PATH];
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %S", win_path);
    xbox_saveguard_settle(win_path);
    if (DeleteFileW(win_path))    return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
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
                return err == ERROR_ACCESS_DENIED ? STATUS_ACCESS_DENIED
                                                  : STATUS_UNSUCCESSFUL;
            }
            if (cur.QuadPart <= info->EndOfFile.QuadPart)
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            xbox_saveguard_wrote(FileHandle, 0);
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
            if (!handle_may_write(FileHandle)) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_settle(FileHandle);
            fai.AllocationSize = info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo,
                                            &fai, sizeof(fai))) {
                LARGE_INTEGER cur, zero = {0};
                SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
                SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
                SetEndOfFile(FileHandle);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            FILE_DISPOSITION_INFO fdi;
            fdi.DeleteFile = info->DeleteFile;
            if (!info->DeleteFile)
                xbox_saveguard_undeleted(FileHandle);
            if (info->DeleteFile)
                xbox_saveguard_deleted(FileHandle);
            if (!SetFileInformationByHandle(FileHandle, FileDispositionInfo, &fdi, sizeof(fdi)))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "SetFileDispositionInfo failed: err=%u", GetLastError());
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
            ULONG spc = cache_vol_take(FileHandle, 0)
                      ? xbox_utility_sectors_per_cluster() : XBOX_SECTORS_PER_CLUSTER;
            BOOL ok = GetDiskFreeSpaceExW(NULL, &free_bytes, &total_bytes, &total_free);
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = spc;
            xbox_fs_size_fill(info, (ULONGLONG)XBOX_BYTES_PER_SECTOR * spc, ok != 0,
                              ok ? total_bytes.QuadPart : 0, ok ? free_bytes.QuadPart : 0);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    FlushFileBuffers(FileHandle);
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

    if (!GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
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

#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE file_handle;
    HANDLE find_handle;
    BOOL   first_done;
    WIN32_FIND_DATAW find_data;
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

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
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle && s_dir_contexts[i].find_handle) {
            if (s_dir_contexts[i].find_handle != INVALID_HANDLE_VALUE)
                FindClose(s_dir_contexts[i].find_handle);
            s_dir_contexts[i].find_handle = NULL;
            s_dir_contexts[i].file_handle = NULL;
            s_dir_contexts[i].first_done = FALSE;
        }
    }
    LeaveCriticalSection(&s_dir_cs);
}

static DIR_CONTEXT* find_or_create_dir_context(HANDLE FileHandle, BOOL create)
{
    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle && s_dir_contexts[i].find_handle != NULL) {
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    if (!create) { LeaveCriticalSection(&s_dir_cs); return NULL; }
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].find_handle == NULL) {
            s_dir_contexts[i].file_handle = FileHandle;
            s_dir_contexts[i].first_done = FALSE;
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    LeaveCriticalSection(&s_dir_cs);
    return NULL;
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    DIR_CONTEXT* ctx;
    PXBOX_FILE_DIRECTORY_INFORMATION entry;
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

    ctx = find_or_create_dir_context(FileHandle, TRUE);
    if (!ctx)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (RestartScan || !ctx->first_done) {
        if (ctx->find_handle && ctx->find_handle != INVALID_HANDLE_VALUE) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
        }
        WCHAR search_path[MAX_PATH];
        WCHAR dir_path[MAX_PATH];
        DWORD path_len = GetFinalPathNameByHandleW(FileHandle, dir_path, MAX_PATH,
                                                   FILE_NAME_NORMALIZED);
        if (path_len == 0 || path_len >= MAX_PATH) {
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        WCHAR* clean_path = dir_path;
        if (wcsncmp(clean_path, L"\\\\?\\", 4) == 0)
            clean_path += 4;
        if (FileName && FileName->Buffer && !dirinfo_mask_is_all(FileName)) {
            WCHAR pattern_wide[MAX_PATH];
            MultiByteToWideChar(XBOX_GUEST_CP, 0, FileName->Buffer, FileName->Length,
                                pattern_wide, MAX_PATH);
            pattern_wide[FileName->Length] = L'\0';
            swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, pattern_wide);
        } else {
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        }
        xbox_saveguard_settle(search_path);
        ctx->find_handle = FindFirstFileW(search_path, &ctx->find_data);
        if (ctx->find_handle == INVALID_HANDLE_VALUE) {
            ctx->find_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        ctx->first_done = TRUE;
    } else {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    /* FATX enumeration never exposes the host's dot directories. */
    while (!wcscmp(ctx->find_data.cFileName, L".") ||
           !wcscmp(ctx->find_data.cFileName, L"..") ||
           xbox_saveguard_hidden_name(ctx->find_data.cFileName)) {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);
    char filename_ansi[MAX_PATH];
    int name_len = WideCharToMultiByte(XBOX_GUEST_CP, 0, ctx->find_data.cFileName, -1,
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
    n = GetFinalPathNameByHandleW(FileHandle, src, MAX_PATH,
                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= MAX_PATH)
        return STATUS_INVALID_HANDLE;

    if (!NewName->RootDirectory && !strchr(name, '\\') && !strchr(name, ':')) {
        WCHAR *slash = wcsrchr(src, L'\\');
        size_t dir = slash ? (size_t)(slash - src) + 1 : 0;
        memcpy(dst, src, dir * sizeof(WCHAR));
        if (!MultiByteToWideChar(XBOX_GUEST_CP, 0, name, -1, dst + dir,
                                 (int)(MAX_PATH - dir)))
            return STATUS_OBJECT_NAME_INVALID;
    } else if (!translate_obj_path(NewName, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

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
        if (!ok) {
            DWORD e = GetLastError();
            return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS
                 ? STATUS_OBJECT_NAME_COLLISION
                 : e == ERROR_ACCESS_DENIED ? STATUS_ACCESS_DENIED
                 : STATUS_UNSUCCESSFUL;
        }
    }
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
    if (access & XBOX_FILE_APPEND_DATA)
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
    size_t n, i;

    if (!xbox_path)
        return FALSE;
    if (!ObjectAttributes->RootDirectory || xbox_path[0] == '\\'
            || (xbox_path[0] && xbox_path[1] == ':'))
        return xbox_translate_path(xbox_path, host_path, (DWORD)size);
    base = w32_handle_path(ObjectAttributes->RootDirectory);
    if (!base)
        return FALSE;
    n = strlen(base);
    if (n + 1 + strlen(xbox_path) >= size)
        return FALSE;
    memcpy(host_path, base, n);
    if (n && host_path[n - 1] != '/')
        host_path[n++] = '/';
    for (i = 0; xbox_path[i]; i++)
        host_path[n++] = xbox_path[i] == '\\' ? '/' : xbox_path[i];
    host_path[n] = 0;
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
    /* A save file opened for writing is a new file beside it (kernel_saveguard.h). */
    void *guard = xbox_saveguard_open(host_path, MAX_PATH, guard_mode(DesiredAccess, CreateDisposition),
                                      (CreateOptions & XBOX_FILE_DIRECTORY_FILE) != 0);
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            mkdir(host_path, 0755);   /* EEXIST is fine */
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
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE))
        part_handle_add(*FileHandle, xbox_partition_image_bytes(xbox_partition_image_number(host_path)));
    if (cache_volume && *FileHandle && *FileHandle != INVALID_HANDLE_VALUE)
        cache_vol_mark(*FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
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
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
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
    ssize_t n;
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        off_t at = (off_t)ByteOffset->QuadPart;
        n = pwrite(fd, Buffer, Length, at);
        if (n > 0)
            lseek(fd, at + n, SEEK_SET);
    } else {
        n = write(fd, Buffer, Length);
    }
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    xbox_saveguard_wrote(FileHandle, (unsigned)n);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)n;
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
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    if (!posix_obj_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %s", host_path);
    xbox_saveguard_settle(host_path);
    if (unlink(host_path) == 0) return STATUS_SUCCESS;
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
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
            if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            xbox_saveguard_wrote(FileHandle, 0);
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
            if (fstat(fd, &st) == 0 && (off_t)info->EndOfFile.QuadPart < st.st_size
                    && ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            /* NT: the file is marked, its name stays until the last handle
             * closes, and DeleteFile=FALSE takes the mark back. An unlink
             * here took the name at once: Halo 2 marks its cache maps, then
             * probes them by name, and rebuilt its cache at every boot
             * (Tiptup300/xboxrecomp-halo-2 40218a1c18, MIT). */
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
    struct stat st;

    if (!src)
        return STATUS_INVALID_HANDLE;
    if (!name || !*name)
        return STATUS_INVALID_PARAMETER;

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
    } else if (!xbox_translate_path(name, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (strcmp(src, dst) != 0) {
        if (!ReplaceIfExists && stat(dst, &st) == 0)
            return STATUS_OBJECT_NAME_COLLISION;
        if (rename(src, dst) != 0) {
            int e = errno;
            fprintf(stderr, "  [FILE] rename %s -> %s FAILED (%s)\n",
                    src, dst, strerror(e));
            fflush(stderr);
            return errno_to_status(e);
        }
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
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = cache_vol_take(FileHandle, 0)
                ? xbox_utility_sectors_per_cluster() : XBOX_SECTORS_PER_CLUSTER;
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
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    int fd = w32_handle_fd(FileHandle);
    if (fd >= 0) fsync(fd);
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
    if (stat(host_path, &st) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    unix_to_filetime(st.st_ctime, 0, &FileInformation->CreationTime);
    unix_to_filetime(st.st_atime, 0, &FileInformation->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &FileInformation->LastWriteTime);
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = st.st_size;
    FileInformation->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    FileInformation->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return STATUS_SUCCESS;
}

/* Directory enumeration state, keyed by the directory's Nt handle. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE handle;
    DIR*   dir;
    char   pattern[64];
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
        }
    }
    LeaveCriticalSection(&s_dir_cs);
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

    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);

    /* Locate or create the per-handle enumeration context. */
    DIR_CONTEXT* ctx = NULL;
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].handle == FileHandle) { ctx = &s_dir_contexts[i]; break; }
    if (!ctx) {
        for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
            if (s_dir_contexts[i].handle == NULL) { ctx = &s_dir_contexts[i]; break; }
        if (!ctx) { LeaveCriticalSection(&s_dir_cs); return STATUS_INSUFFICIENT_RESOURCES; }
        ctx->handle = FileHandle;
        ctx->dir = NULL;
    }

    if (RestartScan || ctx->dir == NULL) {
        if (ctx->dir) { closedir(ctx->dir); ctx->dir = NULL; }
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
        if (FileName && FileName->Buffer && FileName->Length > 0
            && !dirinfo_mask_is_all(FileName)) {
            USHORT n = FileName->Length;
            if (n >= sizeof(ctx->pattern)) n = sizeof(ctx->pattern) - 1;
            memcpy(ctx->pattern, FileName->Buffer, n);
            ctx->pattern[n] = '\0';
        } else {
            strcpy(ctx->pattern, "*");
        }
    }

    /* Advance to the next entry matching the search pattern. */
    struct dirent* de;
    const char* dpath = w32_handle_path(FileHandle);
    struct stat st;
    for (;;) {
        de = readdir(ctx->dir);
        if (!de) {
            closedir(ctx->dir);
            ctx->dir = NULL;
            ctx->handle = NULL;
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")
            || xbox_saveguard_hidden_name(de->d_name))
            continue;
        if (fnmatch(ctx->pattern, de->d_name, FNM_CASEFOLD) == 0)
            break;
        /* A mask ending in ".*" also matches a name with no dot, as
         * FindFirstFileW (the Windows path) reads it: "~*.*" finds "~save".
         * 50 Cent: Bulletproof listed its saves as damaged without it
         * (hk21x's XboxXBERecomp 60fc186, MIT). */
        if (!strchr(de->d_name, '.')) {
            size_t pl = strlen(ctx->pattern);
            if (pl >= 2 && !strcmp(ctx->pattern + pl - 2, ".*") && pl - 2 < 260) {
                char stem[260];
                memcpy(stem, ctx->pattern, pl - 2);
                stem[pl - 2] = 0;
                if (fnmatch(stem, de->d_name, FNM_CASEFOLD) == 0)
                    break;
            }
        }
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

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

#define _GNU_SOURCE   /* FNM_CASEFOLD */
#include "kernel.h"
#include "resot_runtime.h" /* RE-SoT: per-target behaviour. */
#include "resot_file_access.h" /* RE-SoT: save files allow random writes. */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include <stdio.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fnmatch.h>
#endif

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

/* ======================================================================== */
/* Shared by both backends. kernel_bridge.c calls xbox_LastFileError()
 * unconditionally, so defining it only under _WIN32 leaves every POSIX link
 * with an undefined symbol -- invisible until something links an executable,
 * because a static archive never resolves its own references.
 *
 * RE-SoT: the POSIX backend maps errno to the matching Win32 code. */
uint32_t g_xbox_last_file_error;

uint32_t xbox_LastFileError(void)
{
    return g_xbox_last_file_error;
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
        int count = MultiByteToWideChar(CP_ACP, 0, xbox_path, -1,
            win_path + used, (int)(buf_size - used));
        return count != 0;
    }
    return xbox_translate_path(xbox_path, win_path, buf_size);
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    WCHAR win_path[MAX_PATH];
    HANDLE h;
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
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES &&
        !(GetFileAttributesW(win_path) & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR *slash = wcsrchr(win_path, L'\\');
        if (slash && slash != win_path) {
            *slash = 0;
            xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                     "NtCreateFile: directory open of a device image, "
                     "using its containing directory instead");
        }
    }

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            CreateDirectoryW(win_path, NULL);
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess), NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
    } else {
        if (CreateOptions & XBOX_FILE_NO_INTERMEDIATE_BUFFERING)
            flags_and_attrs |= FILE_FLAG_NO_BUFFERING;
        if (FileAttributes & XBOX_FILE_ATTRIBUTE_READONLY)
            flags_and_attrs |= FILE_ATTRIBUTE_READONLY;
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess), NULL,
            xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
    }

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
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
        if (IoStatusBlock) {
            IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;
            IoStatusBlock->Information = 0;
        }
        switch (err) {
            case ERROR_FILE_NOT_FOUND: return STATUS_OBJECT_NAME_NOT_FOUND;
            case ERROR_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
            case ERROR_ACCESS_DENIED:  return STATUS_ACCESS_DENIED;
            case ERROR_ALREADY_EXISTS: return STATUS_OBJECT_NAME_COLLISION;
            default:                   return STATUS_UNSUCCESSFUL;
        }
    }

    *FileHandle = h;
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %S -> handle=%p", win_path, h);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_read = 0;
    BOOL result;
    OVERLAPPED ov;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, &ov);
    } else {
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, NULL);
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

NTSTATUS __stdcall xbox_NtWriteFile(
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

    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, &ov);
    } else {
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, NULL);
    }

    if (result) {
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

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        xbox_dir_context_drop(Handle);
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
    if (DeleteFileW(win_path))    return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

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

NTSTATUS __stdcall xbox_NtSetInformationFile(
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
            SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
            SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
            if (!SetEndOfFile(FileHandle)) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetEndOfFile failed: size=%lld err=%u",
                    (long long)info->EndOfFile.QuadPart, GetLastError());
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
                return STATUS_UNSUCCESSFUL;
            }
            if (cur.QuadPart <= info->EndOfFile.QuadPart)
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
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
    (void)FileHandle; (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            ULARGE_INTEGER free_bytes, total_bytes, total_free;
            if (GetDiskFreeSpaceExW(NULL, &free_bytes, &total_bytes, &total_free)) {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                info->TotalAllocationUnits.QuadPart = total_bytes.QuadPart / cs;
                info->AvailableAllocationUnits.QuadPart = free_bytes.QuadPart / cs;
            } else {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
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
#if RESOT_RUNTIME_RETAIL
    /* RE-SoT: a failed flush must reach the save writer. Returning SUCCESS
     * unconditionally hid invalid-handle and host storage failures, allowing
     * the title to report completion without a successful flush. */
    NTSTATUS status = FlushFileBuffers(FileHandle) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
#else
    /* RE-SoT: xbox-demo keeps the toolkit's unconditional success; the retail
     * save-writer fix above was not checked against the demo XBE. */
    NTSTATUS status = STATUS_SUCCESS;
    FlushFileBuffers(FileHandle);
#endif
    if (IoStatusBlock) {
        IoStatusBlock->Status = status;
        IoStatusBlock->Information = 0;
    }
    return status;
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

/* A closed directory handle takes its enumeration with it. Host handle values
 * are reused, and a search abandoned part-way (a title that stops at the first
 * match) otherwise carried on under the next directory opened at the same
 * value: its first answer was the old search's next entry. */
void xbox_dir_context_drop(HANDLE FileHandle)
{
    if (!s_dir_cs_init)
        return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            if (s_dir_contexts[i].find_handle &&
                s_dir_contexts[i].find_handle != INVALID_HANDLE_VALUE)
                FindClose(s_dir_contexts[i].find_handle);
            s_dir_contexts[i].find_handle = NULL;
            s_dir_contexts[i].file_handle = NULL;
            s_dir_contexts[i].first_done = FALSE;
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
        if (FileName && FileName->Buffer) {
            WCHAR pattern_wide[MAX_PATH];
            MultiByteToWideChar(CP_ACP, 0, FileName->Buffer, FileName->Length,
                                pattern_wide, MAX_PATH);
            pattern_wide[FileName->Length] = L'\0';
            swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, pattern_wide);
        } else {
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        }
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
           !wcscmp(ctx->find_data.cFileName, L"..")) {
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
    int name_len = WideCharToMultiByte(CP_ACP, 0, ctx->find_data.cFileName, -1,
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
    entry->FileNameLength = name_len;
    {
        ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
        if (name_len > 0 && (header_size + name_len) <= Length)
            memcpy(entry->FileName, filename_ansi, name_len);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = header_size + name_len;
    }
    return STATUS_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  POSIX backend  =================================== */
/* ======================================================================== */

/* RE-SoT: Android retail opens profile folders relative to an existing
 * directory handle. Resolving these against game_dir loses that parent. */
static int posix_object_path(PXBOX_OBJECT_ATTRIBUTES oa, char *out, size_t size)
{
    const char *path=get_xbox_path(oa);
    if (!path) return 0;
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    if (oa->RootDirectory && path[0]!='\\' && path[0]!='/' && !strchr(path,':')) {
        const char *parent=w32_handle_path(oa->RootDirectory);
        if (!parent || snprintf(out,size,"%s/%s",parent,path)>=(int)size) return 0;
        for(char *p=out;*p;p++) if(*p=='\\') *p='/';
        return 1;
    }
#endif
    return xbox_translate_path(path,out,(int)size);
}

#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
/* RE-SoT: retain bounded evidence of profile I/O in device release logs.
 * Missing-file probes alone cannot distinguish creation from a saved header
 * appended at EOF; offsets and resulting sizes make the next run reviewable. */
static void resot_trace_save_io(HANDLE handle, const char *operation,
                               PLARGE_INTEGER offset, ULONG requested,
                               ssize_t transferred)
{
    static LONG reads, writes;
    const char *path = w32_handle_path(handle);
    if (!path || !strstr(path, "/UDATA/") ||
        (!strstr(path, ".sav") && !strstr(path, ".cfg"))) return;
    LONG count = InterlockedIncrement(operation[0] == 'W' ? &writes : &reads);
    if (count > 32) return;
    int saved_errno = errno;
    struct stat st;
    int fd = w32_handle_fd(handle);
    long long size = fstat(fd, &st) == 0 ? (long long)st.st_size : -1;
    fprintf(stderr, "  [SAVE %s] %s offset=%lld want=%u got=%lld size=%lld\n",
            operation, path, offset ? (long long)offset->QuadPart : -2LL,
            (unsigned)requested, (long long)transferred, size);
    errno = saved_errno;
}
#endif

#if defined(__SWITCH__)
/* reT2T: the raw partitions the game's start-up looks at (kernel_path.c) are small files; a memory card knows no holes in files, and at their full size they took
 * 5.2 GB of it. The game sees the Xbox's sizes (these), what lies behind a file's end reads as zeros. 0: not one of them. */
long long xbox_PartitionImageSize(HANDLE h)
{
    static const uint32_t sectors[] = { 0, 0x00465400, 0x000FA000, 0x00177000, 0x00177000, 0x00177000 };
    const char *path = w32_handle_path(h), *p = path ? strstr(path, "/.devices/Partition") : NULL;
    if (!p || p[19] < '1' || p[19] > '5' || strcmp(p + 20, ".img")) return 0;
    return (long long)sectors[p[19] - '0'] * 512;
}
static ssize_t partition_image_read(int fd, long long size, void *buf, size_t want, long long at)
{
    struct stat st;
    ssize_t got = 0;
    if (at < 0 && (at = (long long)lseek(fd, 0, SEEK_CUR)) < 0) return -1;
    if (at >= size) return 0;
    if ((long long)want > size - at) want = (size_t)(size - at);
    if (fstat(fd, &st) != 0) return -1;
    if (at < (long long)st.st_size) {
        got = pread(fd, buf, want < (size_t)((long long)st.st_size - at) ? want : (size_t)((long long)st.st_size - at), (off_t)at);
        if (got < 0) return -1;
    }
    memset((char *)buf + got, 0, want - (size_t)got);
    lseek(fd, (off_t)(at + (long long)want), SEEK_SET);
    return (ssize_t)want;
}
/* reT2T: at every save the game first writes a filler file anew (keep_space.ksf, 2.9 MB: filler and saves together always have the same size, so that a full
 * disk cannot spoil the next save), then the save itself (50 KB). On the memory card the filler took 0.7 s with the picture standing still (console, 25 Dec 2026).
 * Its bytes are collected in memory now, and a helper thread writes them a moment after the game has closed the file. Whoever opens that file or lists its folder
 * meanwhile waits, and so does the end of the program. It is written from front to back: should the program be killed in between, the file is only too short,
 * which the game takes as room it has to make again, not as a damaged profile. RESOT_SAVE_BEHIND=0: written at once, as before. */
#include <pthread.h>
typedef struct { char path[MAX_PATH]; unsigned char *buf; size_t size, cap; } FillerJob;
static struct { int fd; size_t pos; FillerJob *job; } s_filler = { -1, 0, NULL };      /* the file the game has open */
static pthread_mutex_t s_filler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_filler_wake = PTHREAD_COND_INITIALIZER;
static FillerJob *s_filler_next;                                                       /* handed to the helper */
static volatile int s_filler_busy, s_filler_hurry;
static long filler_ms(const struct timespec *from)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)((t.tv_sec - from->tv_sec) * 1000 + (t.tv_nsec - from->tv_nsec) / 1000000);
}
void resot_filler_wait(void)
{
    struct timespec t0;
    if (!s_filler_busy) return;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    s_filler_hurry = 1;
    while (s_filler_busy) usleep(1000);
    s_filler_hurry = 0;
    fprintf(stderr, "  [SAVE] waited %ld ms for the filler file\n", filler_ms(&t0));
}
static int filler_path(const char *path)
{
    const size_t n = path ? strlen(path) : 0;
    return n > 15 && !strcasecmp(path + n - 15, "/keep_space.ksf");
}
static void filler_open(int fd, const char *path, ULONG disposition)
{
    static int on = -1;
    struct stat st;
    FillerJob *j;
    if (on < 0) { const char *e = getenv("RESOT_SAVE_BEHIND"); on = !(e && *e == '0'); }
    if (!on || fd < 0 || s_filler.job || disposition == XBOX_FILE_OPEN || !filler_path(path) || fstat(fd, &st) != 0 || st.st_size != 0) return;
    if (!(j = calloc(1, sizeof *j))) return;
    j->cap = 4u << 20;
    if (!(j->buf = malloc(j->cap))) { free(j); return; }
    snprintf(j->path, sizeof j->path, "%s", path);
    s_filler.pos = 0; s_filler.fd = fd; s_filler.job = j;
}
/* 1 = taken; 0 = another file, or no memory left (what was collected is in the file then). at: -1 the end, -2 where the last one ended */
static int filler_write(int fd, const void *data, size_t n, long long at)
{
    FillerJob *j = s_filler.job;
    if (!j || fd != s_filler.fd) return 0;
    if (at == -1) s_filler.pos = j->size;
    else if (at >= 0) s_filler.pos = (size_t)at;
    if (s_filler.pos + n > j->cap) {
        const size_t cap = s_filler.pos + n + (1u << 20);
        unsigned char *b = cap <= (32u << 20) ? realloc(j->buf, cap) : NULL;
        if (!b) {
            s_filler.job = NULL; s_filler.fd = -1;
            lseek(fd, 0, SEEK_SET);
            if (write(fd, j->buf, j->size) < 0) fprintf(stderr, "  [SAVE] filler file: write failed (%d)\n", errno);
            lseek(fd, (off_t)s_filler.pos, SEEK_SET);
            free(j->buf); free(j);
            return 0;
        }
        j->buf = b; j->cap = cap;
    }
    if (s_filler.pos > j->size) memset(j->buf + j->size, 0, s_filler.pos - j->size);
    memcpy(j->buf + s_filler.pos, data, n);
    s_filler.pos += n;
    if (s_filler.pos > j->size) j->size = s_filler.pos;
    return 1;
}
/* RESOT_TEST_SLOWCARD=<ms>: every 64 KB written take that long, as on a memory card (about 15 on a real one); a test for the emulator */
static void slow_card(size_t bytes)
{
    static int ms = -1;
    if (ms < 0) { const char *e = getenv("RESOT_TEST_SLOWCARD"); ms = e ? atoi(e) : 0; }
    if (ms > 0) usleep((useconds_t)((unsigned long long)bytes * (unsigned)ms * 1000ull / 0x10000u));
}
static void filler_store(FillerJob *j)
{
    struct timespec t0;
    size_t done = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int fd = open(j->path, O_WRONLY | O_CREAT, 0644), ok = fd >= 0;
    while (ok && done < j->size) {      /* short pieces: the game's own reads and writes come in between */
        const ssize_t put = write(fd, j->buf + done, j->size - done < 0x10000u ? j->size - done : 0x10000u);
        if (put <= 0) ok = 0; else { done += (size_t)put; slow_card((size_t)put); }
    }
    if (fd >= 0 && close(fd) != 0) ok = 0;
    fprintf(stderr, "  [SAVE] filler file: %zu of %zu bytes written behind the game in %ld ms%s\n", done, j->size, filler_ms(&t0), ok ? "" : ", FAILED");
    free(j->buf); free(j);
}
static void *filler_main(void *arg)
{
    extern void resot_nx_thread_behind(void);
    (void)arg;
    resot_nx_thread_behind();
    for (;;) {
        FillerJob *j;
        pthread_mutex_lock(&s_filler_lock);
        while (!s_filler_next) pthread_cond_wait(&s_filler_wake, &s_filler_lock);
        j = s_filler_next; s_filler_next = NULL;
        pthread_mutex_unlock(&s_filler_lock);
        for (int i = 0; i < 150 && !s_filler_hurry; i++) usleep(10000);      /* the save itself comes first */
        filler_store(j);
        __sync_synchronize();
        s_filler_busy = 0;
    }
    return NULL;
}
/* before the game's handle is closed: its bytes, if it was the filler's; after that they go to the helper */
void *resot_filler_take(HANDLE h)
{
    FillerJob *j = s_filler.job;
    if (!j || w32_handle_fd(h) != s_filler.fd) return NULL;
    s_filler.job = NULL; s_filler.fd = -1;
    return j;
}
void resot_filler_start(void *job)
{
    static int helper;      /* 0 not yet, 1 running, -1 none */
    if (!job) return;
    resot_filler_wait();
    if (!helper) { pthread_t t; helper = pthread_create(&t, NULL, filler_main, NULL) == 0 ? 1 : -1; }
    if (helper < 0) { filler_store(job); return; }
    s_filler_busy = 1;
    pthread_mutex_lock(&s_filler_lock);
    s_filler_next = job;
    pthread_cond_signal(&s_filler_wake);
    pthread_mutex_unlock(&s_filler_lock);
}
/* reT2T: the menus' own texts name the original console ("Please do not turn off your Xbox console."). The player's files stay as they
 * are; in memory the words are swapped for others of the same length (MENU/<language>/..., *.mgb, UTF-16). RESOT_MENU_WORDS=0 = as on the disc. */
static void resot_menu_words(HANDLE h, unsigned char *b, size_t n)
{
    static const char *const word[][2] = {
        { "your Xbox console.",                "the Switch console" },
        { "Your Xbox does not have enough",    "Your Switch has not got enough" },
        { "votre console Xbox.",               "la console Switch. " },
        { "Votre Xbox ne comporte pas assez",  "La Switch ne comporte pas assez " },
        { "Bitte die Xbox nicht ausschalten.", "Bitte die Switch nicht abschalten" },
        { "Ihre Xbox-Konsole",                 "Ihre Switch jetzt" },
        { "la console Xbox.",                  "la Switch adesso" },
        { "la consola Xbox",                   "la Switch ahora" },
    };
    const char *path = w32_handle_path(h), *off;
    size_t len = path ? strlen(path) : 0;
    if (len < 4 || strcasecmp(path + len - 4, ".mgb")) return;
    if ((off = getenv("RESOT_MENU_WORDS")) && *off == '0') return;
    for (size_t w = 0; w < sizeof word / sizeof word[0]; w++) {
        const char *from = word[w][0], *to = word[w][1];
        size_t k, c = strlen(from);
        if (strlen(to) != c) continue;
        for (size_t i = 0; i + 2 * c <= n; i++) {
            if (b[i] != (unsigned char)from[0] || b[i + 1]) continue;
            for (k = 1; k < c && b[i + 2 * k] == (unsigned char)from[k] && !b[i + 2 * k + 1]; k++) ;
            if (k < c) continue;
            for (k = 0; k < c; k++) b[i + 2 * k] = (unsigned char)to[k];
            i += 2 * c - 1;
        }
    }
}
#endif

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
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    /* RE-SoT: full file access includes APPEND_DATA, but also WRITE_DATA.
     * O_APPEND would ignore the save writer's seeks and append its header
     * instead of updating it, leaving profiles unreadable on the next boot. */
    if (resot_append_only((uint32_t)access))
#else
    if (access & XBOX_FILE_APPEND_DATA)
#endif
        extra |= O_APPEND;
    return rw | extra;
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

static NTSTATUS errno_to_status(int e)
{
    switch (e) {
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case ENOMEM:  return STATUS_NO_MEMORY;
        default:      return STATUS_UNSUCCESSFUL;
    }
}

/* RE-SoT: the bridge's "[FILE] -> ... FAILED (win32 err=...)" line read 0 on
 * every POSIX failure, so a title's expected probe (the demo's sound loader
 * tries sound\english\X.SB2 before sound\X.SB2) looked like an unknown error. */
static uint32_t errno_to_win32(int e)
{
    switch (e) {
        case ENOENT:  return 2u;    /* ERROR_FILE_NOT_FOUND */
        case ENOTDIR: return 3u;    /* ERROR_PATH_NOT_FOUND */
        case EACCES:
        case EPERM:   return 5u;    /* ERROR_ACCESS_DENIED */
        case EEXIST:  return 183u;  /* ERROR_ALREADY_EXISTS */
        default:      return 31u;   /* ERROR_GEN_FAILURE */
    }
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    char host_path[MAX_PATH];
    (void)AllocationSize; (void)FileAttributes; (void)ShareAccess;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !posix_object_path(ObjectAttributes, host_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    int fd;
#if defined(__SWITCH__)
    if (s_filler_busy && filler_path(host_path)) resot_filler_wait();
#endif
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
        /* RE-SoT: retail's free-space probe at XBE 0x00337414 (open
         * returns to 0x0033744A) opens Partition1 as a directory. The raw
         * device maps to Partition1.img, so O_DIRECTORY on it is ENOTDIR.
         * Match Windows: use the image's parent for volume queries, while
         * ordinary file opens keep the image for byte reads and IOCTL size.
         * Limit this exception to bare emulated partition devices. */
        static const char prefix[] = "\\Device\\Harddisk0\\Partition";
        size_t prefix_len = sizeof(prefix) - 1;
        if (!_strnicmp(xbox_path, prefix, prefix_len) &&
            xbox_path[prefix_len] >= '0' && xbox_path[prefix_len] <= '5') {
            const char *rest = xbox_path + prefix_len + 1;
            if (*rest == '\\' || *rest == '/') ++rest;
            if (!*rest) {
                char *slash = strrchr(host_path, '/');
                if (slash && slash != host_path) {
                    *slash = 0;
                    fprintf(stderr, "  [FILE] partition volume query -> %s\n", host_path);
                }
            }
        }
#endif
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            mkdir(host_path, 0755);   /* EEXIST is fine */
        fd = open(host_path, O_RDONLY | O_DIRECTORY);
#if defined(__SWITCH__)
        /* RE-SoT (Switch): libnx's file system opens files only; a folder
         * cannot become a descriptor (ENOENT). Its handle keeps the path
         * alone: enumeration opens the path (opendir), queries stat it, and
         * the volume query has its own answer. Retail's free-space probe at
         * XBE 0x00337414 failing here sent the game back to the dashboard. */
        if (fd < 0) {
            struct stat dir_st;
            if (stat(host_path, &dir_st) == 0 && S_ISDIR(dir_st.st_mode)) {
                *FileHandle = w32_open_handle(-1, host_path);
                if (IoStatusBlock) {
                    IoStatusBlock->Status = STATUS_SUCCESS;
                    IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
                }
                return STATUS_SUCCESS;
            }
        }
#endif
    } else {
        fd = open(host_path, posix_open_flags(DesiredAccess, CreateDisposition), 0644);
#if defined(__SWITCH__)
        /* RE-SoT (Switch): Horizon refuses a second open of a file another
         * open can write (retail's third Partition0.img open: errno 5, and the
         * save screen waited forever). Share the descriptor already open. */
        {
            extern void resot_nx_file_opened(const char *path, int fd);
            extern int resot_nx_file_share(const char *path);
            /* RESOT_TEST_SHARE=1: share partition images even where the host
             * allows a second open (Ryujinx), to exercise this path there. */
            static int test_share = -1;
            if (test_share < 0) test_share = getenv("RESOT_TEST_SHARE") != NULL;
            if (fd >= 0 && test_share && strstr(host_path, ".img")) {
                int shared = resot_nx_file_share(host_path);
                if (shared >= 0) {
                    close(fd);
                    fd = shared;
                    fprintf(stderr, "  [FILE] %s already open: sharing its descriptor (test)\n", host_path);
                } else {
                    resot_nx_file_opened(host_path, fd);
                }
            } else if (fd >= 0) {
                resot_nx_file_opened(host_path, fd);
            } else if (errno == EIO || errno == EBUSY || errno == EACCES || errno == EPERM) {
                int saved = errno, shared = resot_nx_file_share(host_path);
                if (shared >= 0) {
                    fd = shared;
                    fprintf(stderr, "  [FILE] %s already open: sharing its descriptor\n", host_path);
                } else {
                    errno = saved;
                }
            }
        }
#endif
    }

    if (fd < 0) {
        int e = errno;
        g_xbox_last_file_error = errno_to_win32(e);
#if (defined(__ANDROID__) || defined(__SWITCH__))
        /* RE-SoT: release-build diagnostics must retain the POSIX cause and
         * the path, on both targets. A missing file is usually a probe the
         * title falls back from: log the first ones, every other cause always. */
        {
            static unsigned not_found;
            if ((e != ENOENT && e != ENOTDIR) || ++not_found <= 16)
                fprintf(stderr, "  [FILE] open FAILED: %s (options=0x%X errno=%d: %s)\n",
                        host_path, (unsigned)CreateOptions, e, strerror(e));
        }
#endif
        XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile FAILED: %s (errno=%d)", host_path, e);
        if (IoStatusBlock) {
            IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;
            IoStatusBlock->Information = 0;
        }
        return errno_to_status(e);
    }

    *FileHandle = w32_open_handle(fd, host_path);
#if defined(__SWITCH__)
    if (!(CreateOptions & XBOX_FILE_DIRECTORY_FILE)) filler_open(fd, host_path, CreateDisposition);
#endif
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %s -> handle=%p", host_path, *FileHandle);
    return STATUS_SUCCESS;
}

#if defined(__SWITCH__)
/* RE-SoT (Switch): file read timing for the stutter hunt. Every 5 s with reads:
 * count, bytes, time spent, size classes and the slowest read; reads of 20 ms
 * or more are named (first 60). Off with RESOT_FILEIO_LOG=0. */
static NTSTATUS xbox_NtReadFile_body(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset);

static uint64_t fileio_now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    static int on = -1;
    static uint64_t window_start, n, bytes, us, max_us, under4k, under64k, over64k, slow_named;
    static ULONG max_len;
    uint64_t t0, dt;
    NTSTATUS st;
    if (on < 0) { const char *e = getenv("RESOT_FILEIO_LOG"); on = !(e && *e == '0'); }
    if (!on) return xbox_NtReadFile_body(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset);
    t0 = fileio_now_us();
    st = xbox_NtReadFile_body(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset);
    dt = fileio_now_us() - t0;
    /* racy counters: a diagnostic, several readers at once only blur it */
    n++; bytes += Length; us += dt;
    if (Length < 4096) under4k++; else if (Length < 65536) under64k++; else over64k++;
    if (dt > max_us) { max_us = dt; max_len = Length; }
    if (dt >= 20000 && slow_named < 60) {
        const char *path = w32_handle_path(FileHandle);
        slow_named++;
        fprintf(stderr, "[FILEIO] slow read %.1f ms: %lu bytes at %lld, thread %lu, %s\n",
                dt / 1000.0, (unsigned long)Length,
                ByteOffset ? (long long)ByteOffset->QuadPart : -1LL,
                (unsigned long)GetCurrentThreadId(), path ? path : "?");
    }
    if (!window_start) window_start = t0;
    if (t0 + dt - window_start >= 5000000u) {
        fprintf(stderr, "[FILEIO] 5 s: %llu reads, %llu KB, %.1f ms reading; sizes <4K %llu, <64K %llu, "
                        ">=64K %llu; slowest %.1f ms (%lu bytes)\n",
                (unsigned long long)n, (unsigned long long)(bytes >> 10), us / 1000.0,
                (unsigned long long)under4k, (unsigned long long)under64k,
                (unsigned long long)over64k, max_us / 1000.0, (unsigned long)max_len);
        window_start = t0 + dt;
        n = bytes = us = max_us = under4k = under64k = over64k = 0; max_len = 0;
    }
    return st;
}

static NTSTATUS xbox_NtReadFile_body(
#else
NTSTATUS __stdcall xbox_NtReadFile(
#endif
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

#if defined(__SWITCH__)
    /* RE-SoT (Switch): a descriptor shared between handles has one position;
     * read at the explicit offset under the I/O lock (pread) instead. */
    extern int resot_nx_file_shared(int fd);
    const long long image = xbox_PartitionImageSize(FileHandle);
    if (image || (ByteOffset && ByteOffset->QuadPart >= 0 && resot_nx_file_shared(fd))) {
        ssize_t got = image ? partition_image_read(fd, image, Buffer, Length, ByteOffset ? ByteOffset->QuadPart : -1)
                            : pread(fd, Buffer, Length, (off_t)ByteOffset->QuadPart);
        if (got < 0) { IoStatusBlock->Status = STATUS_UNSUCCESSFUL; IoStatusBlock->Information = 0; return STATUS_UNSUCCESSFUL; }
        IoStatusBlock->Information = (ULONG_PTR)got;
        IoStatusBlock->Status = (got == 0 && Length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
        if (Event && IoStatusBlock->Status == STATUS_SUCCESS) SetEvent(Event);
        return IoStatusBlock->Status;
    }
#endif
    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

#if defined(__SWITCH__)
    /* RE-SoT (Switch): guest memory is code memory, which the SD card
     * service cannot target: libnx would read it in tiny bounce chunks
     * (fsdev_read_safe), so a large BF read crawled for minutes while the
     * title spun waiting (port/switch/src/newlib_switch.c). */
    extern ssize_t resot_nx_read(int fd, void *buf, size_t n);
    ssize_t n = resot_nx_read(fd, Buffer, Length);
#else
    ssize_t n = read(fd, Buffer, Length);
#endif
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    /* RE-SoT: see the bounded save diagnostics above. */
    resot_trace_save_io(FileHandle, "READ", ByteOffset, Length, n);
#endif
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
#if defined(__SWITCH__)
    if (n > 64 && n <= 0x40000) resot_menu_words(FileHandle, (unsigned char *)Buffer, (size_t)n);
#endif
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtWriteFile(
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

    /* RE-SoT: retail save writes must honor their explicit offset, including
     * EOF (-1); report failed seeks instead of writing at an unrelated offset. */
#if defined(__SWITCH__)
    /* RE-SoT (Switch): a shared descriptor (see NtCreateFile) writes at the
     * explicit offset under the I/O lock. */
    if (filler_write(fd, Buffer, Length, !ByteOffset ? -2 : ByteOffset->QuadPart == -1 ? -1 : ByteOffset->QuadPart >= 0 ? ByteOffset->QuadPart : -2)) {
        IoStatusBlock->Information = Length;
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }
    {   /* reT2T: a partition image is only as long as what was written so far; Horizon wants no gap before a write */
        struct stat st;
        if (ByteOffset && ByteOffset->QuadPart > 0 && xbox_PartitionImageSize(FileHandle) && fstat(fd, &st) == 0 && (long long)st.st_size < ByteOffset->QuadPart)
            ftruncate(fd, (off_t)ByteOffset->QuadPart);
    }
    { extern int resot_nx_file_shared(int fd);
      if (ByteOffset && ByteOffset->QuadPart >= 0 && resot_nx_file_shared(fd)) {
        ssize_t put = pwrite(fd, Buffer, Length, (off_t)ByteOffset->QuadPart);
        if (put < 0) { IoStatusBlock->Status = STATUS_UNSUCCESSFUL; IoStatusBlock->Information = 0; return STATUS_UNSUCCESSFUL; }
        IoStatusBlock->Information = (ULONG_PTR)put;
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
      } }
#endif
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    if (ByteOffset && (ByteOffset->QuadPart>=0 || ByteOffset->QuadPart==-1) &&
        lseek(fd, ByteOffset->QuadPart==-1 ? 0 : (off_t)ByteOffset->QuadPart,
              ByteOffset->QuadPart==-1 ? SEEK_END : SEEK_SET)<0) {
        IoStatusBlock->Status=errno_to_status(errno);
        IoStatusBlock->Information=0;
        return IoStatusBlock->Status;
    }
    ssize_t n;
#if defined(__SWITCH__)
    { extern ssize_t resot_nx_write(int fd, const void *buf, size_t n);
      do { n=resot_nx_write(fd,Buffer,Length); } while(n<0 && errno==EINTR); }
#else
    do { n=write(fd,Buffer,Length); } while(n<0 && errno==EINTR);
#endif
#else
    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);
#if defined(__SWITCH__)
    extern ssize_t resot_nx_write(int fd, const void *buf, size_t n);
    ssize_t n = resot_nx_write(fd, Buffer, Length);
#else
    ssize_t n = write(fd, Buffer, Length);
#endif
#endif
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    /* RE-SoT: see the bounded save diagnostics above. */
    resot_trace_save_io(FileHandle, "WRITE", ByteOffset, Length, n);
#endif
#if defined(__SWITCH__)
    if (n > 0) slow_card((size_t)n);
#endif
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)n;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
        /* RE-SoT: same lifetime rule as the guest NtClose bridge below. */
        xbox_dir_context_drop(Handle);
#endif
#if defined(__SWITCH__)
        { void *job = resot_filler_take(Handle); CloseHandle(Handle); resot_filler_start(job); }
#else
        CloseHandle(Handle);
#endif
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !posix_object_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %s", host_path);
#if defined(__SWITCH__)
    if (s_filler_busy && filler_path(host_path)) resot_filler_wait();
#endif
    if (unlink(host_path) == 0) return STATUS_SUCCESS;
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    const char *dir_path = NULL;
#if defined(__SWITCH__)
    /* RE-SoT (Switch): a folder's handle has no descriptor (NtCreateFile). */
    if (fd < 0) dir_path = w32_handle_path(FileHandle);
#endif
    if (fd < 0 && !dir_path)
        return STATUS_INVALID_HANDLE;

    struct stat st;
    if (FileInformationClass != XboxFilePositionInformation) {
        if ((dir_path ? stat(dir_path, &st) : fstat(fd, &st)) != 0)
            return STATUS_UNSUCCESSFUL;
#if defined(__SWITCH__)
        if (!dir_path && xbox_PartitionImageSize(FileHandle)) st.st_size = xbox_PartitionImageSize(FileHandle);
        if (!dir_path && s_filler.job && fd == s_filler.fd) st.st_size = (off_t)s_filler.job->size;
#endif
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
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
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
#if defined(__SWITCH__)
            if (s_filler.job && fd == s_filler.fd) pos = (off_t)s_filler.pos;
#endif
            if (pos < 0) return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset.QuadPart = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = st.st_size;
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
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

NTSTATUS __stdcall xbox_NtSetInformationFile(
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
#if defined(__SWITCH__)
            if (s_filler.job && fd == s_filler.fd && info->CurrentByteOffset.QuadPart >= 0) {
                s_filler.pos = (size_t)info->CurrentByteOffset.QuadPart;
                IoStatusBlock->Status = STATUS_SUCCESS;
                return STATUS_SUCCESS;
            }
#endif
            if (lseek(fd, (off_t)info->CurrentByteOffset.QuadPart, SEEK_SET) < 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            /* RE-SoT: NT deletes the file when its last handle closes. POSIX
             * unlink of an open file does that, but Horizon refuses it (the
             * file is open), and the error was ignored: keep_space.ksf kept
             * its old size when the game saved, and the next boot called the
             * profile damaged (sizes of saves + keep_space.ksf must match).
             * The handle unlinks the file at its close (win32_compat.c). */
            w32_handle_delete_on_close(FileHandle, info->DeleteFile != 0);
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

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            struct statvfs vfs;
            int fd = w32_handle_fd(FileHandle);
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
            if (fd >= 0 && fstatvfs(fd, &vfs) == 0) {
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                ULONGLONG total = (ULONGLONG)vfs.f_blocks * vfs.f_frsize;
                ULONGLONG avail = (ULONGLONG)vfs.f_bavail * vfs.f_frsize;
                info->TotalAllocationUnits.QuadPart = total / cs;
                info->AvailableAllocationUnits.QuadPart = avail / cs;
            } else {
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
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
    /* RE-SoT: never claim a failed save flush was durable on Android. */
#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
    int result;
    do { result=fd<0 ? -1 : fsync(fd); } while(fd>=0 && result<0 && errno==EINTR);
    NTSTATUS status=fd<0 ? STATUS_INVALID_HANDLE : result<0 ? errno_to_status(errno) : STATUS_SUCCESS;
    if(IoStatusBlock) { IoStatusBlock->Status=status; IoStatusBlock->Information=0; }
    return status;
#else
    if (fd >= 0) fsync(fd);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
#endif
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    char host_path[MAX_PATH];
    struct stat st;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !posix_object_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
#if defined(__SWITCH__)
    if (s_filler_busy && filler_path(host_path)) resot_filler_wait();
#endif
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

#if (defined(__ANDROID__) || defined(__SWITCH__)) && RESOT_RUNTIME_RETAIL
/* RE-SoT: XAPI FindFirstFile closes after one exact-name result. Unlike the
 * Windows backend, POSIX kept that search alive until EOF. Reused malloc
 * handle addresses then inherited another filename's cursor and size;
 * retail rejects pop2.sav before reading it when its size is not 48262.
 * Release both the DIR stream and slot on close, including abandoned scans. */
void xbox_dir_context_drop(HANDLE FileHandle)
{
    if (!s_dir_cs_init) return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; ++i) {
        DIR_CONTEXT *ctx = &s_dir_contexts[i];
        if (ctx->handle != FileHandle) continue;
        if (ctx->dir) closedir(ctx->dir);
        memset(ctx, 0, sizeof(*ctx));
    }
    LeaveCriticalSection(&s_dir_cs);
}
#endif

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
#if defined(__SWITCH__)
        if (s_filler_busy && strstr(dpath, "UDATA")) resot_filler_wait();
#endif
        ctx->dir = opendir(dpath);
        if (!ctx->dir) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        if (FileName && FileName->Buffer && FileName->Length > 0) {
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
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (fnmatch(ctx->pattern, de->d_name, FNM_CASEFOLD) == 0)
            break;
    }

    char full[MAX_PATH];
    snprintf(full, sizeof(full), "%s/%s", dpath ? dpath : ".", de->d_name);
    if (stat(full, &st) != 0)
        memset(&st, 0, sizeof(st));
    LeaveCriticalSection(&s_dir_cs);

    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);

    int name_len = (int)strlen(de->d_name);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(st.st_ctime, 0, &entry->CreationTime);
    unix_to_filetime(st.st_atime, 0, &entry->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = st.st_size;
    entry->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    entry->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    entry->FileNameLength = name_len;

    ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
    if (name_len > 0 && (header_size + (ULONG)name_len) <= Length)
        memcpy(entry->FileName, de->d_name, name_len);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = header_size + name_len;
    return STATUS_SUCCESS;
}

#endif /* _WIN32 */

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

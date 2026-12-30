// Descriptors, files and folders, on the NT calls: those take a folder's
// handle and a name in it, as openat() does, and have POSIX's rename and
// delete.
//
// Names are taken as they are and refused when NTFS cannot hold them. That has
// to be looked at here: "a:b" would write to a hidden stream of the file "a"
// and succeed.
#include "platform/nt/nt.h"
#include <fcntl.h>
#include <io.h>
#include <stdarg.h>
#include <stdio.h>
#include <winioctl.h>

// What <winternl.h> leaves out
#define FileBasicInformation_ 4
#define FileStandardInformation_ 5
#define FileRenameInformation_ 10
#define FileLinkInformation_ 11
#define FileDispositionInformation_ 13
#define FileEndOfFileInformation_ 20
#define FileIdFullDirectoryInformation_ 38
#define FileDispositionInformationEx_ 64
#define FileRenameInformationEx_ 65
#define FileStatInformation_ 68
#define FileFsVolumeInformation_ 1
#define FileFsFullSizeInformation_ 7
typedef struct {
    LARGE_INTEGER FileId, CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile;
    ULONG FileAttributes, ReparseTag, NumberOfLinks;
    ACCESS_MASK EffectiveAccess;
} stat_info;
typedef struct { LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime; ULONG FileAttributes; } basic_info;
typedef struct { ULONG Flags; HANDLE RootDirectory; ULONG FileNameLength; WCHAR FileName[]; } rename_info;     // and link
typedef struct {
    ULONG NextEntryOffset, FileIndex;
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize;
    ULONG FileAttributes, FileNameLength, EaSize;
    LARGE_INTEGER FileId;
    WCHAR FileName[];
} dir_info;
typedef struct { LARGE_INTEGER VolumeCreationTime; ULONG VolumeSerialNumber, VolumeLabelLength; BOOLEAN SupportsObjects; WCHAR VolumeLabel[64]; } volume_info;
typedef struct { LARGE_INTEGER Total, CallerAvailable, ActualAvailable; ULONG SectorsPerUnit, BytesPerSector; } size_info;
NTSYSAPI NTSTATUS NTAPI NtReadFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, ULONG *);
NTSYSAPI NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, const void *, ULONG, LARGE_INTEGER *, ULONG *);
NTSYSAPI NTSTATUS NTAPI NtQueryDirectoryFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, UNICODE_STRING *, BOOLEAN);
NTSYSAPI NTSTATUS NTAPI NtFlushBuffersFile(HANDLE, IO_STATUS_BLOCK *);
// Windows 10 1709: tells about a file without opening it, which virus scanners watch. 7 µs, not 160.
static NTSTATUS (NTAPI *query_by_name)(OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, void *, ULONG, FILE_INFORMATION_CLASS);

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

int nt_errno(NTSTATUS status) {
    switch (status) {
    case STATUS_OBJECT_NAME_NOT_FOUND:
    case STATUS_OBJECT_PATH_NOT_FOUND:
    case STATUS_NO_SUCH_FILE:
    case STATUS_DELETE_PENDING: return ENOENT;
    case STATUS_OBJECT_NAME_COLLISION: return EEXIST;
    case STATUS_OBJECT_NAME_INVALID:
    case STATUS_OBJECT_PATH_SYNTAX_BAD:
    case STATUS_INVALID_PARAMETER: return EINVAL;
    case STATUS_NAME_TOO_LONG: return ENAMETOOLONG;
    case STATUS_FILE_IS_A_DIRECTORY: return EISDIR;
    case STATUS_NOT_A_DIRECTORY: return ENOTDIR;
    case STATUS_DIRECTORY_NOT_EMPTY: return ENOTEMPTY;
    case STATUS_ACCESS_DENIED:
    case STATUS_PRIVILEGE_NOT_HELD: return EACCES;
    case STATUS_CANNOT_DELETE: return EPERM;
    case STATUS_MEDIA_WRITE_PROTECTED: return EROFS;
    case STATUS_SHARING_VIOLATION:
    case STATUS_FILE_LOCK_CONFLICT: return EBUSY;       // some other program has it open
    case STATUS_USER_MAPPED_FILE: return EBUSY;
    case STATUS_DISK_FULL: return ENOSPC;
    case STATUS_FILE_TOO_LARGE: return EFBIG;
    case STATUS_NOT_SAME_DEVICE: return EXDEV;
    case STATUS_TOO_MANY_LINKS: return EMLINK;
    case STATUS_INVALID_HANDLE: return EBADF;
    case STATUS_NO_MEMORY:
    case STATUS_INSUFFICIENT_RESOURCES:
    case STATUS_COMMITMENT_LIMIT: return ENOMEM;
    case STATUS_PIPE_BROKEN:
    case STATUS_PIPE_CLOSING:
    case STATUS_PIPE_DISCONNECTED: return EPIPE;
    case STATUS_CANCELLED: return EINTR;
    case STATUS_NOT_SUPPORTED:
    case STATUS_NOT_IMPLEMENTED:
    case STATUS_INVALID_DEVICE_REQUEST:
    case STATUS_INVALID_INFO_CLASS: return EOPNOTSUPP;
    case STATUS_STOPPED_ON_SYMLINK: return ELOOP;
    case STATUS_QUOTA_EXCEEDED: return PX_ERRNO(122);
    default: return EIO;
    }
}
int nt_errno_win(DWORD error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return ENOENT;
    case ERROR_ACCESS_DENIED: return EACCES;
    case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: return EPIPE;
    case ERROR_OPERATION_ABORTED: return EINTR;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_COMMITMENT_LIMIT: return ENOMEM;
    case ERROR_DISK_FULL: return ENOSPC;
    default: return EIO;
    }
}

// UTF-8 and UTF-16

int nt_wide(const char *s, size_t len, WCHAR *out, int room) {
    const unsigned char *p = (const unsigned char *) s, *end = p + len;
    int n = 0;
    while (p < end) {
        unsigned c = *p++;
        if (c >= 0x80) {
            int more = c >= 0xf0 && c < 0xf5 ? 3 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xc2 && c < 0xe0 ? 1 : 0;
            if (more == 0 || end - p < more)
                return -1;
            unsigned least = more == 3 ? 0x10000 : more == 2 ? 0x800 : 0x80;
            c &= 0x3f >> more;
            for (int i = 0; i < more; i++, p++) {
                if ((*p & 0xc0) != 0x80)
                    return -1;
                c = c << 6 | (*p & 0x3f);
            }
            if (c < least || c > 0x10ffff)
                return -1;
        }
        if (n + 2 > room)
            return -2;
        if (c >= 0x10000) {
            out[n++] = (WCHAR) (0xd800 + ((c - 0x10000) >> 10));
            out[n++] = (WCHAR) (0xdc00 + ((c - 0x10000) & 0x3ff));
        } else {
            out[n++] = (WCHAR) c;
        }
    }
    return n;
}
int nt_utf8(const WCHAR *s, int len, char *out, size_t room) {
    size_t n = 0;
    for (int i = 0; i < len; i++) {
        unsigned c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < len && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00u);
        if (n + 5 > room)
            return -1;
        if (c < 0x80) {
            out[n++] = (char) c;
        } else if (c < 0x800) {
            out[n++] = (char) (0xc0 | c >> 6);
            out[n++] = (char) (0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out[n++] = (char) (0xe0 | c >> 12);
            out[n++] = (char) (0x80 | (c >> 6 & 0x3f));
            out[n++] = (char) (0x80 | (c & 0x3f));
        } else {
            out[n++] = (char) (0xf0 | c >> 18);
            out[n++] = (char) (0x80 | (c >> 12 & 0x3f));
            out[n++] = (char) (0x80 | (c >> 6 & 0x3f));
            out[n++] = (char) (0x80 | (c & 0x3f));
        }
    }
    out[n] = '\0';
    return (int) n;
}

// The table

static SRWLOCK table_lock = SRWLOCK_INIT;
static struct nt_ofd **table;
static int table_size, table_first_free;

struct nt_ofd *nt_ofd_new(enum nt_kind kind, int flags) {
    struct nt_ofd *ofd = calloc(1, sizeof(*ofd));
    if (ofd == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    ofd->kind = kind;
    ofd->flags = flags;
    ofd->refs = 1;
    ofd->socket = ofd->base = INVALID_SOCKET;
    return ofd;
}

// With the lock. A number >= from, whose place is made.
static int free_number(int from) {
    int fd = from > table_first_free ? from : table_first_free;
    while (fd < table_size && table[fd] != NULL)
        fd++;
    if (from <= table_first_free)
        table_first_free = fd;
    if (fd >= table_size) {
        int size = table_size ? table_size * 2 : 256;
        while (size <= fd)
            size *= 2;
        struct nt_ofd **bigger = realloc(table, (size_t) size * sizeof(*table));
        if (bigger == NULL)
            return -1;
        memset(bigger + table_size, 0, (size_t) (size - table_size) * sizeof(*table));
        table = bigger;
        table_size = size;
    }
    return fd;
}

static int install(struct nt_ofd *ofd, int from) {
    AcquireSRWLockExclusive(&table_lock);
    int fd = free_number(from);
    if (fd >= 0)
        table[fd] = ofd;
    ReleaseSRWLockExclusive(&table_lock);
    if (fd < 0) {
        nt_put(ofd);
        errno = EMFILE;
    }
    return fd;
}
int nt_fd_new(struct nt_ofd *ofd) { return ofd == NULL ? -1 : install(ofd, 0); }

struct nt_ofd *nt_get(int fd) {
    AcquireSRWLockShared(&table_lock);
    struct nt_ofd *ofd = fd >= 0 && fd < table_size ? table[fd] : NULL;
    if (ofd != NULL)
        InterlockedIncrement(&ofd->refs);
    ReleaseSRWLockShared(&table_lock);
    if (ofd == NULL)
        errno = EBADF;
    return ofd;
}

static void unlock_file(struct nt_ofd *ofd);
void nt_put(struct nt_ofd *ofd) {
    if (ofd == NULL || InterlockedDecrement(&ofd->refs) != 0)
        return;
    int saved = errno;
    unlock_file(ofd);
    switch (ofd->kind) {
    case NT_FILE:
    case NT_DIR: CloseHandle(ofd->handle); break;
    case NT_FOREIGN:            // the process's own three are not ours to close
        if (ofd->owned)
            CloseHandle(ofd->handle);
        break;
    case NT_STREAM: nt_stream_close(ofd); break;
    case NT_SOCKET: nt_socket_close(ofd); break;
    case NT_EPOLL: nt_epoll_close(ofd); break;
    }
    free(ofd);
    errno = saved;
}

void nt_active(struct nt_ofd *ofd) {
    InterlockedIncrement64(&ofd->activity);
    nt_waitq_wake(&ofd->waiters);
}

void nt_each_ofd(void (*fn)(struct nt_ofd *, void *), void *context) {
    for (int fd = 0; fd < table_size; fd++) {
        int saved = errno;
        struct nt_ofd *ofd = nt_get(fd);
        errno = saved;
        if (ofd != NULL) {
            fn(ofd, context);
            nt_put(ofd);
        }
    }
}

int px_close(int fd) {
    AcquireSRWLockExclusive(&table_lock);
    struct nt_ofd *ofd = fd >= 0 && fd < table_size ? table[fd] : NULL;
    if (ofd != NULL) {
        table[fd] = NULL;
        if (fd < table_first_free)
            table_first_free = fd;
    }
    ReleaseSRWLockExclusive(&table_lock);
    if (ofd == NULL)
        return fail(EBADF);
    nt_put(ofd);
    return 0;
}
int px_dup(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    return ofd == NULL ? -1 : install(ofd, 0);
}
int px_dup2(int fd, int to) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL || fd == to) {
        nt_put(ofd);
        return ofd == NULL ? -1 : to;
    }
    AcquireSRWLockExclusive(&table_lock);
    struct nt_ofd *old = NULL;
    if (to >= table_size)
        free_number(to);
    old = table[to];
    table[to] = ofd;
    ReleaseSRWLockExclusive(&table_lock);
    nt_put(old);
    return to;
}
int px_fcntl(int fd, int cmd, ...) {
    va_list args;
    va_start(args, cmd);
    int arg = va_arg(args, int);
    va_end(args);
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = 0;
    switch (cmd) {
    case PX_F_GETFL: result = ofd->flags; break;
    case PX_F_SETFL:
        ofd->flags = (ofd->flags & ~(PX_O_APPEND | PX_O_NONBLOCK)) | (arg & (PX_O_APPEND | PX_O_NONBLOCK));
        break;
    case PX_F_GETFD:
    case PX_F_SETFD: break;     // there are no other programs to pass descriptors to
    case PX_F_DUPFD:
    case PX_F_DUPFD_CLOEXEC: return install(ofd, arg);
    default: result = fail(EINVAL);
    }
    nt_put(ofd);
    return result;
}

// Names

#define NAME_ROOM 32768
struct nt_name {
    HANDLE root;
    UNICODE_STRING string;
    OBJECT_ATTRIBUTES attributes;
    struct nt_ofd *dir;         // whose handle root is
    WCHAR *text;
    WCHAR small[512];
};

static bool reserved(const WCHAR *name, int len) {
    // Up to the first dot, without spaces before it: CON, "nul .txt", COM1...
    int n = 0;
    while (n < len && name[n] != '.')
        n++;
    while (n > 0 && name[n - 1] == ' ')
        n--;
    static const char *const three[] = {"CON", "PRN", "AUX", "NUL"};
    static const char *const four[] = {"COM", "LPT"};
    char upper[4] = {0};
    if (n != 3 && n != 4)
        return false;
    for (int i = 0; i < 3; i++)
        upper[i] = (char) (name[i] < 128 ? name[i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i] : 1);
    if (n == 3)
        for (int i = 0; i < 4; i++)
            if (memcmp(upper, three[i], 3) == 0)
                return true;
    if (n == 4 && ((name[3] >= '1' && name[3] <= '9') || name[3] == 0xb9 || name[3] == 0xb2 || name[3] == 0xb3))
        for (int i = 0; i < 2; i++)
            if (memcmp(upper, four[i], 3) == 0)
                return true;
    return false;
}

static int check_component(const WCHAR *name, int len) {
    if (len > 255)
        return ENAMETOOLONG;
    for (int i = 0; i < len; i++)
        if (name[i] < 32 || (name[i] < 128 && strchr("<>:\"|?*\\", name[i]) != NULL))
            return EINVAL;
    if (name[len - 1] == '.' || name[len - 1] == ' ' || reserved(name, len))
        return EINVAL;
    return 0;
}

static void name_free(struct nt_name *n) {
    if (n->text != n->small)
        free(n->text);
    if (n->dir != NULL) {
        ReleaseSRWLockShared(&n->dir->io);
        nt_put(n->dir);
    }
}

// A path of the host's own, given by the app: "C:/x", "\\server\share\x", or relative to the
// process's folder. To "\??\C:\x".
static int host_path(const char *path, WCHAR *out, int room) {
    WCHAR *wide = malloc(NAME_ROOM * sizeof(WCHAR)), *full = malloc(NAME_ROOM * sizeof(WCHAR));
    int n = nt_wide(path, strlen(path), wide, NAME_ROOM - 1), result = 0;
    if (n < 0) {
        result = fail(n == -1 ? EILSEQ : ENAMETOOLONG);
    } else {
        wide[n] = 0;
        for (WCHAR *c = wide; *c; c++)
            if (*c == '/')
                *c = '\\';
        const WCHAR *start = wide;
        if (wcsncmp(start, L"\\\\?\\", 4) == 0 || wcsncmp(start, L"\\??\\", 4) == 0) {
            n = _snwprintf(out, (size_t) room, L"\\??\\%ls", start + 4);
        } else {
            DWORD got = GetFullPathNameW(start, NAME_ROOM, full, NULL);
            if (got == 0 || got >= NAME_ROOM)
                result = fail(ENAMETOOLONG);
            else if (full[0] == '\\' && full[1] == '\\')
                n = _snwprintf(out, (size_t) room, L"\\??\\UNC\\%ls", full + 2);
            else
                n = _snwprintf(out, (size_t) room, L"\\??\\%ls", full);
        }
        if (result == 0 && (n < 0 || n >= room))
            result = fail(ENAMETOOLONG);
        // GetFullPathNameW keeps a slash at the end; the kernel wants one only after a drive.
        if (result == 0)
            while (n > 7 && out[n - 1] == '\\')
                out[--n] = 0;
    }
    free(wide);
    free(full);
    return result;
}

// Where `path` is, seen from the folder `dirfd`: a guest's name, that is checked. Without a folder it
// is a path of the host's. A name NTFS cannot hold is refused where one is made, and is just not there
// anywhere else. name_free() after.
static int name_set(struct nt_name *n, int dirfd, const char *path, bool making) {
    n->dir = NULL;
    n->root = NULL;
    n->text = n->small;
    size_t len = strlen(path);
    if (len == 0)
        return fail(ENOENT);
    int used = 0;
    // With a folder it is never the host's, however it looks: "c:x" and "\\x" are names a guest may give.
    if (dirfd == PX_AT_FDCWD) {
        n->text = malloc(NAME_ROOM * sizeof(WCHAR));
        if (host_path(path, n->text, NAME_ROOM) < 0) {
            free(n->text);
            return -1;
        }
        used = (int) wcslen(n->text);
    } else {
        int room = sizeof(n->small) / sizeof(WCHAR);
        WCHAR *text = n->small;
        if (len + 1 > (size_t) room) {
            room = NAME_ROOM;
            text = n->text = malloc(NAME_ROOM * sizeof(WCHAR));
        }
        for (const char *p = path; *p != '\0';) {
            const char *slash = strchr(p, '/');
            size_t part = slash != NULL ? (size_t) (slash - p) : strlen(p);
            if (part == 0 || (part == 1 && p[0] == '.')) {
                p += part + (slash != NULL);
                continue;
            }
            int error = part == 2 && p[0] == '.' && p[1] == '.' ? EINVAL : 0;   // ish resolves these itself
            if (used > 0)
                text[used++] = '\\';
            int got = error ? 0 : nt_wide(p, part, text + used, room - used - 1);
            if (error == 0)
                error = got == -1 ? EILSEQ : got == -2 ? ENAMETOOLONG : check_component(text + used, got);
            if (error != 0) {
                if (n->text != n->small)
                    free(n->text);
                return fail(making || error == ENAMETOOLONG ? error : ENOENT);
            }
            used += got;
            p += part + (slash != NULL);
        }
        n->dir = nt_get(dirfd);
        if (n->dir == NULL || n->dir->kind != NT_DIR) {
            if (n->dir != NULL)
                errno = ENOTDIR;
            nt_put(n->dir);
            if (n->text != n->small)
                free(n->text);
            return -1;
        }
        AcquireSRWLockShared(&n->dir->io);
        n->root = n->dir->handle;
    }
    n->string.Buffer = n->text;
    n->string.Length = n->string.MaximumLength = (USHORT) (used * (int) sizeof(WCHAR));
    if (used >= NAME_ROOM - 1) {
        name_free(n);
        return fail(ENAMETOOLONG);
    }
    InitializeObjectAttributes(&n->attributes, &n->string, 0, n->root, NULL);
    return 0;
}

// Opening

static HANDLE open_name(struct nt_name *n, ACCESS_MASK access, ULONG disposition, ULONG options) {
    HANDLE handle;
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtCreateFile(&handle, access | SYNCHRONIZE, &n->attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, SHARE_ALL,
        disposition, options | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT, NULL, 0);
    if (!NT_SUCCESS(status)) {
        errno = nt_errno(status);
        return NULL;
    }
    return handle;
}
// The same file with other rights.
static HANDLE open_again(HANDLE handle, ACCESS_MASK access) {
    struct nt_name n = {.root = handle};
    InitializeObjectAttributes(&n.attributes, &n.string, 0, handle, NULL);
    return open_name(&n, access, FILE_OPEN, 0);
}

static NTSTATUS volume_of(HANDLE handle, uint64_t *dev) {
    volume_info volume;
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtQueryVolumeInformationFile(handle, &io, &volume, sizeof(volume), FileFsVolumeInformation_);
    *dev = NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW ? volume.VolumeSerialNumber : 0;
    return status;
}

static ACCESS_MASK access_for(int flags) {
    switch (flags & PX_O_ACCMODE) {
    case PX_O_RDONLY: return FILE_GENERIC_READ;
    case PX_O_WRONLY: return FILE_GENERIC_WRITE | FILE_READ_ATTRIBUTES;
    default: return FILE_GENERIC_READ | FILE_GENERIC_WRITE;
    }
}

int px_openat(int dir, const char *path, int flags, ...) {
    if (dir == PX_AT_FDCWD && strcmp(path, "/dev/null") == 0)
        path = "\\\\?\\NUL";
    struct nt_name n;
    if (name_set(&n, dir, path, flags & PX_O_CREAT) < 0)
        return -1;
    bool write = (flags & PX_O_ACCMODE) != PX_O_RDONLY;
    ULONG disposition = !(flags & PX_O_CREAT) ? FILE_OPEN : (flags & PX_O_EXCL) ? FILE_CREATE : FILE_OPEN_IF;
    ULONG options = (flags & PX_O_DIRECTORY ? FILE_DIRECTORY_FILE : write || (flags & PX_O_CREAT) ? FILE_NON_DIRECTORY_FILE : 0) |
        (flags & PX_O_NOFOLLOW ? FILE_OPEN_REPARSE_POINT : 0);
    HANDLE handle = open_name(&n, access_for(flags) | (flags & PX_O_TRUNC ? FILE_WRITE_DATA : 0), disposition, options);
    uint64_t dev = n.dir != NULL ? n.dir->dev : 0;
    name_free(&n);
    if (handle == NULL) {
        if (errno == EISDIR && disposition == FILE_CREATE)
            errno = EEXIST;
        return -1;
    }

    stat_info info = {0};
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtQueryInformationFile(handle, &io, &info, sizeof(info), FileStatInformation_);
    if (NT_SUCCESS(status) && (flags & PX_O_NOFOLLOW) && (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && info.ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        CloseHandle(handle);
        return fail(ELOOP);
    }
    bool is_dir = NT_SUCCESS(status) && (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if ((flags & PX_O_TRUNC) && !is_dir && info.EndOfFile.QuadPart != 0) {
        LARGE_INTEGER zero = {0};
        status = NtSetInformationFile(handle, &io, &zero, sizeof(zero), FileEndOfFileInformation_);
        if (!NT_SUCCESS(status)) {
            CloseHandle(handle);
            return fail(nt_errno(status));
        }
    }
    struct nt_ofd *ofd = nt_ofd_new(is_dir ? NT_DIR : NT_FILE, flags & (PX_O_ACCMODE | PX_O_APPEND | PX_O_NONBLOCK));
    if (ofd == NULL) {
        CloseHandle(handle);
        return -1;
    }
    ofd->handle = handle;
    ofd->dev = dev;
    if (dev == 0)
        volume_of(handle, &ofd->dev);
    return nt_fd_new(ofd);
}
int px_open(const char *path, int flags, ...) { return px_openat(PX_AT_FDCWD, path, flags); }

// The first three descriptors are the process's own.
__attribute__((constructor(102))) static void standard_handles(void) {
    query_by_name = (void *) GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationByName");
    static const DWORD which[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (int i = 0; i < 3; i++) {
        HANDLE handle = GetStdHandle(which[i]);
        if (handle == NULL || handle == INVALID_HANDLE_VALUE) {
            px_open("/dev/null", PX_O_RDWR);    // so that no file gets these numbers
            continue;
        }
        bool disk = GetFileType(handle) == FILE_TYPE_DISK;
        struct nt_ofd *ofd = nt_ofd_new(disk ? NT_FILE : NT_FOREIGN, i == 0 ? PX_O_RDONLY : PX_O_WRONLY);
        if (disk) {
            DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &ofd->handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
            LARGE_INTEGER zero = {0}, at;
            if (SetFilePointerEx(handle, zero, &at, FILE_CURRENT))
                ofd->offset = at.QuadPart;
        } else {
            ofd->handle = handle;
        }
        nt_fd_new(ofd);
    }
}

int px_from_crt(int crt_fd) {
    HANDLE handle = (HANDLE) _get_osfhandle(crt_fd), copy;
    if (handle == INVALID_HANDLE_VALUE || handle == (HANDLE) -2)
        return fail(EBADF);
    if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return fail(EBADF);
    // Everything goes through the system's own position: the app may write to the same file.
    struct nt_ofd *ofd = nt_ofd_new(NT_FOREIGN, PX_O_RDWR);
    if (ofd == NULL) {
        CloseHandle(copy);
        return -1;
    }
    ofd->handle = copy;
    ofd->owned = true;
    return nt_fd_new(ofd);
}

// Reading and writing

ssize_t nt_file_read(struct nt_ofd *ofd, void *buf, size_t size, int64_t off) {
    if (ofd->kind == NT_DIR)
        return fail(EISDIR);
    if ((ofd->flags & PX_O_ACCMODE) == PX_O_WRONLY)
        return fail(EBADF);
    nt_touch(buf, size, true);
    ULONG part = size > (1u << 30) ? 1u << 30 : (ULONG) size;
    bool at_offset = off < 0;
    if (at_offset) {
        AcquireSRWLockExclusive(&ofd->offset_lock);
        if (ofd->offset < 0) {      // after an append
            ReleaseSRWLockExclusive(&ofd->offset_lock);
            return 0;
        }
        off = ofd->offset;
    }
    IO_STATUS_BLOCK io = {0};
    LARGE_INTEGER at = {.QuadPart = off};
    AcquireSRWLockShared(&ofd->io);
    NTSTATUS status = NtReadFile(ofd->handle, NULL, NULL, NULL, &io, buf, part, &at, NULL);
    ReleaseSRWLockShared(&ofd->io);
    ssize_t n = status == STATUS_END_OF_FILE ? 0 : !NT_SUCCESS(status) ? fail(nt_errno(status)) : (ssize_t) io.Information;
    if (at_offset) {
        if (n > 0)
            ofd->offset += n;
        ReleaseSRWLockExclusive(&ofd->offset_lock);
    }
    return n;
}

static int64_t file_size(struct nt_ofd *ofd) {
    LARGE_INTEGER size = {0};
    AcquireSRWLockShared(&ofd->io);
    GetFileSizeEx(ofd->handle, &size);
    ReleaseSRWLockShared(&ofd->io);
    return size.QuadPart;
}

// NTFS fills what a write past the end skips with zeros, there and then: a download written from
// several places would first write the whole file once. Not when the file is sparse.
static void make_sparse(struct nt_ofd *ofd) {
    if (ofd->sparse)
        return;
    ofd->sparse = true;
    DWORD got;
    AcquireSRWLockShared(&ofd->io);
    DeviceIoControl(ofd->handle, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &got, NULL);
    ReleaseSRWLockShared(&ofd->io);
}

ssize_t nt_file_write(struct nt_ofd *ofd, const void *buf, size_t size, int64_t off) {
    if (ofd->kind == NT_DIR || (ofd->flags & PX_O_ACCMODE) == PX_O_RDONLY)
        return fail(EBADF);
    if (size == 0)
        return 0;
    nt_touch(buf, size, false);
    ULONG part = size > (1u << 30) ? 1u << 30 : (ULONG) size;
    bool at_offset = off < 0, append = at_offset && (ofd->flags & PX_O_APPEND);
    if (at_offset) {
        AcquireSRWLockExclusive(&ofd->offset_lock);
        if (ofd->offset < 0 && !append)
            ofd->offset = file_size(ofd);
        off = ofd->offset;
    }
    if (!append && !ofd->sparse && off >= 1 << 20 && off > file_size(ofd) + (1 << 20))
        make_sparse(ofd);
    IO_STATUS_BLOCK io = {0};
    LARGE_INTEGER at = {.QuadPart = off};
    if (append)
        at.HighPart = -1, at.LowPart = 0xffffffff;      // FILE_WRITE_TO_END_OF_FILE
    AcquireSRWLockShared(&ofd->io);
    NTSTATUS status = NtWriteFile(ofd->handle, NULL, NULL, NULL, &io, buf, part, &at, NULL);
    ReleaseSRWLockShared(&ofd->io);
    ssize_t n = !NT_SUCCESS(status) ? fail(nt_errno(status)) : (ssize_t) io.Information;
    if (at_offset) {
        if (n > 0)
            ofd->offset = append ? -1 : ofd->offset + n;
        ReleaseSRWLockExclusive(&ofd->offset_lock);
    }
    return n;
}

int64_t px_lseek(int fd, int64_t off, int whence) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind != NT_FILE && ofd->kind != NT_DIR) {
        nt_put(ofd);
        return fail(ESPIPE);
    }
    AcquireSRWLockExclusive(&ofd->offset_lock);
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR && ofd->offset >= 0 ? ofd->offset : file_size(ofd);
    int64_t to = base + off;
    if (to < 0 || whence > SEEK_END)
        to = fail(EINVAL);
    else
        ofd->offset = to;
    ReleaseSRWLockExclusive(&ofd->offset_lock);
    nt_put(ofd);
    return to;
}

int px_fsync(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    NTSTATUS status = STATUS_SUCCESS;
    IO_STATUS_BLOCK io;
    if (ofd->kind == NT_FILE && (ofd->flags & PX_O_ACCMODE) != PX_O_RDONLY) {
        AcquireSRWLockShared(&ofd->io);
        status = NtFlushBuffersFile(ofd->handle, &io);
        ReleaseSRWLockShared(&ofd->io);
    } else if (ofd->kind != NT_FILE && ofd->kind != NT_DIR) {
        status = STATUS_INVALID_PARAMETER;
    }
    nt_put(ofd);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}

bool px_punch_hole(int fd, int64_t at, int64_t size) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return false;
    bool ok = ofd->kind == NT_FILE && (ofd->flags & PX_O_ACCMODE) != PX_O_RDONLY;
    if (ok) {
        make_sparse(ofd);
        FILE_ZERO_DATA_INFORMATION part = {.FileOffset.QuadPart = at, .BeyondFinalZero.QuadPart = at + size};
        DWORD got;
        AcquireSRWLockShared(&ofd->io);
        ok = DeviceIoControl(ofd->handle, FSCTL_SET_ZERO_DATA, &part, sizeof(part), NULL, 0, &got, NULL);
        ReleaseSRWLockShared(&ofd->io);
    }
    nt_put(ofd);
    return ok;
}

int px_ftruncate(int fd, int64_t size) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind != NT_FILE || (ofd->flags & PX_O_ACCMODE) == PX_O_RDONLY || size < 0) {
        nt_put(ofd);
        return fail(EINVAL);
    }
    if (size > file_size(ofd) + (1 << 20))
        make_sparse(ofd);
    LARGE_INTEGER end = {.QuadPart = size};
    IO_STATUS_BLOCK io;
    AcquireSRWLockShared(&ofd->io);
    NTSTATUS status = NtSetInformationFile(ofd->handle, &io, &end, sizeof(end), FileEndOfFileInformation_);
    ReleaseSRWLockShared(&ofd->io);
    nt_put(ofd);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
int px_truncate(const char *path, int64_t size) {
    int fd = px_open(path, PX_O_WRONLY);
    if (fd < 0)
        return -1;
    int result = px_ftruncate(fd, size), saved = errno;
    px_close(fd);
    errno = saved;
    return result;
}

// What a file is

static struct timespec from_filetime(LARGE_INTEGER t) {
    int64_t ticks = t.QuadPart - 116444736000000000ll;
    int64_t seconds = ticks / 10000000, rest = ticks % 10000000;
    if (rest < 0)
        rest += 10000000, seconds--;
    return (struct timespec) {.tv_sec = (time_t) seconds, .tv_nsec = (long) (rest * 100)};
}

static void stat_from(const stat_info *info, uint64_t dev, struct px_stat *st) {
    bool dir = info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    bool link = (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && (info->ReparseTag == IO_REPARSE_TAG_SYMLINK || info->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT);
    *st = (struct px_stat) {
        .st_dev = dev, .st_ino = (uint64_t) info->FileId.QuadPart,
        .st_mode = link ? PX_S_IFLNK | 0777 : dir ? PX_S_IFDIR | 0755 : PX_S_IFREG | (info->FileAttributes & FILE_ATTRIBUTE_READONLY ? 0444 : 0644),
        .st_nlink = info->NumberOfLinks, .st_size = dir ? 4096 : info->EndOfFile.QuadPart,
        .st_blksize = 4096, .st_blocks = info->AllocationSize.QuadPart / 512,
        .st_atim = from_filetime(info->LastAccessTime), .st_mtim = from_filetime(info->LastWriteTime), .st_ctim = from_filetime(info->ChangeTime),
    };
}

int px_fstat(int fd, struct px_stat *st) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = 0;
    *st = (struct px_stat) {.st_blksize = 4096, .st_nlink = 1};
    if (ofd->kind == NT_FILE || ofd->kind == NT_DIR) {
        stat_info info;
        IO_STATUS_BLOCK io;
        AcquireSRWLockShared(&ofd->io);
        NTSTATUS status = NtQueryInformationFile(ofd->handle, &io, &info, sizeof(info), FileStatInformation_);
        ReleaseSRWLockShared(&ofd->io);
        if (NT_SUCCESS(status))
            stat_from(&info, ofd->dev, st);
        else if (GetFileType(ofd->handle) == FILE_TYPE_CHAR)
            st->st_mode = PX_S_IFCHR | 0666;            // NUL
        else
            result = fail(nt_errno(status));
    } else if (ofd->kind == NT_SOCKET || (ofd->kind == NT_STREAM && ofd->type != 0)) {
        st->st_mode = PX_S_IFSOCK | 0777;
    } else if (ofd->kind == NT_FOREIGN && GetFileType(ofd->handle) == FILE_TYPE_CHAR) {
        st->st_mode = PX_S_IFCHR | 0620;
    } else {
        st->st_mode = PX_S_IFIFO | 0600;
    }
    nt_put(ofd);
    return result;
}

int px_fstatat(int dir, const char *path, struct px_stat *st, int flags) {
    if ((flags & PX_AT_EMPTY_PATH) && path[0] == '\0')
        return px_fstat(dir, st);
    struct nt_name n;
    if (name_set(&n, dir, path, false) < 0)
        return -1;
    stat_info info;
    IO_STATUS_BLOCK io;
    uint64_t dev = n.dir != NULL ? n.dir->dev : 0;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    // A folder's own handle needs no name. Without a folder the volume is unknown.
    if (n.string.Length == 0 && n.root != NULL)
        status = NtQueryInformationFile(n.root, &io, &info, sizeof(info), FileStatInformation_);
    else if (query_by_name != NULL && dev != 0)
        status = query_by_name(&n.attributes, &io, &info, sizeof(info), FileStatInformation_);
    bool missing = status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND;
    if (!NT_SUCCESS(status) && !missing) {
        HANDLE handle = open_name(&n, FILE_READ_ATTRIBUTES, FILE_OPEN, flags & PX_AT_SYMLINK_NOFOLLOW ? FILE_OPEN_REPARSE_POINT : 0);
        if (handle == NULL) {
            name_free(&n);
            return -1;
        }
        status = NtQueryInformationFile(handle, &io, &info, sizeof(info), FileStatInformation_);
        if (dev == 0)
            volume_of(handle, &dev);
        CloseHandle(handle);
    }
    // A missing folder on the way and a file in its place look alike.
    if (status == STATUS_OBJECT_PATH_NOT_FOUND)
        status = STATUS_OBJECT_NAME_NOT_FOUND;
    name_free(&n);
    if (!NT_SUCCESS(status))
        return fail(nt_errno(status));
    stat_from(&info, dev, st);
    return 0;
}
int px_stat(const char *path, struct px_stat *st) { return px_fstatat(PX_AT_FDCWD, path, st, 0); }
int px_lstat(const char *path, struct px_stat *st) { return px_fstatat(PX_AT_FDCWD, path, st, PX_AT_SYMLINK_NOFOLLOW); }
int px_access(const char *path, int mode) {
    struct px_stat st;
    if (px_stat(path, &st) < 0)
        return -1;
    return (mode & 2) && !(st.st_mode & 0200) ? fail(EACCES) : 0;
}

int px_fstatvfs(int fd, struct px_statvfs *st) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    size_info info = {0};
    IO_STATUS_BLOCK io;
    AcquireSRWLockShared(&ofd->io);
    NTSTATUS status = ofd->handle == NULL ? STATUS_INVALID_PARAMETER :
        NtQueryVolumeInformationFile(ofd->handle, &io, &info, sizeof(info), FileFsFullSizeInformation_);
    ReleaseSRWLockShared(&ofd->io);
    uint64_t unit = (uint64_t) info.SectorsPerUnit * info.BytesPerSector;
    *st = (struct px_statvfs) {
        .f_bsize = unit, .f_frsize = unit, .f_blocks = (uint64_t) info.Total.QuadPart,
        .f_bfree = (uint64_t) info.ActualAvailable.QuadPart, .f_bavail = (uint64_t) info.CallerAvailable.QuadPart,
        .f_files = 1 << 30, .f_ffree = 1 << 29, .f_favail = 1 << 29, .f_fsid = ofd->dev, .f_namemax = 255,
    };
    nt_put(ofd);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}

// NTFS has no modes and owners that mean anything to a guest: only whether a file may be written.
// A file that may not could not be opened for writing by root either, which on Linux it can.
int px_fchmod(int fd, unsigned mode) { (void) mode; struct nt_ofd *ofd = nt_get(fd); nt_put(ofd); return ofd == NULL ? -1 : 0; }
int px_fchmodat(int dir, const char *path, unsigned mode, int flags) {
    (void) mode;
    struct px_stat st;
    return px_fstatat(dir, path, &st, flags);
}
int px_chmod(const char *path, unsigned mode) { return px_fchmodat(PX_AT_FDCWD, path, mode, 0); }
int px_fchown(int fd, unsigned uid, unsigned gid) { (void) uid, (void) gid; return px_fchmod(fd, 0); }
int px_fchownat(int dir, const char *path, unsigned uid, unsigned gid, int flags) { (void) uid, (void) gid; return px_fchmodat(dir, path, 0, flags); }

static int set_times(HANDLE handle, const struct timespec times[2]) {
    basic_info info = {0};      // zeros: left as they are
    LARGE_INTEGER *fields[2] = {&info.LastAccessTime, &info.LastWriteTime};
    for (int i = 0; i < 2; i++) {
        struct timespec t = times != NULL ? times[i] : (struct timespec) {.tv_nsec = (1l << 30) - 1};
        if (t.tv_nsec == (1l << 30) - 2)
            continue;
        if (t.tv_nsec == (1l << 30) - 1)
            px_clock_gettime(CLOCK_REALTIME, &t);
        fields[i]->QuadPart = (int64_t) t.tv_sec * 10000000 + t.tv_nsec / 100 + 116444736000000000ll;
        if (fields[i]->QuadPart <= 0)
            fields[i]->QuadPart = 1;
    }
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtSetInformationFile(handle, &io, &info, sizeof(info), FileBasicInformation_);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
int px_utimensat(int dir, const char *path, const struct timespec times[2], int flags) {
    struct nt_name n;
    if (name_set(&n, dir, path, false) < 0)
        return -1;
    HANDLE handle = open_name(&n, FILE_WRITE_ATTRIBUTES, FILE_OPEN, flags & PX_AT_SYMLINK_NOFOLLOW ? FILE_OPEN_REPARSE_POINT : 0);
    name_free(&n);
    if (handle == NULL)
        return -1;
    int result = set_times(handle, times);
    CloseHandle(handle);
    return result;
}
int px_futimens(int fd, const struct timespec times[2]) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = -1;
    AcquireSRWLockShared(&ofd->io);
    HANDLE handle = open_again(ofd->handle, FILE_WRITE_ATTRIBUTES);
    ReleaseSRWLockShared(&ofd->io);
    if (handle != NULL) {
        result = set_times(handle, times);
        CloseHandle(handle);
    }
    nt_put(ofd);
    return result;
}

// Making, removing, renaming

int px_mkdirat(int dir, const char *path, unsigned mode) {
    (void) mode;
    struct nt_name n;
    if (name_set(&n, dir, path, true) < 0)
        return -1;
    HANDLE handle = open_name(&n, FILE_LIST_DIRECTORY, FILE_CREATE, FILE_DIRECTORY_FILE);
    name_free(&n);
    if (handle == NULL)
        return -1;
    CloseHandle(handle);
    return 0;
}
int px_mkdir(const char *path, unsigned mode) { return px_mkdirat(PX_AT_FDCWD, path, mode); }
int px_mkfifo(const char *path, unsigned mode) { (void) path, (void) mode; return fail(EPERM); }
int px_symlinkat(const char *target, int dir, const char *path) { (void) target, (void) dir, (void) path; return fail(EPERM); }
int px_symlink(const char *target, const char *path) { return px_symlinkat(target, PX_AT_FDCWD, path); }

static NTSTATUS delete_handle(HANDLE handle) {
    IO_STATUS_BLOCK io;
    ULONG flags = 1 | 2 | 0x10;     // DELETE, POSIX_SEMANTICS: the name goes at once; IGNORE_READONLY_ATTRIBUTE
    NTSTATUS status = NtSetInformationFile(handle, &io, &flags, sizeof(flags), FileDispositionInformationEx_);
    if (status == STATUS_INVALID_PARAMETER || status == STATUS_NOT_SUPPORTED || status == STATUS_INVALID_INFO_CLASS || status == STATUS_INVALID_DEVICE_REQUEST) {
        BOOLEAN yes = TRUE;         // FAT
        status = NtSetInformationFile(handle, &io, &yes, sizeof(yes), FileDispositionInformation_);
    }
    return status;
}
int px_unlinkat(int dir, const char *path, int flags) {
    struct nt_name n;
    if (name_set(&n, dir, path, false) < 0)
        return -1;
    bool folder = flags & PX_AT_REMOVEDIR;
    HANDLE handle = open_name(&n, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT | (folder ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE));
    name_free(&n);
    if (handle == NULL)
        return -1;
    NTSTATUS status = delete_handle(handle);
    CloseHandle(handle);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
int px_unlink(const char *path) { return px_unlinkat(PX_AT_FDCWD, path, 0); }
int px_rmdir(const char *path) { return px_unlinkat(PX_AT_FDCWD, path, PX_AT_REMOVEDIR); }

// Final path of a handle, "\??\C:\x". Length, or 0.
static DWORD path_of(HANDLE handle, WCHAR *out) {
    DWORD n = GetFinalPathNameByHandleW(handle, out, NAME_ROOM - 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= NAME_ROOM - 1)
        return 0;
    if (n > 4 && out[0] == '\\' && out[1] == '\\' && out[2] == '?')
        out[1] = '?';
    return n;
}

// Windows does not rename a folder while something in it is open. Whatever this process has open in
// there is closed for the moment of the rename, and opened again under its new name: descriptors here
// keep their own offsets, so nobody can tell.
struct moved { struct nt_ofd *ofd; struct moved *next; WCHAR *rest; uint64_t ino; bool closed; };
struct moving { const WCHAR *from; DWORD from_len; WCHAR *path; struct moved *list; };
static uint64_t inode_of(HANDLE handle) {
    stat_info info = {0};
    IO_STATUS_BLOCK io;
    NtQueryInformationFile(handle, &io, &info, sizeof(info), FileStatInformation_);
    return (uint64_t) info.FileId.QuadPart;
}
static void collect_moved(struct nt_ofd *ofd, void *context) {
    struct moving *m = context;
    if (ofd->kind != NT_FILE && ofd->kind != NT_DIR)
        return;
    for (struct moved *each = m->list; each != NULL; each = each->next)
        if (each->ofd == ofd)
            return;     // dup()
    AcquireSRWLockShared(&ofd->io);
    DWORD n = path_of(ofd->handle, m->path);
    ReleaseSRWLockShared(&ofd->io);
    if (n <= m->from_len || memcmp(m->path, m->from, m->from_len * sizeof(WCHAR)) != 0 || m->path[m->from_len] != '\\')
        return;
    struct moved *moved = calloc(1, sizeof(*moved));
    moved->rest = _wcsdup(m->path + m->from_len);
    InterlockedIncrement(&ofd->refs);
    moved->ofd = ofd;
    moved->next = m->list;
    m->list = moved;
}

static NTSTATUS rename_handle(HANDLE handle, struct nt_name *to, bool link) {
    // Never less than the structure with its padding: a name of one letter would be refused.
    size_t size = offsetof(rename_info, FileName) + to->string.Length;
    if (size < sizeof(rename_info))
        size = sizeof(rename_info);
    rename_info *info = calloc(1, size + sizeof(WCHAR));
    // REPLACE_IF_EXISTS, POSIX_SEMANTICS (the target may be open), IGNORE_READONLY_ATTRIBUTE
    *info = (rename_info) {.Flags = link ? 0 : 1 | 2 | 0x40, .RootDirectory = to->root, .FileNameLength = to->string.Length};
    memcpy(info->FileName, to->string.Buffer, to->string.Length);
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtSetInformationFile(handle, &io, info, (ULONG) size, link ? FileLinkInformation_ : FileRenameInformationEx_);
    if (!link && (status == STATUS_INVALID_PARAMETER || status == STATUS_NOT_SUPPORTED || status == STATUS_INVALID_INFO_CLASS || status == STATUS_INVALID_DEVICE_REQUEST)) {
        info->Flags = 1;        // FAT: ReplaceIfExists
        status = NtSetInformationFile(handle, &io, info, (ULONG) size, FileRenameInformation_);
    }
    free(info);
    return status;
}

static SRWLOCK folder_rename_lock = SRWLOCK_INIT;
static NTSTATUS rename_folder_in_use(HANDLE handle, struct nt_name *to) {
    WCHAR *from = malloc(NAME_ROOM * sizeof(WCHAR)), *path = malloc(NAME_ROOM * sizeof(WCHAR));
    struct moving m = {.from = from, .path = path};
    NTSTATUS status = STATUS_ACCESS_DENIED;
    AcquireSRWLockExclusive(&folder_rename_lock);
    m.from_len = path_of(handle, from);
    if (m.from_len != 0)
        nt_each_ofd(collect_moved, &m);
    for (struct moved *each = m.list; each != NULL; each = each->next) {
        AcquireSRWLockExclusive(&each->ofd->io);
        each->ino = inode_of(each->ofd->handle);
        CloseHandle(each->ofd->handle);
        each->closed = true;
    }
    // Others look at new files too, for a moment: virus scanners, the search index.
    for (int attempt = 0; attempt < 6; attempt++) {
        status = rename_handle(handle, to, false);
        if (status != STATUS_ACCESS_DENIED && status != STATUS_SHARING_VIOLATION)
            break;
        Sleep(1u << attempt);
    }
    DWORD len = path_of(handle, path);
    while (m.list != NULL) {
        struct moved *each = m.list;
        m.list = each->next;
        _snwprintf(path + len, NAME_ROOM - len, L"%ls", each->rest);
        struct nt_name n = {0};
        n.string.Buffer = path;
        n.string.Length = n.string.MaximumLength = (USHORT) (wcslen(path) * sizeof(WCHAR));
        InitializeObjectAttributes(&n.attributes, &n.string, 0, NULL, NULL);
        each->ofd->handle = open_name(&n, access_for(each->ofd->flags), FILE_OPEN, 0);
        if (each->ofd->handle == NULL || inode_of(each->ofd->handle) != each->ino)
            fprintf(stderr, "platform/nt: lost an open file while its folder was renamed\n");
        ReleaseSRWLockExclusive(&each->ofd->io);
        nt_put(each->ofd);
        free(each->rest);
        free(each);
    }
    ReleaseSRWLockExclusive(&folder_rename_lock);
    free(from);
    free(path);
    return status;
}

static bool is_folder(HANDLE handle) {
    stat_info info = {0};
    IO_STATUS_BLOCK io;
    NtQueryInformationFile(handle, &io, &info, sizeof(info), FileStatInformation_);
    return info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY;
}

int px_renameat(int from_dir, const char *from, int to_dir, const char *to) {
    struct nt_name a, b;
    if (name_set(&a, from_dir, from, false) < 0)
        return -1;
    HANDLE handle = open_name(&a, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT);
    if (handle == NULL || name_set(&b, to_dir, to, true) < 0) {
        name_free(&a);
        if (handle != NULL)
            CloseHandle(handle);
        return -1;
    }
    bool folder = is_folder(handle);
    HANDLE target = open_name(&b, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT);
    NTSTATUS status = STATUS_SUCCESS;
    if (target != NULL) {
        bool target_folder = is_folder(target), same = inode_of(target) == inode_of(handle);
        CloseHandle(target);
        // Two names of one file: nothing to do. (Another spelling of the same name is a rename.)
        if (same && (from_dir != to_dir || a.string.Length != b.string.Length || _wcsnicmp(a.string.Buffer, b.string.Buffer, a.string.Length / sizeof(WCHAR)) != 0))
            goto done;
        if (!same && folder != target_folder)
            status = folder ? STATUS_NOT_A_DIRECTORY : STATUS_FILE_IS_A_DIRECTORY;
    }
    if (NT_SUCCESS(status)) {
        status = rename_handle(handle, &b, false);
        if (folder && (status == STATUS_ACCESS_DENIED || status == STATUS_SHARING_VIOLATION))
            status = rename_folder_in_use(handle, &b);
        else if (status == STATUS_ACCESS_DENIED || status == STATUS_SHARING_VIOLATION) {
            for (int attempt = 0; attempt < 6 && (status == STATUS_ACCESS_DENIED || status == STATUS_SHARING_VIOLATION); attempt++) {
                Sleep(1u << attempt);
                status = rename_handle(handle, &b, false);
            }
        }
    }
done:
    name_free(&a);
    name_free(&b);
    CloseHandle(handle);
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
int px_rename(const char *from, const char *to) { return px_renameat(PX_AT_FDCWD, from, PX_AT_FDCWD, to); }

int px_linkat(int from_dir, const char *from, int to_dir, const char *to, int flags) {
    (void) flags;
    struct nt_name a, b;
    if (name_set(&a, from_dir, from, false) < 0)
        return -1;
    HANDLE handle = open_name(&a, FILE_WRITE_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT | FILE_NON_DIRECTORY_FILE);
    name_free(&a);
    if (handle == NULL) {
        if (errno == EISDIR)
            errno = EPERM;
        return -1;
    }
    if (name_set(&b, to_dir, to, true) < 0) {
        CloseHandle(handle);
        return -1;
    }
    NTSTATUS status = rename_handle(handle, &b, true);
    name_free(&b);
    CloseHandle(handle);
    if (status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED)
        return fail(EPERM);     // FAT, as on Linux
    return NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
int px_link(const char *from, const char *to) { return px_linkat(PX_AT_FDCWD, from, PX_AT_FDCWD, to, 0); }

// Paths

int px_fd_path(int fd, char *buf, size_t size) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = -1;
    if (ofd->kind == NT_FILE || ofd->kind == NT_DIR) {
        WCHAR *path = malloc(NAME_ROOM * sizeof(WCHAR));
        AcquireSRWLockShared(&ofd->io);
        DWORD n = path_of(ofd->handle, path);
        ReleaseSRWLockShared(&ofd->io);
        if (n > 4) {
            const WCHAR *start = path + 4;
            if (wcsncmp(start, L"UNC\\", 4) == 0)
                start += 2, path[6] = '\\';      // \\server\share
            for (WCHAR *c = (WCHAR *) start; *c; c++)
                if (*c == '\\')
                    *c = '/';
            int got = nt_utf8(start, (int) wcslen(start), buf, size);
            result = got < 0 ? fail(ENAMETOOLONG) : 0;
            if (got > 3 && buf[got - 1] == '/')
                buf[got - 1] = '\0';
        } else {
            errno = ENOENT;
        }
        free(path);
    } else {
        errno = EINVAL;
    }
    nt_put(ofd);
    return result;
}

ssize_t px_readlinkat(int dir, const char *path, char *buf, size_t size) {
    int fd;
    if (sscanf(path, "/proc/self/fd/%d", &fd) == 1) {
        char *whole = malloc(NAME_ROOM * 3);
        ssize_t n = px_fd_path(fd, whole, NAME_ROOM * 3);
        if (n == 0) {
            size_t len = strlen(whole);
            n = (ssize_t) (len < size ? len : size);
            memcpy(buf, whole, (size_t) n);
        }
        free(whole);
        return n;
    }
    struct px_stat st;
    if (px_fstatat(dir, path, &st, PX_AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    return fail(EINVAL);        // a link made by another program is not followed by name either
}
ssize_t px_readlink(const char *path, char *buf, size_t size) { return px_readlinkat(PX_AT_FDCWD, path, buf, size); }

char *px_realpath(const char *path, char *out) {
    int fd = px_open(path, PX_O_RDONLY);
    if (fd < 0)
        return NULL;
    char *whole = out != NULL ? out : malloc(NAME_ROOM * 3);
    int result = px_fd_path(fd, whole, out != NULL ? 4096 : NAME_ROOM * 3);
    px_close(fd);
    if (result < 0 && out == NULL)
        free(whole);
    return result < 0 ? NULL : whole;
}

int px_chdir(const char *path) {
    int fd = px_open(path, PX_O_RDONLY | PX_O_DIRECTORY);
    int result = fd < 0 ? -1 : px_fchdir(fd);
    if (fd >= 0)
        px_close(fd);
    return result;
}
int px_fchdir(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    WCHAR *path = malloc(NAME_ROOM * sizeof(WCHAR));
    AcquireSRWLockShared(&ofd->io);
    DWORD n = ofd->kind == NT_DIR ? path_of(ofd->handle, path) : 0;
    ReleaseSRWLockShared(&ofd->io);
    if (n != 0)
        path[1] = '\\';     // "\\?\"
    BOOL ok = n != 0 && SetCurrentDirectoryW(path);
    free(path);
    nt_put(ofd);
    return ok ? 0 : fail(ENOTDIR);
}
char *px_getcwd(char *buf, size_t size) {
    int fd = px_open(".", PX_O_RDONLY);
    if (fd < 0)
        return NULL;
    int result = px_fd_path(fd, buf, size);
    px_close(fd);
    return result < 0 ? NULL : buf;
}

wchar_t *px_wide_path(const char *path) {
    WCHAR *wide = malloc(NAME_ROOM * sizeof(WCHAR));
    if (wide == NULL || host_path(path, wide, NAME_ROOM) != 0) {
        free(wide);
        return NULL;
    }
    wide[1] = '\\';     // \\?\ to the C library
    return wide;
}

FILE *px_fopen(const char *path, const char *mode) {
    WCHAR *wide = malloc(NAME_ROOM * sizeof(WCHAR)), wide_mode[16];
    FILE *file = NULL;
    if (host_path(path, wide, NAME_ROOM) == 0) {
        wide[1] = '\\';     // \\?\ to the C library
        int n = 0;
        bool binary = strchr(mode, 'b') != NULL;
        for (; mode[n] != '\0' && n < 12; n++)
            wide_mode[n] = (WCHAR) mode[n];
        if (!binary)
            wide_mode[n++] = 'b';
        wide_mode[n] = 0;
        file = _wfopen(wide, wide_mode);
    }
    free(wide);
    return file;
}

// Reading folders: all of it at the first read, so that a position is a number, and removing
// what was read does not make it skip.
struct px_dir {
    int fd;
    char *entries;          // struct px_dirent, each cut after its name, 8-byte aligned
    size_t *at;
    size_t count, pos;
    bool read;
    struct px_dirent entry;
};
px_DIR *px_fdopendir(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return NULL;
    bool folder = ofd->kind == NT_DIR;
    nt_put(ofd);
    if (!folder) {
        errno = ENOTDIR;
        return NULL;
    }
    px_DIR *dir = calloc(1, sizeof(*dir));
    dir->fd = fd;
    return dir;
}
px_DIR *px_opendir(const char *path) {
    int fd = px_open(path, PX_O_RDONLY | PX_O_DIRECTORY);
    return fd < 0 ? NULL : px_fdopendir(fd);
}
int px_closedir(px_DIR *dir) {
    int result = px_close(dir->fd);
    free(dir->entries);
    free(dir->at);
    free(dir);
    return result;
}
int px_dirfd(px_DIR *dir) { return dir->fd; }

static int dir_fill(px_DIR *dir) {
    struct nt_ofd *ofd = nt_get(dir->fd);
    if (ofd == NULL)
        return -1;
    size_t buf_size = 64 * 1024, used = 0, room = 0, at_room = 0;
    char *buf = malloc(buf_size);
    dir->count = 0;
    BOOLEAN restart = TRUE;
    NTSTATUS status;
    AcquireSRWLockExclusive(&ofd->offset_lock);     // the position in it is the handle's
    AcquireSRWLockShared(&ofd->io);
    for (;;) {
        IO_STATUS_BLOCK io = {0};
        status = NtQueryDirectoryFile(ofd->handle, NULL, NULL, NULL, &io, buf, (ULONG) buf_size, FileIdFullDirectoryInformation_, FALSE, NULL, restart);
        if (!NT_SUCCESS(status) || io.Information == 0)
            break;
        restart = FALSE;
        for (dir_info *info = (dir_info *) buf;; info = (dir_info *) ((char *) info + info->NextEntryOffset)) {
            struct px_dirent entry;
            entry.d_ino = (uint64_t) info->FileId.QuadPart;
            entry.d_type = info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? 4 : 8;
            int len = nt_utf8(info->FileName, (int) (info->FileNameLength / sizeof(WCHAR)), entry.d_name, sizeof(entry.d_name) - 0);
            if (len < 0)    // 255 units of three bytes: five more are asked for than there are
                len = WideCharToMultiByte(CP_UTF8, 0, info->FileName, (int) (info->FileNameLength / sizeof(WCHAR)), entry.d_name, sizeof(entry.d_name) - 1, NULL, NULL);
            entry.d_name[len] = '\0';
            size_t size = (offsetof(struct px_dirent, d_name) + (size_t) len + 1 + 7) & ~7ull;
            if (used + size > room)
                dir->entries = realloc(dir->entries, room = room * 2 + size + 4096);
            if (dir->count == at_room)
                dir->at = realloc(dir->at, (at_room = at_room * 2 + 64) * sizeof(*dir->at));
            memcpy(dir->entries + used, &entry, size);
            dir->at[dir->count++] = used;
            used += size;
            if (info->NextEntryOffset == 0)
                break;
        }
    }
    ReleaseSRWLockShared(&ofd->io);
    ReleaseSRWLockExclusive(&ofd->offset_lock);
    nt_put(ofd);
    free(buf);
    dir->read = true;
    return status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE || NT_SUCCESS(status) ? 0 : fail(nt_errno(status));
}
struct px_dirent *px_readdir(px_DIR *dir) {
    if (!dir->read && dir_fill(dir) < 0)
        return NULL;
    if (dir->pos >= dir->count)
        return NULL;
    struct px_dirent *entry = (struct px_dirent *) (dir->entries + dir->at[dir->pos++]);
    dir->entry.d_ino = entry->d_ino;
    dir->entry.d_type = entry->d_type;
    strcpy(dir->entry.d_name, entry->d_name);
    return &dir->entry;
}
long px_telldir(px_DIR *dir) { return (long) dir->pos; }
void px_rewinddir(px_DIR *dir) { px_seekdir(dir, 0); }
void px_seekdir(px_DIR *dir, long pos) {
    dir->pos = (size_t) pos;
    if (pos == 0)
        dir->read = false;      // rewound: what is there now
}

// flock(): between the programs of this process, which are all of ish's guests.
static SRWLOCK flocks_lock = SRWLOCK_INIT;
static struct nt_ofd *flocks;       // those that have one
static struct nt_waitq flocks_waiting;
static void unlock_file(struct nt_ofd *ofd) {
    if (ofd->flocked == 0)
        return;
    AcquireSRWLockExclusive(&flocks_lock);
    for (struct nt_ofd **at = &flocks; *at != NULL; at = &(*at)->flock_next) {
        if (*at == ofd) {
            *at = ofd->flock_next;
            break;
        }
    }
    ofd->flocked = 0;
    ReleaseSRWLockExclusive(&flocks_lock);
    nt_waitq_wake(&flocks_waiting);
}
int px_flock(int fd, int op) {
    // One of the three and nothing else. A lock that is none of them would be
    // in the list without being taken out of it when the file is closed.
    if ((op & ~4) != 1 && (op & ~4) != 2 && (op & ~4) != 8)
        return fail(EINVAL);
    struct px_stat st;
    if (px_fstat(fd, &st) < 0)
        return -1;
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = 0, want = op & 3;
    if (op & 8) {
        unlock_file(ofd);
    } else {
        struct px_thread *self = nt_self();
        struct nt_waiter waiter;
        unlock_file(ofd);       // converting a lock is not atomic on Linux either
        nt_waitq_add(&flocks_waiting, &waiter, self);
        for (;;) {
            AcquireSRWLockExclusive(&flocks_lock);
            bool free = true;
            for (struct nt_ofd *each = flocks; each != NULL; each = each->flock_next)
                if (each != ofd && each->flock_ino == st.st_ino && each->flock_dev == st.st_dev && (want == 2 || each->flocked == 2))
                    free = false;
            if (free && ofd->flocked == 0) {
                ofd->flock_next = flocks;
                flocks = ofd;
                ofd->flock_dev = st.st_dev;
                ofd->flock_ino = st.st_ino;
                ofd->flocked = want;
            }
            ReleaseSRWLockExclusive(&flocks_lock);
            if (free)
                break;
            if (op & 4) {
                result = fail(EAGAIN);
                break;
            }
            nt_wait(self, NULL, -1);
            if (nt_interrupted(self)) {
                result = -1;
                break;
            }
        }
        nt_waitq_remove(&flocks_waiting, &waiter);
    }
    nt_put(ofd);
    return result;
}

// The process's own input and output, made by whoever started it.

ssize_t nt_foreign_read(struct nt_ofd *ofd, void *buf, size_t size) {
    struct px_thread *self = nt_self();
    if (GetFileType(ofd->handle) == FILE_TYPE_PIPE && (ofd->flags & PX_O_NONBLOCK)) {
        DWORD available = 0;
        if (PeekNamedPipe(ofd->handle, NULL, 0, NULL, &available, NULL) && available == 0)
            return fail(EAGAIN);
    }
    nt_touch(buf, size, true);
    DWORD got = 0;
    self->in_sync_io = 1;       // a signal cancels the read
    BOOL ok = nt_interrupted(self) ? (SetLastError(ERROR_OPERATION_ABORTED), FALSE) : ReadFile(ofd->handle, buf, (DWORD) (size > 1 << 30 ? 1 << 30 : size), &got, NULL);
    DWORD error = GetLastError();
    self->in_sync_io = 0;
    if (ok)
        return got;
    if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF)
        return 0;
    nt_interrupted(self);
    return fail(nt_errno_win(error));
}
ssize_t nt_foreign_write(struct nt_ofd *ofd, const void *buf, size_t size) {
    nt_touch(buf, size, false);
    DWORD done = 0;
    if (!WriteFile(ofd->handle, buf, (DWORD) (size > 1 << 30 ? 1 << 30 : size), &done, NULL))
        return fail(nt_errno_win(GetLastError()));
    return done;
}
int nt_foreign_ready(struct nt_ofd *ofd) {
    if ((ofd->flags & PX_O_ACCMODE) != PX_O_RDONLY)
        return PX_POLLOUT;
    DWORD available = 0;
    if (GetFileType(ofd->handle) != FILE_TYPE_PIPE)
        return WaitForSingleObject(ofd->handle, 0) == WAIT_OBJECT_0 ? PX_POLLIN : 0;
    if (!PeekNamedPipe(ofd->handle, NULL, 0, NULL, &available, NULL))
        return PX_POLLHUP;
    return available != 0 ? PX_POLLIN : 0;
}

// By kind of descriptor

ssize_t px_readv(int fd, const struct px_iovec *iov, int count) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    ssize_t n = 0;
    if (ofd->kind == NT_STREAM) {
        n = nt_stream_read(ofd, iov, (size_t) count, 0, NULL);
    } else if (ofd->kind == NT_SOCKET) {
        struct px_msghdr msg = {.msg_iov = (struct px_iovec *) iov, .msg_iovlen = (size_t) count};
        n = nt_socket_receive(ofd, &msg, 0);
    } else if (ofd->kind == NT_EPOLL) {
        n = fail(EINVAL);
    } else {
        for (int i = 0; i < count; i++) {
            if (iov[i].iov_len == 0)
                continue;
            ssize_t got = ofd->kind == NT_FOREIGN ? nt_foreign_read(ofd, iov[i].iov_base, iov[i].iov_len) : nt_file_read(ofd, iov[i].iov_base, iov[i].iov_len, -1);
            if (got < 0) {
                n = n > 0 ? n : -1;
                break;
            }
            n += got;
            if ((size_t) got < iov[i].iov_len)
                break;
        }
    }
    nt_put(ofd);
    return n;
}
ssize_t px_writev(int fd, const struct px_iovec *iov, int count) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    ssize_t n = 0;
    if (ofd->kind == NT_STREAM) {
        n = nt_stream_write(ofd, iov, (size_t) count, 0, NULL, 0, NULL);
    } else if (ofd->kind == NT_SOCKET) {
        struct px_msghdr msg = {.msg_iov = (struct px_iovec *) iov, .msg_iovlen = (size_t) count};
        n = nt_socket_send(ofd, &msg, 0);
    } else if (ofd->kind == NT_EPOLL) {
        n = fail(EINVAL);
    } else {
        for (int i = 0; i < count; i++) {
            if (iov[i].iov_len == 0)
                continue;
            ssize_t done = ofd->kind == NT_FOREIGN ? nt_foreign_write(ofd, iov[i].iov_base, iov[i].iov_len) : nt_file_write(ofd, iov[i].iov_base, iov[i].iov_len, -1);
            if (done < 0) {
                n = n > 0 ? n : -1;
                break;
            }
            n += done;
            if ((size_t) done < iov[i].iov_len)
                break;
        }
    }
    nt_put(ofd);
    return n;
}
ssize_t px_read(int fd, void *buf, size_t size) { struct px_iovec iov = {buf, size}; return px_readv(fd, &iov, 1); }
ssize_t px_write(int fd, const void *buf, size_t size) { struct px_iovec iov = {(void *) buf, size}; return px_writev(fd, &iov, 1); }
ssize_t px_pread(int fd, void *buf, size_t size, int64_t off) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    ssize_t n = ofd->kind != NT_FILE && ofd->kind != NT_DIR ? fail(ESPIPE) : off < 0 ? fail(EINVAL) : nt_file_read(ofd, buf, size, off);
    nt_put(ofd);
    return n;
}
ssize_t px_pwrite(int fd, const void *buf, size_t size, int64_t off) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    ssize_t n = ofd->kind != NT_FILE && ofd->kind != NT_DIR ? fail(ESPIPE) : off < 0 ? fail(EINVAL) : nt_file_write(ofd, buf, size, off);
    nt_put(ofd);
    return n;
}
int px_isatty(int fd) { (void) fd; errno = ENOTTY; return 0; }

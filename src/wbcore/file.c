/* file.c - NT file objects: create/open, read/write, information,
 * directory enumeration, volumes.
 *
 * A File object wraps a Unix fd plus the Unix path. Synchronous I/O only
 * (the file pointer is the fd offset). Not yet: share modes (all opens
 * succeed together), byte-range locks, oplocks, alternate data streams,
 * short (8.3) names, asynchronous I/O and APC completion.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define _GNU_SOURCE
#include "wbcore.h"
#include "wb/fileinfo.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

NTSTATUS wb_errno_to_status(int err)
{
    switch (err) {
    case ENOENT:       return STATUS_OBJECT_NAME_NOT_FOUND;
    case ENOTDIR:      return STATUS_OBJECT_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:        return STATUS_ACCESS_DENIED;
    case EEXIST:       return STATUS_OBJECT_NAME_COLLISION;
    case ENOTEMPTY:    return STATUS_DIRECTORY_NOT_EMPTY;
    case EISDIR:       return STATUS_FILE_IS_A_DIRECTORY;
    case EROFS:        return STATUS_MEDIA_WRITE_PROTECTED;
    case EXDEV:        return STATUS_NOT_SAME_DEVICE;
    case EMFILE:
    case ENFILE:       return STATUS_TOO_MANY_OPENED_FILES;
    case ENAMETOOLONG: return STATUS_OBJECT_NAME_INVALID;
    case EBADF:        return STATUS_INVALID_HANDLE;
    case EFAULT:       return STATUS_ACCESS_VIOLATION;
    case EINVAL:       return STATUS_INVALID_PARAMETER;
    case ENOMEM:       return STATUS_NO_MEMORY;
    case EPIPE:        return STATUS_PIPE_BROKEN;
    case ENOSPC:       return STATUS_DISK_FULL;
    default:           return STATUS_UNSUCCESSFUL;
    }
}

static wb_object *new_file(int fd, int owns, const char *path)
{
    wb_object *o = wb_obj_new(WB_OBJ_FILE);
    if (!o) return NULL;
    o->u.file.fd = fd;
    o->u.file.owns_fd = owns;
    o->u.file.path = path ? strdup(path) : NULL;
    o->u.file.sync_io = 1;                  /* std streams, CreatePipe: synchronous, as on Windows */
    struct stat st;
    if (fstat(fd, &st) == 0) {
        o->u.file.is_dir = S_ISDIR(st.st_mode);
        o->u.file.is_pipe = S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode);
    }
    return o;
}

NTSTATUS wb_file_from_fd(int fd, int owns_fd, HANDLE *out)
{
    wb_object *o = new_file(fd, owns_fd, NULL);
    if (!o) return STATUS_NO_MEMORY;
    NTSTATUS st = wb_handle_alloc(o, out);
    wb_obj_release(o);
    return st;
}

static void free_listing(wb_object *o)
{
    for (size_t i = 0; i < o->u.file.nnames; i++) free(o->u.file.names[i]);
    free(o->u.file.names);
    o->u.file.names = NULL;
    o->u.file.nnames = o->u.file.pos = 0;
}

void wb_file_destroy(wb_object *o)
{
    if (o->u.file.sock) wb_sock_destroy(o);          /* cancels pending operations, closes the socket */
    if (o->u.file.cport) wb_obj_release(o->u.file.cport);
    if (o->u.file.owns_fd) close(o->u.file.fd);
    if (o->u.file.delete_on_close && o->u.file.path) {
        if (o->u.file.is_dir) rmdir(o->u.file.path);
        else unlink(o->u.file.path);
    }
    free_listing(o);
    free(o->u.file.mask);
    free(o->u.file.rem);
    free(o->u.file.path);
    free(o->u.file.pname);
}

/* ------------------------------------------------------------------ */
/* time / attributes                                                   */

void wb_unix_time_to_nt(const struct timespec *ts, LARGE_INTEGER *out)
{
    out->QuadPart = (int64_t)ts->tv_sec * 10000000 + ts->tv_nsec / 100 + WIN_EPOCH_DIFF;
}

static void nt_time_to_unix(const LARGE_INTEGER *t, struct timespec *ts)
{
    int64_t v = t->QuadPart - WIN_EPOCH_DIFF;
    ts->tv_sec = v / 10000000;
    ts->tv_nsec = (v % 10000000) * 100;
    if (ts->tv_nsec < 0) { ts->tv_nsec += 1000000000; ts->tv_sec--; }
}

typedef struct {
    LARGE_INTEGER create, access, write, change;
    int64_t size, alloc;
    uint64_t ino;
    uint32_t nlink;
    ULONG attrs;
    int is_dir;
} finfo;

static void finfo_from_statx(const struct statx *sx, finfo *f)
{
    struct timespec t;
    t.tv_sec = sx->stx_atime.tv_sec; t.tv_nsec = sx->stx_atime.tv_nsec; wb_unix_time_to_nt(&t, &f->access);
    t.tv_sec = sx->stx_mtime.tv_sec; t.tv_nsec = sx->stx_mtime.tv_nsec; wb_unix_time_to_nt(&t, &f->write);
    t.tv_sec = sx->stx_ctime.tv_sec; t.tv_nsec = sx->stx_ctime.tv_nsec; wb_unix_time_to_nt(&t, &f->change);
    if (sx->stx_mask & STATX_BTIME) { t.tv_sec = sx->stx_btime.tv_sec; t.tv_nsec = sx->stx_btime.tv_nsec; wb_unix_time_to_nt(&t, &f->create); }
    else f->create = f->write;
    f->is_dir = S_ISDIR(sx->stx_mode);
    f->size = f->is_dir ? 0 : (int64_t)sx->stx_size;
    f->alloc = f->is_dir ? 0 : (int64_t)sx->stx_blocks * 512;
    f->ino = sx->stx_ino;
    f->nlink = sx->stx_nlink;
    f->attrs = f->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    if (!(sx->stx_mode & S_IWUSR)) f->attrs |= FILE_ATTRIBUTE_READONLY;
}

static int stat_fd(int fd, finfo *f)
{
    struct statx sx;
    if (statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return -1;
    finfo_from_statx(&sx, f);
    return 0;
}

static int stat_path(const char *path, finfo *f)
{
    struct statx sx;
    if (statx(AT_FDCWD, path, 0, STATX_BASIC_STATS | STATX_BTIME, &sx) != 0) return -1;
    finfo_from_statx(&sx, f);
    return 0;
}

static void fill_basic(const finfo *f, FILE_BASIC_INFORMATION *b)
{
    b->CreationTime = f->create; b->LastAccessTime = f->access;
    b->LastWriteTime = f->write; b->ChangeTime = f->change;
    b->FileAttributes = f->attrs;
    b->_pad = 0;
}

static void fill_network(const finfo *f, FILE_NETWORK_OPEN_INFORMATION *n)
{
    n->CreationTime = f->create; n->LastAccessTime = f->access;
    n->LastWriteTime = f->write; n->ChangeTime = f->change;
    n->AllocationSize.QuadPart = f->alloc;
    n->EndOfFile.QuadPart = f->size;
    n->FileAttributes = f->attrs;
    n->_pad = 0;
}

/* ------------------------------------------------------------------ */
/* create / open                                                       */

static NTSTATUS create_file(PHANDLE out, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, PIO_STATUS_BLOCK iosb,
                            ULONG attrs, ULONG disposition, ULONG options)
{
    if (!out || !iosb) return STATUS_ACCESS_VIOLATION;
    if (disposition > FILE_OVERWRITE_IF) return STATUS_INVALID_PARAMETER;
    if (wb_pipe_is_path(oa)) return wb_pipe_open(out, oa, iosb);    /* \??\pipe\name */
    if (wb_sock_is_path(oa)) return wb_sock_open(out, oa, iosb);    /* \Device\Afd: a socket */
    char path[PATH_MAX];
    NTSTATUS st = wb_nt_path_to_unix(oa, path, sizeof path);
    if (!NT_SUCCESS(st)) return st;

    struct stat sb;
    int exists = stat(path, &sb) == 0;
    int is_dir = exists && S_ISDIR(sb.st_mode);
    ULONG info;

    if (options & FILE_DIRECTORY_FILE) {
        if (exists && !is_dir) return STATUS_NOT_A_DIRECTORY;
        if (!exists) {
            if (disposition != FILE_CREATE && disposition != FILE_OPEN_IF) return STATUS_OBJECT_NAME_NOT_FOUND;
            if (mkdir(path, 0777) != 0) return wb_errno_to_status(errno);
            info = FILE_CREATED;
        } else {
            if (disposition == FILE_CREATE) return STATUS_OBJECT_NAME_COLLISION;
            info = FILE_OPENED;
        }
        int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return wb_errno_to_status(errno);
        wb_object *o = new_file(fd, 1, path);
        if (!o) { close(fd); return STATUS_NO_MEMORY; }
        o->u.file.delete_on_close = (options & FILE_DELETE_ON_CLOSE) != 0;
        st = wb_handle_alloc(o, out);
        wb_obj_release(o);
        if (!NT_SUCCESS(st)) return st;
        iosb->u.Status = STATUS_SUCCESS;
        iosb->Information = info;
        return STATUS_SUCCESS;
    }

    if (is_dir && (options & FILE_NON_DIRECTORY_FILE)) return STATUS_FILE_IS_A_DIRECTORY;

    int rd = (access & (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL | FILE_EXECUTE | GENERIC_EXECUTE)) != 0;
    int wr = (access & (FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE | GENERIC_ALL)) != 0;
    int flags = O_CLOEXEC | (wr ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY);

    switch (disposition) {
    case FILE_OPEN:
        if (!exists) return STATUS_OBJECT_NAME_NOT_FOUND;
        info = FILE_OPENED;
        break;
    case FILE_CREATE:
        if (exists) return STATUS_OBJECT_NAME_COLLISION;
        flags |= O_CREAT | O_EXCL;
        info = FILE_CREATED;
        break;
    case FILE_OPEN_IF:
        flags |= O_CREAT;
        info = exists ? FILE_OPENED : FILE_CREATED;
        break;
    case FILE_OVERWRITE:
        if (!exists) return STATUS_OBJECT_NAME_NOT_FOUND;
        flags |= O_TRUNC;
        info = FILE_OVERWRITTEN;
        break;
    default:                                          /* FILE_SUPERSEDE, FILE_OVERWRITE_IF */
        flags |= O_CREAT | O_TRUNC;
        info = exists ? (disposition == FILE_SUPERSEDE ? FILE_SUPERSEDED : FILE_OVERWRITTEN) : FILE_CREATED;
        break;
    }
    if (is_dir) flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;   /* opening a directory without the option */
    if ((flags & O_TRUNC) && !(flags & (O_WRONLY | O_RDWR))) flags = (flags & ~O_RDONLY) | O_RDWR;

    mode_t mode = (attrs & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
    int fd = open(path, flags, mode);
    if (fd < 0 && errno == EACCES && !wr && !rd) fd = open(path, O_PATH | O_CLOEXEC);  /* attributes-only access */
    if (fd < 0) return wb_errno_to_status(errno);

    wb_object *o = new_file(fd, 1, path);
    if (!o) { close(fd); return STATUS_NO_MEMORY; }
    o->u.file.append = (access & FILE_APPEND_DATA) && !(access & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL));
    o->u.file.delete_on_close = (options & FILE_DELETE_ON_CLOSE) != 0;
    st = wb_handle_alloc(o, out);
    wb_obj_release(o);
    if (!NT_SUCCESS(st)) return st;
    iosb->u.Status = STATUS_SUCCESS;
    iosb->Information = info;
    return STATUS_SUCCESS;
}

/* FileModeInformation and overlapped I/O follow the open options */
static NTSTATUS set_sync(NTSTATUS st, HANDLE h, ULONG options)
{
    if (!NT_SUCCESS(st)) return st;
    NTSTATUS s;
    wb_object *o = wb_handle_ref(h, WB_OBJ_FILE, &s);
    if (o) { o->u.file.sync_io = (options & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) != 0; wb_obj_release(o); }
    return st;
}

NTSTATUS wb_NtCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
                         PIO_STATUS_BLOCK IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes,
                         ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength)
{
    (void)AllocationSize; (void)ShareAccess; (void)EaBuffer; (void)EaLength;
    NTSTATUS st = create_file(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, FileAttributes,
                              CreateDisposition, CreateOptions);
    return wb_handle_apply_oa(set_sync(st, FileHandle ? *FileHandle : NULL, CreateOptions), FileHandle, ObjectAttributes);
}

NTSTATUS wb_NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
                       PIO_STATUS_BLOCK IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions)
{
    (void)ShareAccess;
    NTSTATUS st = create_file(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, 0, FILE_OPEN, OpenOptions);
    return wb_handle_apply_oa(set_sync(st, FileHandle ? *FileHandle : NULL, OpenOptions), FileHandle, ObjectAttributes);
}

/* ------------------------------------------------------------------ */
/* read / write                                                        */

#define FILE_WRITE_TO_END_OF_FILE      (-1LL)   /* {0xFFFFFFFF, -1} */
#define FILE_USE_FILE_POINTER_POSITION (-2LL)   /* {0xFFFFFFFE, -1} */

/* The event of an I/O, referenced, and reset as the I/O starts (Windows does). */
static NTSTATUS io_event(HANDLE event, wb_object **out)
{
    *out = NULL;
    if (!event) return STATUS_SUCCESS;
    NTSTATUS st;
    wb_object *ev = wb_handle_ref(event, WB_OBJ_EVENT, &st);
    if (!ev) return st;
    if (ev->sid > 0) wb_NtResetEvent(event, NULL);
    else wb_event_signal(ev, 0);
    *out = ev;
    return STATUS_SUCCESS;
}

static NTSTATUS file_io(HANDLE h, HANDLE event, PVOID apc, PVOID apc_ctx, PIO_STATUS_BLOCK iosb,
                        PVOID buf, ULONG len, PLARGE_INTEGER off, int is_write)
{
    if (!iosb) return STATUS_ACCESS_VIOLATION;
    if (apc && !wb_cur_thread) return STATUS_NOT_IMPLEMENTED;   /* completion routine: needs a Windows thread */

    NTSTATUS st;
    wb_object *o = wb_handle_ref(h, WB_OBJ_FILE, &st);
    if (!o) return st;
    if (o->u.file.is_dir) { wb_obj_release(o); return STATUS_INVALID_DEVICE_REQUEST; }
    if (o->u.file.sock) {                             /* socket: sock.c, may pend; takes the reference */
        if (apc) { wb_obj_release(o); return STATUS_NOT_IMPLEMENTED; }
        return wb_sock_io(o, event, apc_ctx, iosb, buf, len, is_write);
    }
    wb_object *ev;
    st = io_event(event, &ev);
    if (!NT_SUCCESS(st)) { wb_obj_release(o); return st; }
    if (o->u.file.npipe) {                            /* named pipe: pipe.c */
        if (!o->u.file.sync_io) {                     /* overlapped handle: may pend */
            st = wb_pipe_io_async(o, ev, apc, apc_ctx, iosb, buf, len, is_write);
            if (ev) wb_obj_release(ev);
            wb_obj_release(o);
            return st;
        }
        size_t got = 0;
        st = wb_pipe_io(o, buf, len, is_write, &got);
        wb_io_complete(o, iosb, ev, apc ? NULL : apc_ctx, st, got, 1);
        if (apc && !IS_ERROR(st)) wb_io_apc(wb_cur_thread, apc, apc_ctx, iosb);
        if (ev) wb_obj_release(ev);
        wb_obj_release(o);
        return st;
    }

    int fd = o->u.file.fd;
    int pos = off && off->QuadPart >= 0;
    off_t offset = pos ? (off_t)off->QuadPart : 0;
    if (is_write && (o->u.file.append || (off && off->QuadPart == FILE_WRITE_TO_END_OF_FILE))) {
        offset = lseek(fd, 0, SEEK_END);
        pos = offset >= 0;
    }
    size_t done = 0;
    st = STATUS_SUCCESS;

    /* zero-byte read of an anonymous pipe: waits for data like Windows, then
     * ERROR_BROKEN_PIPE once the writer is gone (libuv reads stdio this way) */
    if (!is_write && !len && o->u.file.is_pipe) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int avail = 0;
        while (poll(&p, 1, -1) < 0 && errno == EINTR) {}
        if (ioctl(fd, FIONREAD, &avail) == 0 && !avail && (p.revents & (POLLHUP | POLLERR))) st = STATUS_PIPE_BROKEN;
    }

    while (done < len) {
        ssize_t n = is_write
            ? (pos ? pwrite(fd, (char *)buf + done, len - done, offset + (off_t)done) : write(fd, (char *)buf + done, len - done))
            : (pos ? pread(fd, (char *)buf + done, len - done, offset + (off_t)done) : read(fd, (char *)buf + done, len - done));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (pos && errno == ESPIPE) { pos = 0; continue; }  /* pipe/tty: offset meaningless */
            st = wb_errno_to_status(errno);
            break;
        }
        if (n == 0) {                                 /* end of data */
            if (!done) st = o->u.file.is_pipe ? STATUS_PIPE_BROKEN : STATUS_END_OF_FILE;
            break;
        }
        done += (size_t)n;
        if (!is_write) break;                         /* reads return what is available, like Windows */
    }
    /* explicit offsets also move the file pointer on Windows (synchronous files) */
    if (pos && done && NT_SUCCESS(st)) lseek(fd, offset + (off_t)done, SEEK_SET);

    wb_io_complete(o, iosb, ev, apc ? NULL : apc_ctx, st, done, 1);   /* event, completion port */
    if (apc && !IS_ERROR(st)) wb_io_apc(wb_cur_thread, apc, apc_ctx, iosb);   /* or completion routine */
    if (ev) wb_obj_release(ev);
    wb_obj_release(o);
    return st;
}

NTSTATUS wb_NtWriteFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                        PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
                        PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;
    return file_io(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, 1);
}

NTSTATUS wb_NtReadFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                       PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
                       PLARGE_INTEGER ByteOffset, PULONG Key)
{
    (void)Key;
    return file_io(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, 0);
}

NTSTATUS wb_NtFlushBuffersFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock)
{
    NTSTATUS st;
    wb_object *o = wb_handle_ref(FileHandle, WB_OBJ_FILE, &st);
    if (!o) return st;
    if (!o->u.file.is_pipe) fsync(o->u.file.fd);
    wb_obj_release(o);
    if (IoStatusBlock) { IoStatusBlock->u.Status = STATUS_SUCCESS; IoStatusBlock->Information = 0; }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* information                                                         */

static NTSTATUS dos_name_of(const wb_object *o, WCHAR *out, ULONG cap_chars, ULONG *chars, int with_drive)
{
    if (o->u.file.pname && !with_drive) {          /* named pipe: "\name", as on Windows */
        if (o->u.file.pname_len + 1 > cap_chars) return STATUS_BUFFER_OVERFLOW;
        out[0] = '\\';
        memcpy(out + 1, o->u.file.pname, o->u.file.pname_len * sizeof(WCHAR));
        *chars = o->u.file.pname_len + 1;
        return STATUS_SUCCESS;
    }
    char dos[PATH_MAX];
    if (!o->u.file.path || wb_unix_to_dos_path(o->u.file.path, dos, sizeof dos) < 0) return STATUS_INVALID_PARAMETER;
    int n = wb_utf8_to_utf16(with_drive ? dos : dos + 2, out, cap_chars);   /* normally without "C:" */
    if (n < 0) return STATUS_BUFFER_OVERFLOW;
    *chars = (ULONG)n;
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtQueryInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
                                   ULONG Length, ULONG FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation) return STATUS_ACCESS_VIOLATION;
    NTSTATUS st;
    wb_object *o = wb_handle_ref(FileHandle, WB_OBJ_FILE, &st);
    if (!o) return st;

    finfo f;
    ULONG need = 0;
    memset(&f, 0, sizeof f);
    if (stat_fd(o->u.file.fd, &f) != 0) { st = wb_errno_to_status(errno); goto out; }
    st = STATUS_SUCCESS;

    switch (FileInformationClass) {
    case FileBasicInformation:
        need = sizeof(FILE_BASIC_INFORMATION);
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        fill_basic(&f, FileInformation);
        break;
    case FileStandardInformation: {
        need = sizeof(FILE_STANDARD_INFORMATION);
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        FILE_STANDARD_INFORMATION *s = FileInformation;
        s->AllocationSize.QuadPart = f.alloc;
        s->EndOfFile.QuadPart = f.size;
        s->NumberOfLinks = f.nlink;
        s->DeletePending = (BOOLEAN)o->u.file.delete_on_close;
        s->Directory = (BOOLEAN)f.is_dir;
        s->_pad = 0;
        break;
    }
    case FileInternalInformation:
        need = 8;
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        *(uint64_t *)FileInformation = f.ino;
        break;
    case FilePositionInformation: {
        need = 8;
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        off_t p = lseek(o->u.file.fd, 0, SEEK_CUR);
        *(int64_t *)FileInformation = p < 0 ? 0 : p;
        break;
    }
    case FileNetworkOpenInformation:
        need = sizeof(FILE_NETWORK_OPEN_INFORMATION);
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        fill_network(&f, FileInformation);
        break;
    case FileAttributeTagInformation:
        need = 8;
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        ((ULONG *)FileInformation)[0] = f.attrs;
        ((ULONG *)FileInformation)[1] = 0;
        break;
    case FileNameInformation:
    case FileNormalizedNameInformation:
    case FileWbDosPathInformation: {
        if (Length < 4) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        WCHAR name[1024];
        ULONG chars;
        st = dos_name_of(o, name, 1024, &chars, FileInformationClass == FileWbDosPathInformation);
        if (!NT_SUCCESS(st)) break;
        ULONG bytes = chars * 2;
        *(ULONG *)FileInformation = bytes;
        ULONG room = Length - 4;
        memcpy((uint8_t *)FileInformation + 4, name, bytes < room ? bytes : room);
        need = 4 + (bytes < room ? bytes : room);
        if (bytes > room) st = STATUS_BUFFER_OVERFLOW;
        break;
    }
    case 7:                                         /* FileEaInformation: no extended attributes */
    case 8:                                         /* FileAccessInformation */
    case 16:                                        /* FileModeInformation */
    case 17:                                        /* FileAlignmentInformation: byte aligned */
        need = 4;
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        *(ULONG *)FileInformation = FileInformationClass == 8 ? 0x1F01FF :
                                    FileInformationClass == 16 && o->u.file.sync_io ? FILE_SYNCHRONOUS_IO_NONALERT : 0;
        break;
    case 18: {                                      /* FileAllInformation */
        uint8_t *p = FileInformation;
        if (Length < 100) { need = 0; st = STATUS_INFO_LENGTH_MISMATCH; break; }
        memset(p, 0, 100);
        fill_basic(&f, (FILE_BASIC_INFORMATION *)p);
        FILE_STANDARD_INFORMATION *s = (FILE_STANDARD_INFORMATION *)(p + 40);
        s->AllocationSize.QuadPart = f.alloc;
        s->EndOfFile.QuadPart = f.size;
        s->NumberOfLinks = f.nlink;
        s->DeletePending = (BOOLEAN)o->u.file.delete_on_close;
        s->Directory = (BOOLEAN)f.is_dir;
        *(uint64_t *)(p + 64) = f.ino;
        *(ULONG *)(p + 76) = 0x1F01FF;              /* access */
        off_t pos = o->u.file.is_pipe ? 0 : lseek(o->u.file.fd, 0, SEEK_CUR);
        *(int64_t *)(p + 80) = pos < 0 ? 0 : pos;
        WCHAR name[1024];
        ULONG chars = 0;
        need = 100;
        if (!NT_SUCCESS(dos_name_of(o, name, 1024, &chars, 0))) chars = 0;
        ULONG bytes = chars * 2, room = Length - 100;
        *(ULONG *)(p + 96) = bytes;
        memcpy(p + 100, name, bytes < room ? bytes : room);
        need += bytes < room ? bytes : room;
        if (bytes > room) st = STATUS_BUFFER_OVERFLOW;
        break;
    }
    default:
        st = STATUS_INVALID_INFO_CLASS;
        break;
    }
out:
    wb_obj_release(o);
    IoStatusBlock->u.Status = st;
    IoStatusBlock->Information = NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW ? need : 0;
    return st;
}

static NTSTATUS rename_file(wb_object *o, const FILE_RENAME_INFORMATION *ri, ULONG len)
{
    if (len < 20 || ri->FileNameLength > len - 20 || !o->u.file.path) return STATUS_INVALID_PARAMETER;
    char target[PATH_MAX];
    UNICODE_STRING us = { (USHORT)ri->FileNameLength, (USHORT)ri->FileNameLength, (WCHAR *)ri->FileName };
    NTSTATUS st;
    if (!ri->RootDirectory && ri->FileNameLength && ri->FileName[0] != '\\') {
        /* plain name: rename within the same directory */
        char name[NAME_MAX * 4];
        if (wb_utf16_to_utf8(ri->FileName, ri->FileNameLength / 2, name, sizeof name) < 0) return STATUS_OBJECT_NAME_INVALID;
        const char *slash = strrchr(o->u.file.path, '/');
        snprintf(target, sizeof target, "%.*s/%s", (int)(slash ? slash - o->u.file.path : 0), o->u.file.path, name);
    } else {
        OBJECT_ATTRIBUTES oa = { sizeof oa, ri->RootDirectory, &us, OBJ_CASE_INSENSITIVE, NULL, NULL };
        st = wb_nt_path_to_unix(&oa, target, sizeof target);
        if (!NT_SUCCESS(st)) return st;
    }
    unsigned flags = ri->ReplaceIfExists ? 0 : RENAME_NOREPLACE;
    if (!strcmp(target, o->u.file.path)) return STATUS_SUCCESS;
    if (renameat2(AT_FDCWD, o->u.file.path, AT_FDCWD, target, flags) != 0) {
        if (errno != EINVAL || !flags) return wb_errno_to_status(errno);
        /* file systems without RENAME_NOREPLACE (9p/DrvFs, some FUSE): check, then rename */
        struct stat sb;
        if (lstat(target, &sb) == 0) return STATUS_OBJECT_NAME_COLLISION;
        if (rename(o->u.file.path, target) != 0) return wb_errno_to_status(errno);
    }
    free(o->u.file.path);
    o->u.file.path = strdup(target);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtSetInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
                                 ULONG Length, ULONG FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation) return STATUS_ACCESS_VIOLATION;
    NTSTATUS st;
    wb_object *o = wb_handle_ref(FileHandle, WB_OBJ_FILE, &st);
    if (!o) return st;
    int fd = o->u.file.fd;
    st = STATUS_SUCCESS;

    switch (FileInformationClass) {
    case 30: {                                        /* FileCompletionInformation {port, key} */
        if (Length < 16) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (o->u.file.cport) { st = STATUS_INVALID_PARAMETER; break; }   /* one port per file, for life */
        wb_object *port = wb_handle_ref(*(HANDLE *)FileInformation, WB_OBJ_IOCP, &st);
        if (!port) break;
        o->u.file.ckey = ((ULONG_PTR *)FileInformation)[1];
        o->u.file.cport = port;                       /* keeps the reference */
        break;
    }
    case 41:                                          /* FileIoCompletionNotificationInformation */
        if (Length < 4) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        o->u.file.cflags |= *(ULONG *)FileInformation;   /* modes cannot be turned off */
        break;
    case 23:                                          /* FilePipeInformation */
        st = wb_pipe_set_info(o, FileInformation, Length, FileInformationClass);
        break;
    case FilePositionInformation:
        if (Length < 8) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (*(int64_t *)FileInformation < 0) { st = STATUS_INVALID_PARAMETER; break; }
        if (lseek(fd, (off_t)*(int64_t *)FileInformation, SEEK_SET) < 0) st = wb_errno_to_status(errno);
        break;
    case FileEndOfFileInformation:
    case FileAllocationInformation:
        if (Length < 8) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (FileInformationClass == FileAllocationInformation) {
            struct stat sb;                           /* allocation only shrinks a file, never grows it */
            if (fstat(fd, &sb) == 0 && *(int64_t *)FileInformation >= sb.st_size) break;
        }
        if (ftruncate(fd, (off_t)*(int64_t *)FileInformation) != 0) st = wb_errno_to_status(errno);
        break;
    case FileBasicInformation: {
        if (Length < sizeof(FILE_BASIC_INFORMATION)) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        FILE_BASIC_INFORMATION *b = FileInformation;
        struct timespec ts[2] = { { 0, UTIME_OMIT }, { 0, UTIME_OMIT } };
        if (b->LastAccessTime.QuadPart > 0) nt_time_to_unix(&b->LastAccessTime, &ts[0]);
        if (b->LastWriteTime.QuadPart > 0)  nt_time_to_unix(&b->LastWriteTime, &ts[1]);
        if ((ts[0].tv_nsec != UTIME_OMIT || ts[1].tv_nsec != UTIME_OMIT) && futimens(fd, ts) != 0) {
            st = wb_errno_to_status(errno);
            break;
        }
        if (b->FileAttributes) {
            struct stat sb;
            if (fstat(fd, &sb) == 0) {
                mode_t m = sb.st_mode & 07777;
                m = (b->FileAttributes & FILE_ATTRIBUTE_READONLY) ? (m & ~0222u) : (m | 0200u);
                if (o->u.file.path) chmod(o->u.file.path, m);
            }
        }
        break;
    }
    case FileDispositionInformation:
        if (Length < 1) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (*(BOOLEAN *)FileInformation && o->u.file.is_dir && o->u.file.path) {
            DIR *d = opendir(o->u.file.path);           /* non-empty directories cannot be deleted */
            struct dirent *de;
            int empty = 1;
            while (d && (de = readdir(d))) if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) { empty = 0; break; }
            if (d) closedir(d);
            if (!empty) { st = STATUS_DIRECTORY_NOT_EMPTY; break; }
        }
        o->u.file.delete_on_close = *(BOOLEAN *)FileInformation != 0;
        break;
    case FileDispositionInformationEx:
        if (Length < 4) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        o->u.file.delete_on_close = (*(ULONG *)FileInformation & 1) != 0;   /* FILE_DISPOSITION_DELETE */
        break;
    case FileRenameInformation:
        st = rename_file(o, FileInformation, Length);
        break;
    default:
        st = STATUS_INVALID_INFO_CLASS;
        break;
    }
    wb_obj_release(o);
    IoStatusBlock->u.Status = st;
    IoStatusBlock->Information = 0;
    return st;
}

NTSTATUS wb_NtQueryAttributesFile(POBJECT_ATTRIBUTES ObjectAttributes, PVOID FileInformation)
{
    char path[PATH_MAX];
    NTSTATUS st = wb_nt_path_to_unix(ObjectAttributes, path, sizeof path);
    if (!NT_SUCCESS(st)) return st;
    finfo f;
    if (stat_path(path, &f) != 0) return wb_errno_to_status(errno);
    fill_basic(&f, FileInformation);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtQueryFullAttributesFile(POBJECT_ATTRIBUTES ObjectAttributes, PVOID FileInformation)
{
    char path[PATH_MAX];
    NTSTATUS st = wb_nt_path_to_unix(ObjectAttributes, path, sizeof path);
    if (!NT_SUCCESS(st)) return st;
    finfo f;
    if (stat_path(path, &f) != 0) return wb_errno_to_status(errno);
    fill_network(&f, FileInformation);
    return STATUS_SUCCESS;
}

NTSTATUS wb_NtDeleteFile(POBJECT_ATTRIBUTES ObjectAttributes)
{
    char path[PATH_MAX];
    NTSTATUS st = wb_nt_path_to_unix(ObjectAttributes, path, sizeof path);
    if (!NT_SUCCESS(st)) return st;
    struct stat sb;
    if (stat(path, &sb) != 0) return wb_errno_to_status(errno);
    if ((S_ISDIR(sb.st_mode) ? rmdir(path) : unlink(path)) != 0) return wb_errno_to_status(errno);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* volumes                                                             */

NTSTATUS wb_NtQueryVolumeInformationFile(HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FsInformation,
                                         ULONG Length, ULONG FsInformationClass)
{
    if (!IoStatusBlock || !FsInformation) return STATUS_ACCESS_VIOLATION;
    NTSTATUS st;
    wb_object *o = wb_handle_ref(FileHandle, WB_OBJ_FILE, &st);
    if (!o) return st;
    int fd = o->u.file.fd;
    struct stat sb;
    struct statvfs vf;
    ULONG need = 0;
    st = STATUS_SUCCESS;
    memset(FsInformation, 0, Length);

    switch (FsInformationClass) {
    case FileFsDeviceInformation: {
        need = sizeof(FILE_FS_DEVICE_INFORMATION);
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        FILE_FS_DEVICE_INFORMATION *d = FsInformation;
        if (fstat(fd, &sb) != 0) { st = wb_errno_to_status(errno); break; }
        if (S_ISFIFO(sb.st_mode) || S_ISSOCK(sb.st_mode)) d->DeviceType = FILE_DEVICE_NAMED_PIPE;
        else if (S_ISCHR(sb.st_mode)) d->DeviceType = (major(sb.st_rdev) == 1 && minor(sb.st_rdev) == 3) ? FILE_DEVICE_NULL : FILE_DEVICE_CONSOLE;
        else d->DeviceType = FILE_DEVICE_DISK;
        break;
    }
    case FileFsVolumeInformation: {
        need = 18 + 18;                               /* header + "WinBridge" */
        if (Length < 18) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        uint8_t *v = FsInformation;
        if (fstat(fd, &sb) == 0) *(ULONG *)(v + 8) = (ULONG)(sb.st_dev * 2654435761u);   /* serial */
        static const WCHAR label[] = u"WinBridge";
        ULONG lbytes = 18, room = Length - 18;
        *(ULONG *)(v + 12) = lbytes;
        memcpy(v + 18, label, lbytes < room ? lbytes : room);
        need = 18 + (lbytes < room ? lbytes : room);
        if (lbytes > room) st = STATUS_BUFFER_OVERFLOW;
        break;
    }
    case FileFsSizeInformation:
    case FileFsFullSizeInformation: {
        need = FsInformationClass == FileFsSizeInformation ? 24 : 32;
        if (Length < need) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        if (fstatvfs(fd, &vf) != 0) { st = wb_errno_to_status(errno); break; }
        int64_t *q = FsInformation;
        ULONG bps = 512, spc = (ULONG)(vf.f_frsize / 512 ? vf.f_frsize / 512 : 1);
        q[0] = (int64_t)vf.f_blocks;
        q[1] = (int64_t)vf.f_bavail;
        if (FsInformationClass == FileFsFullSizeInformation) {
            q[2] = (int64_t)vf.f_bfree;
            ((ULONG *)(q + 3))[0] = spc; ((ULONG *)(q + 3))[1] = bps;
        } else {
            ((ULONG *)(q + 2))[0] = spc; ((ULONG *)(q + 2))[1] = bps;
        }
        break;
    }
    case FileFsAttributeInformation: {
        static const WCHAR fsname[] = u"NTFS";
        need = 12 + 8;
        if (Length < 12) { st = STATUS_INFO_LENGTH_MISMATCH; break; }
        ULONG *a = FsInformation;
        a[0] = 0x2 | 0x4;                             /* case preserved, unicode on disk */
        a[1] = 255;                                   /* max component length */
        a[2] = 8;
        ULONG room = Length - 12;
        memcpy(a + 3, fsname, 8 < room ? 8 : room);
        need = 12 + (8 < room ? 8 : room);
        if (8 > room) st = STATUS_BUFFER_OVERFLOW;
        break;
    }
    default:
        st = STATUS_INVALID_INFO_CLASS;
        break;
    }
    wb_obj_release(o);
    IoStatusBlock->u.Status = st;
    IoStatusBlock->Information = NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW ? need : 0;
    return st;
}

/* ------------------------------------------------------------------ */
/* directory enumeration                                               */

static WCHAR fold(WCHAR c) { return (c >= 'a' && c <= 'z') ? (WCHAR)(c - 32) : c; }

/* * ? and the DOS wildcards < > " (as produced by kernel32) */
static int wild_match(const WCHAR *m, const WCHAR *n)
{
    for (;;) {
        if (!*m) return !*n;
        if (*m == '*' || *m == '<') {
            while (*m == '*' || *m == '<') m++;
            if (!*m) return 1;
            for (; *n; n++) if (wild_match(m, n)) return 1;
            return wild_match(m, n);
        }
        if (!*n) return (*m == '"' || *m == '>') && wild_match(m + 1, n);
        if (*m == '?' || *m == '>') { m++; n++; continue; }
        if (*m == '"') { if (*n != '.') return 0; m++; n++; continue; }
        if (fold(*m) != fold(*n)) return 0;
        m++; n++;
    }
}

static int name_cmp(const void *a, const void *b)
{
    const char *x = *(char *const *)a, *y = *(char *const *)b;
    int dx = !strcmp(x, ".") ? 0 : !strcmp(x, "..") ? 1 : 2;
    int dy = !strcmp(y, ".") ? 0 : !strcmp(y, "..") ? 1 : 2;
    if (dx != dy) return dx - dy;
    return strcasecmp(x, y);
}

static NTSTATUS load_listing(wb_object *o)
{
    free_listing(o);
    DIR *d = opendir(o->u.file.path);
    if (!d) return wb_errno_to_status(errno);
    size_t plen = strlen(o->u.file.path);
    int is_root = plen >= 3 && o->u.file.path[plen - 1] == ':' && strstr(o->u.file.path, "/dosdevices/");
    size_t cap = 64;
    o->u.file.names = malloc(cap * sizeof(char *));
    struct dirent *de;
    while ((de = readdir(d))) {
        if (is_root && (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))) continue;
        if (o->u.file.nnames == cap) {
            cap *= 2;
            char **n = realloc(o->u.file.names, cap * sizeof(char *));
            if (!n) break;
            o->u.file.names = n;
        }
        o->u.file.names[o->u.file.nnames++] = strdup(de->d_name);
    }
    closedir(d);
    qsort(o->u.file.names, o->u.file.nnames, sizeof(char *), name_cmp);   /* NTFS-like order */
    return STATUS_SUCCESS;
}

static ULONG header_size(ULONG cls)
{
    switch (cls) {
    case FileDirectoryInformation:       return 0x40;
    case FileFullDirectoryInformation:   return 0x44;
    case FileBothDirectoryInformation:   return 0x5E;
    case FileNamesInformation:           return 0x0C;
    case FileIdBothDirectoryInformation: return 0x68;
    case FileIdFullDirectoryInformation: return 0x50;
    default:                             return 0;
    }
}

NTSTATUS wb_NtQueryDirectoryFile(HANDLE FileHandle, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                                 PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
                                 ULONG FileInformationClass, BOOLEAN ReturnSingleEntry,
                                 PUNICODE_STRING FileName, BOOLEAN RestartScan)
{
    (void)Event; (void)ApcContext;
    if (ApcRoutine) return STATUS_NOT_IMPLEMENTED;
    if (!IoStatusBlock || !FileInformation) return STATUS_ACCESS_VIOLATION;
    ULONG hdr = header_size(FileInformationClass);
    if (!hdr) return STATUS_INVALID_INFO_CLASS;

    NTSTATUS st;
    wb_object *o = wb_handle_ref(FileHandle, WB_OBJ_FILE, &st);
    if (!o) return st;
    if (!o->u.file.is_dir || !o->u.file.path) { wb_obj_release(o); return STATUS_INVALID_PARAMETER; }

    int first = !o->u.file.names || RestartScan;
    if (first) {
        st = load_listing(o);
        if (!NT_SUCCESS(st)) { wb_obj_release(o); return st; }
        free(o->u.file.mask);
        o->u.file.mask = NULL;
        if (FileName && FileName->Length) {
            o->u.file.mask = malloc(FileName->Length + 2);
            memcpy(o->u.file.mask, FileName->Buffer, FileName->Length);
            o->u.file.mask[FileName->Length / 2] = 0;
        }
    }

    uint8_t *buf = FileInformation;
    ULONG used = 0, last = 0;
    int wrote = 0;
    st = STATUS_SUCCESS;
    while (o->u.file.pos < o->u.file.nnames) {
        const char *name = o->u.file.names[o->u.file.pos];
        WCHAR wname[NAME_MAX + 1];
        int wn = wb_utf8_to_utf16(name, wname, NAME_MAX + 1);
        if (wn < 0 || (o->u.file.mask && !wild_match(o->u.file.mask, wname))) { o->u.file.pos++; continue; }

        char full[PATH_MAX];
        snprintf(full, sizeof full, "%s/%s", o->u.file.path, name);
        finfo f;
        if (stat_path(full, &f) != 0) { o->u.file.pos++; continue; }   /* dangling link */

        ULONG size = hdr + (ULONG)wn * 2;
        ULONG start = (used + 7) & ~7u;
        if (start + size > Length) {
            if (!wrote) st = STATUS_BUFFER_OVERFLOW;
            break;
        }
        uint8_t *e = buf + start;
        memset(e, 0, hdr);
        if (wrote) *(ULONG *)(buf + last) = start - last;   /* NextEntryOffset of the previous entry */
        if (FileInformationClass == FileNamesInformation) {
            *(ULONG *)(e + 4) = 0;
            *(ULONG *)(e + 8) = (ULONG)wn * 2;
        } else {
            FILE_DIRECTORY_INFORMATION *di = (FILE_DIRECTORY_INFORMATION *)e;
            di->CreationTime = f.create; di->LastAccessTime = f.access;
            di->LastWriteTime = f.write; di->ChangeTime = f.change;
            di->EndOfFile.QuadPart = f.size;
            di->AllocationSize.QuadPart = f.alloc;
            di->FileAttributes = f.attrs;
            di->FileNameLength = (ULONG)wn * 2;
            if (FileInformationClass == FileIdBothDirectoryInformation) *(uint64_t *)(e + 0x60) = f.ino;
            if (FileInformationClass == FileIdFullDirectoryInformation) *(uint64_t *)(e + 0x48) = f.ino;
        }
        memcpy(e + hdr, wname, (size_t)wn * 2);
        last = start;
        used = start + size;
        wrote = 1;
        o->u.file.pos++;
        if (ReturnSingleEntry) break;
    }
    if (wrote) *(ULONG *)(buf + last) = 0;
    else if (st == STATUS_SUCCESS) st = (first ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES);
    wb_obj_release(o);

    IoStatusBlock->u.Status = st;
    IoStatusBlock->Information = wrote ? used : 0;
    return st;
}

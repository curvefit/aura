/* os.h: platform abstraction for POSIX (Linux, macOS) and Windows (Win32).
   Included once by internal.h; inlined automatically by tools/amalgamate.py. */
#ifndef AURA_CORE_OS_H
#define AURA_CORE_OS_H

#if defined(_MSC_VER) && !defined(__clang__)
#error "Aura's C core requires C11, __int128, and per-function SIMD target attributes. On Windows, compile with clang-cl / clang (included in Visual Studio / LLVM) or MinGW-w64 gcc."
#endif

#if defined(_WIN32)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef near
#undef far
#undef small
#undef min
#undef max
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <process.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define AURA_TLS_CC WINAPI
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define AURA_TLS_CC
#endif

/* ---- 64-byte aligned allocation (must be paired with aura_aligned_free) ---- */
static inline void *aura_aligned_alloc(size_t align, size_t size) {
#if defined(_WIN32)
    return _aligned_malloc(size ? size : align, align);
#else
    return aligned_alloc(align, size);
#endif
}

static inline void aura_aligned_free(void *p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}

/* ---- Threading primitives ---- */
#if defined(_WIN32)
typedef SRWLOCK            aura_mutex_t;
typedef CONDITION_VARIABLE aura_cond_t;
typedef INIT_ONCE          aura_once_t;
typedef HANDLE             aura_thread_t;
typedef DWORD              aura_tls_t;

#define AURA_MUTEX_INIT SRWLOCK_INIT
#define AURA_COND_INIT  CONDITION_VARIABLE_INIT
#define AURA_ONCE_INIT  INIT_ONCE_STATIC_INIT

static inline int  aura_mutex_init(aura_mutex_t *m)    { InitializeSRWLock(m); return 0; }
static inline void aura_mutex_destroy(aura_mutex_t *m) { (void)m; }
static inline void aura_mutex_lock(aura_mutex_t *m)    { AcquireSRWLockExclusive(m); }
static inline void aura_mutex_unlock(aura_mutex_t *m)  { ReleaseSRWLockExclusive(m); }

static inline int  aura_cond_init(aura_cond_t *c)      { InitializeConditionVariable(c); return 0; }
static inline void aura_cond_destroy(aura_cond_t *c)   { (void)c; }
static inline void aura_cond_wait(aura_cond_t *c, aura_mutex_t *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static inline void aura_cond_signal(aura_cond_t *c)    { WakeConditionVariable(c); }
static inline void aura_cond_broadcast(aura_cond_t *c) { WakeAllConditionVariable(c); }

static BOOL CALLBACK aura_once_trampoline(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)ctx;
    void (*fn)(void) = *(void (**)(void))param;
    fn();
    return TRUE;
}
static inline void aura_once(aura_once_t *o, void (*fn)(void)) {
    void (*fp)(void) = fn;
    InitOnceExecuteOnce(o, aura_once_trampoline, &fp, NULL);
}

typedef struct { void *(*fn)(void *); void *arg; } AuraWinThreadStart;
static unsigned __stdcall aura_win_thread_trampoline(void *p) {
    AuraWinThreadStart s = *(AuraWinThreadStart *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
static inline int aura_thread_create(aura_thread_t *t, void *(*fn)(void *), void *arg) {
    AuraWinThreadStart *s = (AuraWinThreadStart *)malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, aura_win_thread_trampoline, s, 0, NULL);
    if (h == 0) { free(s); return -1; }
    *t = (HANDLE)h;
    return 0;
}
static inline void aura_thread_detach(aura_thread_t t) { CloseHandle(t); }
static inline void aura_thread_join(aura_thread_t t)   { WaitForSingleObject(t, INFINITE); CloseHandle(t); }

static inline int aura_tls_create(aura_tls_t *k, void (AURA_TLS_CC *dtor)(void *)) {
    DWORD id = FlsAlloc(dtor);
    if (id == FLS_OUT_OF_INDEXES) return -1;
    *k = id;
    return 0;
}
static inline void *aura_tls_get(aura_tls_t k)          { return FlsGetValue(k); }
static inline int   aura_tls_set(aura_tls_t k, void *p) { return FlsSetValue(k, p) ? 0 : -1; }

static inline void aura_atfork_child(void (*fn)(void)) { (void)fn; }
#else
typedef pthread_mutex_t aura_mutex_t;
typedef pthread_cond_t  aura_cond_t;
typedef pthread_once_t  aura_once_t;
typedef pthread_t       aura_thread_t;
typedef pthread_key_t   aura_tls_t;

#define AURA_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define AURA_COND_INIT  PTHREAD_COND_INITIALIZER
#define AURA_ONCE_INIT  PTHREAD_ONCE_INIT

static inline int  aura_mutex_init(aura_mutex_t *m)    { return pthread_mutex_init(m, NULL); }
static inline void aura_mutex_destroy(aura_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void aura_mutex_lock(aura_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void aura_mutex_unlock(aura_mutex_t *m)  { pthread_mutex_unlock(m); }

static inline int  aura_cond_init(aura_cond_t *c)      { return pthread_cond_init(c, NULL); }
static inline void aura_cond_destroy(aura_cond_t *c)   { pthread_cond_destroy(c); }
static inline void aura_cond_wait(aura_cond_t *c, aura_mutex_t *m) { pthread_cond_wait(c, m); }
static inline void aura_cond_signal(aura_cond_t *c)    { pthread_cond_signal(c); }
static inline void aura_cond_broadcast(aura_cond_t *c) { pthread_cond_broadcast(c); }

static inline void aura_once(aura_once_t *o, void (*fn)(void)) { pthread_once(o, fn); }

static inline int  aura_thread_create(aura_thread_t *t, void *(*fn)(void *), void *arg) {
    return pthread_create(t, NULL, fn, arg);
}
static inline void aura_thread_detach(aura_thread_t t) { pthread_detach(t); }
static inline void aura_thread_join(aura_thread_t t)   { pthread_join(t, NULL); }

static inline int   aura_tls_create(aura_tls_t *k, void (*dtor)(void *)) { return pthread_key_create(k, dtor); }
static inline void *aura_tls_get(aura_tls_t k)          { return pthread_getspecific(k); }
static inline int   aura_tls_set(aura_tls_t k, void *p) { return pthread_setspecific(k, p); }

static inline void aura_atfork_child(void (*fn)(void)) { pthread_atfork(NULL, NULL, fn); }
#endif

/* ---- Case-insensitive ASCII prefix compare ---- */
static inline int aura_strncasecmp(const char *a, const char *b, size_t n) {
#if defined(_WIN32)
    return _strnicmp(a, b, n);
#else
    return strncasecmp(a, b, n);
#endif
}

/* ---- 64-bit FILE seek/tell ---- */
static inline int aura_os_fseek64(FILE *fp, int64_t off, int whence) {
#if defined(_WIN32)
    return _fseeki64(fp, off, whence);
#else
    return fseeko(fp, (off_t)off, whence);
#endif
}

static inline int64_t aura_os_ftell64(FILE *fp) {
#if defined(_WIN32)
    return (int64_t)_ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}

/* ---- Path helpers & OS file operations ---- */
static inline const char *aura_os_last_sep(const char *path) {
    const char *s = strrchr(path, '/');
#if defined(_WIN32)
    const char *b = strrchr(path, '\\');
    if (b && (!s || b > s)) s = b;
#endif
    return s;
}

#if defined(_WIN32)
static int aura_win_errno(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
            return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            return EACCES;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:
            return EEXIST;
        case ERROR_DIRECTORY:
            return ENOTDIR;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
            return ENOSPC;
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_FILENAME_EXCED_RANGE:
            return EINVAL;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
            return ENOMEM;
        default:
            return EIO;
    }
}

static wchar_t *aura_win_wpath(const char *path) {
    if (!path) { errno = EINVAL; return NULL; }
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (n <= 0) { errno = EINVAL; return NULL; }
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) { errno = ENOMEM; return NULL; }
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n) <= 0) {
        free(w);
        errno = EINVAL;
        return NULL;
    }
    return w;
}

static int aura_os_is_dir(const char *path, int *found) {
    wchar_t *w = aura_win_wpath(path);
    if (!w) { *found = 0; return 0; }
    DWORD a = GetFileAttributesW(w);
    DWORD e = GetLastError();
    free(w);
    if (a == INVALID_FILE_ATTRIBUTES) {
        *found = 0;
        errno = aura_win_errno(e);
        return 0;
    }
    *found = 1;
    return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static uint64_t aura_os_seed(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    return t ^ ((uint64_t)GetCurrentProcessId() << 40);
}

static FILE *aura_os_fopen_rb(const char *path) {
    wchar_t *w = aura_win_wpath(path);
    if (!w) return NULL;
    FILE *fp = _wfopen(w, L"rb");
    free(w);
    return fp;
}

static FILE *aura_os_create_tmp(const char *tmp, int *out_err) {
    wchar_t *w = aura_win_wpath(tmp);
    if (!w) { *out_err = errno; return NULL; }
    HANDLE h = CreateFileW(w, GENERIC_WRITE | GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD we = GetLastError();
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        *out_err = aura_win_errno(we);
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
    if (fd < 0) {
        *out_err = errno ? errno : EIO;
        CloseHandle(h);
        wchar_t *wd = aura_win_wpath(tmp);
        if (wd) { DeleteFileW(wd); free(wd); }
        return NULL;
    }
    FILE *fp = _fdopen(fd, "w+b");
    if (!fp) {
        *out_err = errno ? errno : EIO;
        _close(fd);
        wchar_t *wd = aura_win_wpath(tmp);
        if (wd) { DeleteFileW(wd); free(wd); }
        return NULL;
    }
    *out_err = 0;
    return fp;
}

static int aura_os_sync_fp(FILE *fp) {
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(fp));
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!FlushFileBuffers(h)) { errno = aura_win_errno(GetLastError()); return -1; }
    return 0;
}

static int aura_os_replace_file(const char *tmp, const char *target) {
    wchar_t *wt = aura_win_wpath(tmp);
    wchar_t *wd = aura_win_wpath(target);
    if (!wt || !wd) { int e = errno; free(wt); free(wd); errno = e; return -1; }
    /* the temporary file is hidden while it is written (aura_os_create_tmp) and a rename keeps its attributes: the
       file lands visible. A hidden file is also one CreateFile(CREATE_ALWAYS) refuses to replace, so a program
       that rewrites it with fopen("wb") would get "access denied". It is closed here, so the attribute can change. */
    DWORD attrs = GetFileAttributesW(wt);
    BOOL ok = attrs != INVALID_FILE_ATTRIBUTES;
    if (ok && (attrs & FILE_ATTRIBUTE_HIDDEN)) {
        attrs &= ~(DWORD)FILE_ATTRIBUTE_HIDDEN;
        ok = SetFileAttributesW(wt, attrs ? attrs : FILE_ATTRIBUTE_NORMAL);
    }
    if (ok) ok = MoveFileExW(wt, wd, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    DWORD we = GetLastError();
    free(wt);
    free(wd);
    if (!ok) { errno = aura_win_errno(we); return -1; }
    return 0;
}

static int aura_os_sync_dir(const char *target) {
    (void)target; /* MOVEFILE_WRITE_THROUGH flushes the directory rename on Win32 */
    return 0;
}

static void aura_os_remove(const char *path) {
    wchar_t *w = aura_win_wpath(path);
    if (w) { DeleteFileW(w); free(w); }
}

static int aura_os_mmap_ro(const char *path, const uint8_t **out_data, int64_t *out_len) {
    wchar_t *w = aura_win_wpath(path);
    if (!w) return AURA_ERR_IO;
    DWORD attr = GetFileAttributesW(w);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        free(w);
        errno = EISDIR;
        return AURA_ERR_IO;
    }
    HANDLE h = CreateFileW(w, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD we = GetLastError();
    free(w);
    if (h == INVALID_HANDLE_VALUE) { errno = aura_win_errno(we); return AURA_ERR_IO; }
    if (GetFileType(h) != FILE_TYPE_DISK) {
        CloseHandle(h);
        errno = ENOTSUP;
        return AURA_ERR_IO;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        errno = aura_win_errno(e);
        return AURA_ERR_IO;
    }
    if (sz.QuadPart < 16) {
        CloseHandle(h);
        return AURA_ERR_CORRUPT;
    }
    HANDLE hm = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hm) {
        DWORD e = GetLastError();
        CloseHandle(h);
        errno = aura_win_errno(e);
        return AURA_ERR_IO;
    }
    void *map = MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0);
    DWORD me = GetLastError();
    CloseHandle(hm);
    CloseHandle(h);
    if (!map) { errno = aura_win_errno(me); return AURA_ERR_IO; }
    *out_data = (const uint8_t *)map;
    *out_len = (int64_t)sz.QuadPart;
    return AURA_OK;
}

static void aura_os_munmap_ro(const uint8_t *data, int64_t len) {
    (void)len;
    if (data) UnmapViewOfFile(data);
}

static int aura_os_write_at(const char *path, int64_t offset, const uint8_t *buf, size_t len) {
    wchar_t *w = aura_win_wpath(path);
    if (!w) return -1;
    HANDLE h = CreateFileW(w, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD we = GetLastError();
    free(w);
    if (h == INVALID_HANDLE_VALUE) { errno = aura_win_errno(we); return -1; }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)(uint64_t)offset;
    ov.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD written = 0;
    BOOL ok = WriteFile(h, buf, (DWORD)len, &written, &ov);
    DWORD e = ok ? 0 : GetLastError();
    if (ok && written == (DWORD)len && !FlushFileBuffers(h)) { ok = FALSE; e = GetLastError(); }
    CloseHandle(h);
    if (!ok || written != (DWORD)len) { errno = e ? aura_win_errno(e) : EIO; return -1; }
    return 0;
}

/* Scratch files are not mapped on Windows: the caller keeps its bytes in memory */
static int aura_os_scratch_map(const char *beside, int64_t len, uint8_t **out) {
    (void)beside; (void)len; (void)out;
    errno = ENOTSUP;
    return AURA_ERR_IO;
}
static void aura_os_scratch_drop(uint8_t *p, int64_t len) { (void)p; (void)len; }
static void aura_os_scratch_unmap(uint8_t *p, int64_t len) { (void)p; (void)len; }

static int32_t aura_os_cpu_count(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n > 0 ? (int32_t)n : 4;
}
#else
static int aura_os_sync_fd(int fd) {
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0; /* not every file system takes it; fsync then */
#endif
    return fsync(fd);
}

static int aura_os_is_dir(const char *path, int *found) {
    struct stat st;
    if (stat(path, &st) != 0) { *found = 0; return 0; }
    *found = 1;
    return S_ISDIR(st.st_mode) != 0;
}

static uint64_t aura_os_seed(void) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec) ^ ((uint64_t)getpid() << 40);
}

static FILE *aura_os_fopen_rb(const char *path) {
    return fopen(path, "rb");
}

static FILE *aura_os_create_tmp(const char *tmp, int *out_err) {
    int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) { *out_err = errno; return NULL; }
    FILE *fp = fdopen(fd, "w+b");
    if (!fp) {
        *out_err = errno;
        close(fd);
        remove(tmp);
        return NULL;
    }
    *out_err = 0;
    return fp;
}

static int aura_os_sync_fp(FILE *fp) {
    return aura_os_sync_fd(fileno(fp));
}

static int aura_os_replace_file(const char *tmp, const char *target) {
    return rename(tmp, target);
}

static int aura_os_sync_dir(const char *target) {
    const char *slash = strrchr(target, '/');
    size_t dlen = slash ? (size_t)(slash - target) : 0;
    char *dir = (char *)malloc(dlen + 2);
    if (!dir) return 0;
    if (slash) { memcpy(dir, target, dlen ? dlen : 1); dir[dlen ? dlen : 1] = 0; }
    else memcpy(dir, ".", 2);
    int fd = open(dir, O_RDONLY | O_CLOEXEC);
    free(dir);
    if (fd < 0) return 0;
    int rc = aura_os_sync_fd(fd);
    int e = errno;
    close(fd);
    if (rc != 0 && e == EIO) { errno = e; return -1; }
    return 0;
}

static void aura_os_remove(const char *path) {
    remove(path);
}

static int aura_os_mmap_ro(const char *path, const uint8_t **out_data, int64_t *out_len) {
    /* O_NONBLOCK: opening a FIFO read-only would otherwise wait for a writer before the type could be checked;
       it has no effect on a regular file */
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return AURA_ERR_IO;
    struct stat st;
    if (fstat(fd, &st) != 0) { int e = errno; close(fd); errno = e; return AURA_ERR_IO; }
    if (S_ISDIR(st.st_mode)) { close(fd); errno = EISDIR; return AURA_ERR_IO; }
    /* only a regular file can be mapped and has a size that means anything (a symlink to one is followed by open) */
    if (!S_ISREG(st.st_mode)) { close(fd); errno = ENOTSUP; return AURA_ERR_IO; }
    /* A file that another process truncates after this point makes reads of the mapped pages past the new end
       fail with SIGBUS: mmap cannot be made safe against that, and this code does not try (docs/SPEC.md, "Opening
       a file"). Bytes that change in place are caught by the block checksums; a file that shrinks is not. */
    if (st.st_size < 16) { close(fd); return AURA_ERR_CORRUPT; }
    void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return AURA_ERR_IO;
    *out_data = (const uint8_t *)map;
    *out_len = (int64_t)st.st_size;
    return AURA_OK;
}

static void aura_os_munmap_ro(const uint8_t *data, int64_t len) {
    if (data) munmap((void *)data, (size_t)len);
}

static int aura_os_write_at(const char *path, int64_t offset, const uint8_t *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = pwrite(fd, buf, len, (off_t)offset);
    int e = errno;
    if (n == (ssize_t)len && aura_os_sync_fd(fd) != 0) { n = -1; e = errno; }
    close(fd);
    if (n != (ssize_t)len) { errno = e; return -1; }
    return 0;
}

/* len writable bytes kept in a file of their own in the folder of `beside`, which has no name (it is gone when the
   mapping is, however the process ends). Its blocks are reserved here: a full disk is an error now, not a SIGBUS at
   a later store. ENOTSUP in errno: this system keeps such bytes in memory. */
static int aura_os_scratch_map(const char *beside, int64_t len, uint8_t **out) {
    static const char name[] = ".aura-text-XXXXXX";
    const char *slash = strrchr(beside, '/');
    const size_t dlen = slash ? (size_t)(slash - beside) + 1 : 0;
    char *tmp = (char *)malloc(dlen + sizeof name);
    if (!tmp) { errno = ENOMEM; return AURA_ERR_NOMEM; }
    memcpy(tmp, beside, dlen);
    memcpy(tmp + dlen, name, sizeof name);
    int fd = mkstemp(tmp), e = errno;
    if (fd >= 0) remove(tmp);
    free(tmp);
    if (fd < 0) { errno = e; return AURA_ERR_IO; }
#if defined(__linux__)
    e = posix_fallocate(fd, 0, (off_t)len);
#else
    e = EOPNOTSUPP;
#endif
    static const uint8_t zero[1 << 16];
    const int by_hand = e == EOPNOTSUPP; /* the system or the file system cannot reserve: written, they are there */
    if (by_hand) e = 0;
    for (int64_t at = 0; by_hand && at < len && !e;) {
        const ssize_t n = pwrite(fd, zero, (size_t)(len - at < (int64_t)sizeof zero ? len - at : (int64_t)sizeof zero), (off_t)at);
        if (n > 0) at += n;
        else if (n == 0 || errno != EINTR) e = n == 0 ? ENOSPC : errno;
    }
    void *map = e ? MAP_FAILED : mmap(NULL, (size_t)len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (!e && map == MAP_FAILED) e = errno;
    close(fd);
    if (map == MAP_FAILED) { errno = e; return AURA_ERR_IO; }
    *out = (uint8_t *)map;
    return AURA_OK;
}

/* Take the bytes out of the process's memory: they stay in the file (and in the system's cache while it has room) */
static void aura_os_scratch_drop(uint8_t *p, int64_t len) {
#if defined(__linux__)
    madvise(p, (size_t)len, MADV_DONTNEED);
#else
    (void)p; (void)len;
#endif
}

static void aura_os_scratch_unmap(uint8_t *p, int64_t len) {
    munmap(p, (size_t)len);
}

static int32_t aura_os_cpu_count(void) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return (int32_t)n;
    }
#endif
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    return ncpu > 0 ? (int32_t)ncpu : 4;
}
#endif

/* Standalone MSVC-ABI clang DLL builds link against the Windows CRT, which lacks LLVM compiler-rt's
   128-bit integer builtins (__divti3, __udivti3, __fixdfti, __floattidf). Provide exact pure-C11
   implementations here so DLLs (Python wheels, C consumers, DuckDB extension) need no extra .lib.
   Guarded by AURA_BUILD_DLL so static Rust builds keep using Rust's own compiler_builtins. */
#if defined(_WIN32) && defined(_MSC_VER) && defined(__clang__) && defined(AURA_BUILD_DLL)
static unsigned __int128 aura_udivmodti4(unsigned __int128 n, unsigned __int128 d, unsigned __int128 *rem) {
    uint64_t nh = (uint64_t)(n >> 64), nl = (uint64_t)n;
    uint64_t dh = (uint64_t)(d >> 64), dl = (uint64_t)d;
    if (nh == 0 && dh == 0) {
        if (rem) *rem = (unsigned __int128)(nl % dl);
        return (unsigned __int128)(nl / dl);
    }
    if (d > n) {
        if (rem) *rem = n;
        return 0;
    }
    if (d == n) {
        if (rem) *rem = 0;
        return 1;
    }
    int n_msb = nh ? (127 - __builtin_clzll(nh)) : (63 - __builtin_clzll(nl));
    int d_msb = dh ? (127 - __builtin_clzll(dh)) : (63 - __builtin_clzll(dl));
    int shift = n_msb - d_msb;
    unsigned __int128 q = 0, r = n, dd = d << shift;
    for (int i = shift; i >= 0; i--) {
        if (r >= dd) {
            r -= dd;
            q |= ((unsigned __int128)1 << i);
        }
        dd >>= 1;
    }
    if (rem) *rem = r;
    return q;
}

unsigned __int128 __udivti3(unsigned __int128 a, unsigned __int128 b) {
    return aura_udivmodti4(a, b, NULL);
}

unsigned __int128 __umodti3(unsigned __int128 a, unsigned __int128 b) {
    unsigned __int128 r = 0;
    (void)aura_udivmodti4(a, b, &r);
    return r;
}

__int128 __divti3(__int128 a, __int128 b) {
    int neg = (a < 0) ^ (b < 0);
    unsigned __int128 ua = a < 0 ? ((unsigned __int128)0 - (unsigned __int128)a) : (unsigned __int128)a;
    unsigned __int128 ub = b < 0 ? ((unsigned __int128)0 - (unsigned __int128)b) : (unsigned __int128)b;
    unsigned __int128 uq = aura_udivmodti4(ua, ub, NULL);
    return neg ? (__int128)((unsigned __int128)0 - uq) : (__int128)uq;
}

__int128 __modti3(__int128 a, __int128 b) {
    int neg = a < 0;
    unsigned __int128 ua = a < 0 ? ((unsigned __int128)0 - (unsigned __int128)a) : (unsigned __int128)a;
    unsigned __int128 ub = b < 0 ? ((unsigned __int128)0 - (unsigned __int128)b) : (unsigned __int128)b;
    unsigned __int128 ur = 0;
    (void)aura_udivmodti4(ua, ub, &ur);
    return neg ? (__int128)((unsigned __int128)0 - ur) : (__int128)ur;
}

__int128 __fixdfti(double a) {
    uint64_t bits;
    memcpy(&bits, &a, 8);
    uint64_t sign = bits >> 63;
    int exp = (int)((bits >> 52) & 0x7FFu) - 1023;
    if (exp < 0) return 0;
    if (exp >= 127) {
        unsigned __int128 lim = ((unsigned __int128)1 << 127);
        return sign ? (__int128)lim : (__int128)(lim - 1);
    }
    uint64_t frac = (bits & ((1ULL << 52) - 1)) | (1ULL << 52);
    unsigned __int128 r = (exp >= 52) ? ((unsigned __int128)frac << (exp - 52)) : (unsigned __int128)(frac >> (52 - exp));
    return sign ? (__int128)((unsigned __int128)0 - r) : (__int128)r;
}

static double aura_floatuntidf_sign(unsigned __int128 ua, uint64_t sign) {
    if (ua == 0) return 0.0;
    uint64_t hi = (uint64_t)(ua >> 64), lo = (uint64_t)ua;
    int msb = hi ? (127 - __builtin_clzll(hi)) : (63 - __builtin_clzll(lo));
    uint64_t mant;
    if (msb <= 52) {
        mant = lo << (52 - msb);
    } else {
        int shift = msb - 52;
        mant = (uint64_t)(ua >> shift);
        uint64_t g = (uint64_t)((ua >> (shift - 1)) & 1);
        int s = (shift > 1) && ((ua & (((unsigned __int128)1 << (shift - 1)) - 1)) != 0);
        if (g && (s || (mant & 1))) {
            mant++;
            if (mant == (1ULL << 53)) { mant >>= 1; msb++; }
        }
    }
    uint64_t bits = sign | ((uint64_t)(msb + 1023) << 52) | (mant & ((1ULL << 52) - 1));
    double out;
    memcpy(&out, &bits, 8);
    return out;
}

double __floatuntidf(unsigned __int128 a) {
    return aura_floatuntidf_sign(a, 0);
}

double __floattidf(__int128 a) {
    if (a == 0) return 0.0;
    uint64_t sign = (a < 0) ? (1ULL << 63) : 0;
    unsigned __int128 ua = (a < 0) ? ((unsigned __int128)0 - (unsigned __int128)a) : (unsigned __int128)a;
    return aura_floatuntidf_sign(ua, sign);
}
#endif

#endif /* AURA_CORE_OS_H */

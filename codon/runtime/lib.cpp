// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <cassert>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fmt/format.h>
#include <fstream>
#include <iostream>
#include <locale.h>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <unwind.h>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // gc.h pulls in windows.h; keep min/max macros from breaking
                 // fast_float
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// clang-format off
#include <windows.h>
#include <tlhelp32.h>
// clang-format on
#else
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#endif

#define GC_THREADS
#include "codon/runtime/lib.h"
#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <gc.h>

#define FASTFLOAT_ALLOWS_LEADING_PLUS
#define FASTFLOAT_SKIP_WHITE_SPACE
#include "fast_float/fast_float.h"

#ifdef _WIN32
// POSIX getline(3) is absent from the MSVC CRT, but codon's stdlib (file.codon,
// builtin.input) calls it via `_C.getline`. Provide it here as an exported codonrt
// symbol so both AOT and the JIT's process symbol resolver can find it. Standard
// semantics: grows *lineptr (malloc/realloc), stores capacity in *n, returns bytes
// read incl. the '\n' (NUL-terminated), or -1 at EOF/error.
extern "C" long long getline(char **lineptr, size_t *n, FILE *stream) {
  if (!lineptr || !n || !stream)
    return -1;
  if (*lineptr == nullptr || *n == 0) {
    *n = 128;
    *lineptr = (char *)std::malloc(*n);
    if (!*lineptr)
      return -1;
  }
  size_t pos = 0;
  int c;
  while ((c = std::fgetc(stream)) != EOF) {
    if (pos + 1 >= *n) {
      size_t newn = *n * 2;
      char *p = (char *)std::realloc(*lineptr, newn);
      if (!p)
        return -1;
      *lineptr = p;
      *n = newn;
    }
    (*lineptr)[pos++] = (char)c;
    if (c == '\n')
      break;
  }
  if (pos == 0 && c == EOF)
    return -1;
  (*lineptr)[pos] = '\0';
  return (long long)pos;
}

// POSIX dl*(3) shims over the Win32 loader. Codon's stdlib (internal/dlopen.codon,
// and through it internal/python.codon) resolves these via `from C import`, so they
// must exist as codonrt exports for both AOT and the JIT's process symbol resolver.
// Without them every `import python` / `from python import ...` program fails to
// materialize with "Symbols not found: [ dlopen, dlsym, dlerror ]".
namespace {
std::string &dlErrorSlot() {
  static thread_local std::string message;
  return message;
}

void dlSetError(const char *what) {
  DWORD code = GetLastError();
  char *text = nullptr;
  FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                     FORMAT_MESSAGE_IGNORE_INSERTS,
                 nullptr, code, 0, (char *)&text, 0, nullptr);
  std::string detail = text ? text : "unknown error";
  if (text)
    LocalFree(text);
  while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r'))
    detail.pop_back();
  dlErrorSlot() = std::string(what) + ": " + detail;
}

// POSIX dlopen(NULL) yields the process-global scope; Win32 has no single handle for
// that, so dlsym walks every loaded module when handed the executable's handle.
FARPROC dlSymGlobal(const char *symbol) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
  if (snapshot == INVALID_HANDLE_VALUE)
    return nullptr;
  MODULEENTRY32 entry;
  entry.dwSize = sizeof(entry);
  FARPROC found = nullptr;
  if (Module32First(snapshot, &entry)) {
    do {
      if (FARPROC p = GetProcAddress(entry.hModule, symbol)) {
        found = p;
        break;
      }
    } while (Module32Next(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return found;
}
} // namespace

extern "C" void *dlopen(const char *filename, int flags) {
  (void)flags;
  HMODULE handle = nullptr;
  if (filename) {
    // LoadLibrary does not accept forward slashes in a path, but callers coming
    // from POSIX code (and codon's own stdlib) routinely pass e.g. "./libfoo.dll".
    std::string path(filename);
    for (char &c : path)
      if (c == '/')
        c = '\\';
    handle = LoadLibraryA(path.c_str());
  } else {
    handle = GetModuleHandleA(nullptr);
  }
  if (!handle)
    dlSetError(filename ? filename : "dlopen(NULL)");
  return (void *)handle;
}

extern "C" void *dlsym(void *handle, const char *symbol) {
  if (!symbol) {
    dlErrorSlot() = "dlsym: null symbol";
    return nullptr;
  }
  HMODULE module = (HMODULE)handle;
  FARPROC address = module ? GetProcAddress(module, symbol) : nullptr;
  if (!address && (!module || module == GetModuleHandleA(nullptr)))
    address = dlSymGlobal(symbol);
  if (!address)
    dlSetError(symbol);
  return (void *)address;
}

extern "C" int dlclose(void *handle) {
  if (handle && !FreeLibrary((HMODULE)handle)) {
    dlSetError("dlclose");
    return 1;
  }
  return 0;
}

extern "C" char *dlerror() {
  std::string &message = dlErrorSlot();
  if (message.empty())
    return nullptr;
  return const_cast<char *>(message.c_str());
}

// Mirrors the field order of internal/dlopen.codon's DL_info.
struct seq_dl_info {
  const char *dli_fname;
  void *dli_fbase;
  const char *dli_sname;
  void *dli_saddr;
  int dli_version;
  int dli_reserved1;
  int *dli_reserved;
};

extern "C" int dladdr(void *address, seq_dl_info *info) {
  if (!info)
    return 0;
  HMODULE module = nullptr;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCSTR)address, &module))
    return 0;
  static thread_local char path[MAX_PATH];
  if (!GetModuleFileNameA(module, path, MAX_PATH))
    return 0;
  info->dli_fname = path;
  info->dli_fbase = (void *)module;
  info->dli_sname = nullptr;
  info->dli_saddr = nullptr;
  info->dli_version = 0;
  info->dli_reserved1 = 0;
  info->dli_reserved = nullptr;
  return 1;
}

// MSVC exposes hypotf only as an inline wrapper in <math.h>, so there is no
// linkable symbol for the JIT to resolve when codon's complex64 code calls it
// (test/stdlib/cmath_test.codon). Provide a real one; CMake exports it under
// the plain "hypotf" name via /EXPORT:hypotf=seq_win_hypotf.
extern "C" float seq_win_hypotf(float x, float y) {
  return static_cast<float>(hypot(static_cast<double>(x), static_cast<double>(y)));
}

/// Map a Win32 error code to errno (and _doserrno) like the static CRT's _dosmaperr.
extern "C" void seq_win_dosmaperr(unsigned long code) {
  static const struct {
    unsigned long win;
    int err;
  } table[] = {
      {1, EINVAL},      {2, ENOENT},   {3, ENOENT},   {4, EMFILE},   {5, EACCES},
      {6, EBADF},       {7, ENOMEM},   {8, ENOMEM},   {9, ENOMEM},   {10, E2BIG},
      {11, ENOEXEC},    {12, EINVAL},  {13, EINVAL},  {15, ENOENT},  {16, EACCES},
      {17, EXDEV},      {18, ENOENT},  {33, EACCES},  {53, ENOENT},  {65, EACCES},
      {67, ENOENT},     {80, EEXIST},  {82, EACCES},  {83, EACCES},  {87, EINVAL},
      {89, EAGAIN},     {108, EACCES}, {109, EPIPE},  {112, ENOSPC}, {114, EBADF},
      {128, ECHILD},    {129, ECHILD}, {130, EBADF},  {131, EINVAL}, {132, EACCES},
      {145, ENOTEMPTY}, {158, EACCES}, {161, ENOENT}, {164, EAGAIN}, {167, EACCES},
      {183, EEXIST},    {206, ENOENT}, {215, EAGAIN}, {1816, ENOMEM}};
  _doserrno = code;
  for (const auto &entry : table) {
    if (entry.win == code) {
      errno = entry.err;
      return;
    }
  }
  if (code >= 19 && code <= 36)
    errno = EACCES;
  else if (code >= 188 && code <= 202)
    errno = ENOEXEC;
  else
    errno = EINVAL;
}
#endif

/*
 * General
 */

#define USE_STANDARD_MALLOC 0

// OpenMP patch with GC callbacks
typedef int (*gc_setup_callback)(GC_stack_base *);
typedef void (*gc_roots_callback)(void *, void *);
// Provided by the GC-patched libomp (linked on all platforms, incl. the Windows
// clang-cl build). Registers bdwgc thread/roots callbacks so @par worker threads
// allocate safely.
extern "C" void __kmpc_set_gc_callbacks(gc_setup_callback get_stack_base,
                                        gc_setup_callback register_thread,
                                        gc_roots_callback add_roots,
                                        gc_roots_callback del_roots);

void seq_exc_init(int flags);

int seq_flags;

#if !USE_STANDARD_MALLOC
static void run_finalizers() {
  static thread_local bool dispatching = false;
  if (dispatching || !GC_should_invoke_finalizers())
    return;
  dispatching = true;
  // Allocating callbacks may notify recursively; only the outer invocation drains.
  struct ResetDispatch {
    bool &flag;
    ~ResetDispatch() { flag = false; }
  } reset{dispatching};
  GC_invoke_finalizers();
}
#endif

SEQ_FUNC void seq_init(int flags) {
#if !USE_STANDARD_MALLOC
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    GC_set_finalize_on_demand(1);
    GC_INIT();
    GC_set_warn_proc(GC_ignore_warn_proc);
    // Keep ordinary serial programs lazy, but honor an explicit marker count
    // before the first OpenMP region (or even if there is none).
    if (std::getenv("GC_MARKERS"))
      GC_start_mark_threads();
    GC_set_finalizer_notifier(run_finalizers);
    __kmpc_set_gc_callbacks(GC_get_stack_base, (gc_setup_callback)GC_register_my_thread,
                            GC_add_roots, GC_remove_roots);
  });
#endif

  seq_exc_init(flags);
  seq_flags = flags;
}

SEQ_FUNC void seq_allow_register_threads() {
  static bool called = false;
  if (!called) {
    GC_allow_register_threads();
    called = true;
  }
}

SEQ_FUNC seq_int_t seq_pid() { return (seq_int_t)getpid(); }

SEQ_FUNC seq_int_t seq_time() {
  auto duration = std::chrono::system_clock::now().time_since_epoch();
  seq_int_t nanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return nanos;
}

SEQ_FUNC seq_int_t seq_time_monotonic() {
  auto duration = std::chrono::steady_clock::now().time_since_epoch();
  seq_int_t nanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return nanos;
}

SEQ_FUNC seq_int_t seq_time_highres() {
  auto duration = std::chrono::high_resolution_clock::now().time_since_epoch();
  seq_int_t nanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return nanos;
}

static void copy_time_c_to_seq(struct tm *x, seq_time_t *output) {
  output->year = x->tm_year;
  output->yday = x->tm_yday;
  output->sec = x->tm_sec;
  output->min = x->tm_min;
  output->hour = x->tm_hour;
  output->mday = x->tm_mday;
  output->mon = x->tm_mon;
  output->wday = x->tm_wday;
  output->isdst = x->tm_isdst;
}

static void copy_time_seq_to_c(seq_time_t *x, struct tm *output) {
  output->tm_year = x->year;
  output->tm_yday = x->yday;
  output->tm_sec = x->sec;
  output->tm_min = x->min;
  output->tm_hour = x->hour;
  output->tm_mday = x->mday;
  output->tm_mon = x->mon;
  output->tm_wday = x->wday;
  output->tm_isdst = x->isdst;
}

SEQ_FUNC bool seq_localtime(seq_int_t secs, seq_time_t *output) {
  struct tm result;
  time_t now = (secs >= 0 ? secs : time(nullptr));
#ifdef _WIN32
  if (now == (time_t)-1 || localtime_s(&result, &now) != 0)
    return false;
#else
  if (now == (time_t)-1 || !localtime_r(&now, &result))
    return false;
#endif
  copy_time_c_to_seq(&result, output);
  return true;
}

SEQ_FUNC bool seq_gmtime(seq_int_t secs, seq_time_t *output) {
  struct tm result;
  time_t now = (secs >= 0 ? secs : time(nullptr));
#ifdef _WIN32
  if (now == (time_t)-1 || gmtime_s(&result, &now) != 0)
    return false;
#else
  if (now == (time_t)-1 || !gmtime_r(&now, &result))
    return false;
#endif
  copy_time_c_to_seq(&result, output);
  return true;
}

SEQ_FUNC seq_int_t seq_mktime(seq_time_t *time) {
  struct tm result;
  copy_time_seq_to_c(time, &result);
  return mktime(&result);
}

SEQ_FUNC void seq_sleep(double secs) {
  std::this_thread::sleep_for(std::chrono::duration<double, std::ratio<1>>(secs));
}

#ifdef _WIN32
SEQ_FUNC char **seq_env() { return _environ; }
#else
extern char **environ;
SEQ_FUNC char **seq_env() { return environ; }
#endif

SEQ_FUNC int32_t seq_errno() { return errno; }

#ifndef _WIN32
SEQ_FUNC int32_t seq_os_open(const char *path, int32_t flags, uint32_t mode) {
  return open(path, flags | O_CLOEXEC, static_cast<mode_t>(mode));
}

SEQ_FUNC int32_t seq_os_stat(const char *path, int32_t descriptor, bool follow,
                             int64_t *fields) {
  struct stat info;
  int result = path ? (follow ? stat(path, &info) : lstat(path, &info))
                    : fstat(descriptor, &info);
  if (result != 0)
    return result;
  fields[0] = info.st_mode;
  fields[1] = info.st_ino;
  fields[2] = info.st_dev;
  fields[3] = info.st_nlink;
  fields[4] = info.st_uid;
  fields[5] = info.st_gid;
  fields[6] = info.st_size;
  fields[7] = info.st_atime;
  fields[8] = info.st_mtime;
  fields[9] = info.st_ctime;
#ifdef __APPLE__
  fields[10] = info.st_atimespec.tv_nsec;
  fields[11] = info.st_mtimespec.tv_nsec;
  fields[12] = info.st_ctimespec.tv_nsec;
#else
  fields[10] = info.st_atim.tv_nsec;
  fields[11] = info.st_mtim.tv_nsec;
  fields[12] = info.st_ctim.tv_nsec;
#endif
  fields[13] = info.st_rdev;
  return 0;
}

SEQ_FUNC const char *seq_os_readdir(void *directory) {
  errno = 0;
  auto *entry = readdir(static_cast<DIR *>(directory));
  return entry ? entry->d_name : nullptr;
}

SEQ_FUNC char *seq_os_home(const char *name) {
  std::vector<char> buffer(1024);
  struct passwd record;
  struct passwd *found = nullptr;
  for (;;) {
    int error =
        name ? getpwnam_r(name, &record, buffer.data(), buffer.size(), &found)
             : getpwuid_r(getuid(), &record, buffer.data(), buffer.size(), &found);
    if (error == ERANGE && buffer.size() < 1024 * 1024) {
      buffer.resize(buffer.size() * 2);
      continue;
    }
    errno = error;
    return error || !found ? nullptr : strdup(record.pw_dir);
  }
}
#endif

/*
 * GC
 */

SEQ_FUNC void *seq_alloc(size_t n) {
#if USE_STANDARD_MALLOC
  return malloc(n);
#else
  return GC_MALLOC(n);
#endif
}

SEQ_FUNC void *seq_alloc_atomic(size_t n) {
#if USE_STANDARD_MALLOC
  return malloc(n);
#else
  return GC_MALLOC_ATOMIC(n);
#endif
}

SEQ_FUNC void *seq_alloc_uncollectable(size_t n) {
#if USE_STANDARD_MALLOC
  return malloc(n);
#else
  return GC_MALLOC_UNCOLLECTABLE(n);
#endif
}

SEQ_FUNC void *seq_alloc_atomic_uncollectable(size_t n) {
#if USE_STANDARD_MALLOC
  return malloc(n);
#else
  return GC_MALLOC_ATOMIC_UNCOLLECTABLE(n);
#endif
}

SEQ_FUNC void *seq_realloc(void *p, size_t newsize, size_t oldsize) {
#if USE_STANDARD_MALLOC
  return realloc(p, newsize);
#else
  return GC_REALLOC(p, newsize);
#endif
}

SEQ_FUNC void seq_free(void *p) {
#if USE_STANDARD_MALLOC
  free(p);
#else
  GC_FREE(p);
#endif
}

SEQ_FUNC void seq_register_finalizer(void *p, void (*f)(void *obj, void *data)) {
#if !USE_STANDARD_MALLOC
  GC_REGISTER_FINALIZER(p, f, nullptr, nullptr, nullptr);
#endif
}

SEQ_FUNC void seq_gc_add_roots(void *start, void *end) {
#if !USE_STANDARD_MALLOC
  GC_add_roots(start, end);
#endif
}

SEQ_FUNC void seq_gc_remove_roots(void *start, void *end) {
#if !USE_STANDARD_MALLOC
  GC_remove_roots(start, end);
#endif
}

SEQ_FUNC void seq_gc_clear_roots() {
#if !USE_STANDARD_MALLOC
  GC_clear_roots();
#endif
}

SEQ_FUNC void seq_gc_exclude_static_roots(void *start, void *end) {
#if !USE_STANDARD_MALLOC
  GC_exclude_static_roots(start, end);
#endif
}

/*
 * String conversion
 */

#define UTF8_BUFFER_SIZE 256

typedef struct {
  uint8_t *ptr;
  size_t len;
} seq_utf8_t;

static inline size_t utf8_size(uint32_t c) {
  if (c <= 0x7f)
    return 1;
  if (c <= 0x7ff)
    return 2;
  if (c <= 0xffff)
    return 3;
  return 4;
}

static inline uint8_t *utf8_write(uint8_t *p, uint32_t c) {
  if (c <= 0x7f) {
    *p++ = (uint8_t)c;
  } else if (c <= 0x7ff) {
    *p++ = (uint8_t)(0xc0 | (c >> 6));
    *p++ = (uint8_t)(0x80 | (c & 0x3f));
  } else if (c <= 0xffff) {
    *p++ = (uint8_t)(0xe0 | (c >> 12));
    *p++ = (uint8_t)(0x80 | ((c >> 6) & 0x3f));
    *p++ = (uint8_t)(0x80 | (c & 0x3f));
  } else {
    *p++ = (uint8_t)(0xf0 | (c >> 18));
    *p++ = (uint8_t)(0x80 | ((c >> 12) & 0x3f));
    *p++ = (uint8_t)(0x80 | ((c >> 6) & 0x3f));
    *p++ = (uint8_t)(0x80 | (c & 0x3f));
  }

  return p;
}

static seq_utf8_t encode_utf8(const seq_str_t *s, uint8_t *tmp) {
  size_t n = SEQ_STR_LEN(*s);
  unsigned kind = SEQ_STR_KIND(*s);

  // ASCII is already UTF-8, so no allocation or copy is necessary.
  if (kind == SEQ_STR_KIND_ASCII || n == 0) {
    return {s->ptr, n};
  }

  // Determine the exact UTF-8 size first.
  size_t out_len = 0;

  switch (kind) {
  case SEQ_STR_KIND_LATIN1: {
    const uint8_t *p = s->ptr;

    size_t i = 0;
    while (i < n && p[i] < 0x80) {
      out_len += utf8_size(p[i]);
      ++i;
    }

    // If the string is pure ASCII, we can return early.
    if (i == n) {
      return {s->ptr, n};
    }

    for (; i < n; ++i)
      out_len += utf8_size(p[i]);

    break;
  }

  case SEQ_STR_KIND_UCS2: {
    for (size_t i = 0; i < n; ++i) {
      out_len += utf8_size(((uint16_t *)s->ptr)[i]);
    }
    break;
  }

  case SEQ_STR_KIND_UCS4: {
    for (size_t i = 0; i < n; ++i) {
      out_len += utf8_size(((uint32_t *)s->ptr)[i]);
    }
    break;
  }

  default:
    abort();
  }

  uint8_t *out =
      (out_len <= UTF8_BUFFER_SIZE) ? tmp : (uint8_t *)seq_alloc_atomic(out_len);
  uint8_t *dst = out;

  switch (kind) {
  case SEQ_STR_KIND_LATIN1:
    for (size_t i = 0; i < n; ++i)
      dst = utf8_write(dst, s->ptr[i]);
    break;

  case SEQ_STR_KIND_UCS2:
    for (size_t i = 0; i < n; ++i) {
      dst = utf8_write(dst, ((uint16_t *)s->ptr)[i]);
    }
    break;

  case SEQ_STR_KIND_UCS4:
    for (size_t i = 0; i < n; ++i) {
      dst = utf8_write(dst, ((uint32_t *)s->ptr)[i]);
    }
    break;
  }

  return {out, out_len};
}

static bool utf8_read(const uint8_t *data, size_t length, size_t *pos,
                      uint32_t *codepoint) {
  if (*pos == length)
    return false;

  uint8_t byte = data[(*pos)++];
  if (byte < 0x80) {
    *codepoint = byte;
    return true;
  }

  size_t width = 0;
  uint32_t value = 0;
  if (byte >= 0xC2 && byte <= 0xDF) {
    width = 1;
    value = byte & 0x1F;
  } else if (byte >= 0xE0 && byte <= 0xEF) {
    width = 2;
    value = byte & 0x0F;
  } else if (byte >= 0xF0 && byte <= 0xF4) {
    width = 3;
    value = byte & 0x07;
  } else {
    abort();
  }

  if (*pos + width > length)
    abort();
  for (size_t i = 0; i < width; ++i) {
    uint8_t continuation = data[(*pos)++];
    if ((continuation & 0xC0) != 0x80)
      abort();
    value = (value << 6) | (continuation & 0x3F);
  }

  if ((width == 1 && value < 0x80) || (width == 2 && value < 0x800) ||
      (width == 3 && value < 0x10000) || value > 0x10FFFF ||
      (value >= 0xD800 && value <= 0xDFFF))
    abort();

  *codepoint = value;
  return true;
}

bool seq_str_t::operator==(const char *other) const {
  const auto *data = reinterpret_cast<const uint8_t *>(other);
  size_t length = std::strlen(other);
  size_t pos = 0;
  size_t index = 0;
  uint32_t codepoint;

  if (SEQ_STR_KIND(*this) == SEQ_STR_KIND_ASCII && length != SEQ_STR_LEN(*this))
    return false;

  while (utf8_read(data, length, &pos, &codepoint)) {
    if (index == SEQ_STR_LEN(*this))
      return false;

    uint32_t current;
    switch (SEQ_STR_KIND(*this)) {
    case SEQ_STR_KIND_ASCII:
    case SEQ_STR_KIND_LATIN1:
      current = ptr[index];
      break;
    case SEQ_STR_KIND_UCS2:
      current = reinterpret_cast<const uint16_t *>(ptr)[index];
      break;
    case SEQ_STR_KIND_UCS4:
      current = reinterpret_cast<const uint32_t *>(ptr)[index];
      break;
    default:
      abort();
    }

    if (current != codepoint)
      return false;
    ++index;
  }

  return index == SEQ_STR_LEN(*this);
}

static seq_str_t string_conv(const std::string &s) {
  if (s.empty())
    return {nullptr, 0};

  const auto *data = reinterpret_cast<const uint8_t *>(s.data());
  size_t length = 0;
  uint32_t maxchar = 0;
  size_t pos = 0;
  uint32_t codepoint;
  while (utf8_read(data, s.size(), &pos, &codepoint)) {
    ++length;
    maxchar = std::max(maxchar, codepoint);
  }

  unsigned kind = SEQ_STR_KIND_ASCII;
  size_t width = 1;
  if (maxchar > 0xFFFF) {
    kind = SEQ_STR_KIND_UCS4;
    width = sizeof(uint32_t);
  } else if (maxchar > 0xFF) {
    kind = SEQ_STR_KIND_UCS2;
    width = sizeof(uint16_t);
  } else if (maxchar > 0x7F) {
    kind = SEQ_STR_KIND_LATIN1;
  }

  auto *out = (uint8_t *)seq_alloc_atomic(length * width);
  pos = 0;
  for (size_t i = 0; utf8_read(data, s.size(), &pos, &codepoint); ++i) {
    if (kind == SEQ_STR_KIND_UCS4)
      reinterpret_cast<uint32_t *>(out)[i] = codepoint;
    else if (kind == SEQ_STR_KIND_UCS2)
      reinterpret_cast<uint16_t *>(out)[i] = codepoint;
    else
      out[i] = codepoint;
  }

  auto meta =
      (uint64_t(length) & SEQ_STR_LEN_MASK) | (uint64_t(kind) << SEQ_STR_KIND_SHIFT);
  return {out, static_cast<seq_int_t>(meta)};
}

SEQ_FUNC seq_str_t seq_locale_decimal_point() {
  return string_conv(localeconv()->decimal_point);
}

SEQ_FUNC seq_str_t seq_locale_thousands_sep() {
  return string_conv(localeconv()->thousands_sep);
}

SEQ_FUNC seq_bytes_t seq_locale_grouping() {
  auto *grouping = localeconv()->grouping;
  return {grouping, static_cast<seq_int_t>(std::strlen(grouping))};
}

SEQ_FUNC seq_str_t seq_locale_numeric() {
  auto *locale = setlocale(LC_NUMERIC, nullptr);
  return string_conv(locale ? locale : "");
}

SEQ_FUNC bool seq_set_locale_numeric(seq_str_t locale) {
  return setlocale(LC_NUMERIC, locale.encode().c_str()) != nullptr;
}

std::string seq_str_t::encode() const {
  uint8_t utf8_buf[UTF8_BUFFER_SIZE];
  auto utf8 = encode_utf8(this, utf8_buf);
  std::string result(reinterpret_cast<char *>(utf8.ptr), utf8.len);
  if (utf8.ptr != utf8_buf && utf8.ptr != ptr)
    seq_free(utf8.ptr);
  return result;
}

SEQ_FUNC double seq_float_from_str(seq_str_t s, const char **e) {
  if (SEQ_STR_KIND(s) != SEQ_STR_KIND_ASCII) {
    *e = reinterpret_cast<char *>(s.ptr);
    return 0.0;
  }
  double result;
  auto r =
      fast_float::from_chars((char *)s.ptr, (char *)s.ptr + SEQ_STR_LEN(s), result);
  *e = (r.ec == std::errc() || r.ec == std::errc::result_out_of_range) ? r.ptr
                                                                       : (char *)s.ptr;
  return result;
}

/*
 * General I/O
 */

SEQ_FUNC seq_str_t seq_check_errno() {
  if (errno)
    return string_conv(strerror(errno));
  return {nullptr, 0};
}

SEQ_FUNC void seq_print(seq_str_t str) { seq_print_full(str, stdout); }

static std::ostringstream capture;
static std::mutex captureLock;

SEQ_FUNC void seq_print_full(seq_str_t str, FILE *fo) {
  uint8_t utf8_buf[UTF8_BUFFER_SIZE];
  auto utf8 = encode_utf8(&str, utf8_buf);

  if ((seq_flags & SEQ_FLAG_CAPTURE_OUTPUT) && (fo == stdout || fo == stderr)) {
    captureLock.lock();
    capture.write((char *)utf8.ptr, utf8.len);
    captureLock.unlock();
  } else {
    fwrite(utf8.ptr, 1, utf8.len, fo);
  }

  if (utf8.ptr != utf8_buf && utf8.ptr != str.ptr)
    seq_free(utf8.ptr);
}

std::string codon::runtime::getCapturedOutput() {
  std::string result = capture.str();
  capture.str("");
  return result;
}

SEQ_FUNC void seq_jit_get_output(void (*callback)(const char *, size_t)) {
  auto output = codon::runtime::getCapturedOutput();
  callback(output.data(), output.size());
}

SEQ_FUNC void *seq_stdin() { return stdin; }

SEQ_FUNC void *seq_stdout() { return stdout; }

SEQ_FUNC void *seq_stderr() { return stderr; }

/*
 * Threading
 */

SEQ_FUNC void *seq_lock_new() {
  return (void *)new (seq_alloc_atomic(sizeof(std::timed_mutex))) std::timed_mutex();
}

SEQ_FUNC bool seq_lock_acquire(void *lock, bool block, double timeout) {
  auto *m = (std::timed_mutex *)lock;
  if (timeout < 0.0) {
    if (block) {
      m->lock();
      return true;
    } else {
      return m->try_lock();
    }
  } else {
    return m->try_lock_for(std::chrono::duration<double>(timeout));
  }
}

SEQ_FUNC void seq_lock_release(void *lock) {
  auto *m = (std::timed_mutex *)lock;
  m->unlock();
}

SEQ_FUNC void *seq_cond_new() {
  auto *condition = new (seq_alloc_atomic(sizeof(std::condition_variable_any)))
      std::condition_variable_any();
  seq_register_finalizer(condition, [](void *object, void *) {
    static_cast<std::condition_variable_any *>(object)->~condition_variable_any();
  });
  return condition;
}

SEQ_FUNC void seq_cond_wait(void *condition, void *lock, double timeout) {
  auto *variable = static_cast<std::condition_variable_any *>(condition);
  std::unique_lock<std::timed_mutex> guard(*static_cast<std::timed_mutex *>(lock),
                                           std::adopt_lock);
  if (timeout < 0.0)
    variable->wait(guard);
  else
    variable->wait_for(guard, std::chrono::duration<double>(timeout));
  guard.release();
}

SEQ_FUNC void seq_cond_notify(void *condition) {
  static_cast<std::condition_variable_any *>(condition)->notify_one();
}

SEQ_FUNC void *seq_rlock_new() {
  return (void *)new (seq_alloc_atomic(sizeof(std::recursive_timed_mutex)))
      std::recursive_timed_mutex();
}

SEQ_FUNC bool seq_rlock_acquire(void *lock, bool block, double timeout) {
  auto *m = (std::recursive_timed_mutex *)lock;
  if (timeout < 0.0) {
    if (block) {
      m->lock();
      return true;
    } else {
      return m->try_lock();
    }
  } else {
    return m->try_lock_for(std::chrono::duration<double>(timeout));
  }
}

SEQ_FUNC void seq_rlock_release(void *lock) {
  auto *m = (std::recursive_timed_mutex *)lock;
  m->unlock();
}

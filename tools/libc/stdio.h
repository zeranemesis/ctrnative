/* tools/libc: see string.h. ucrtbase.dll has no printf family of its own: its headers write them over these two */
#pragma once
#include <stdarg.h>
#include <stddef.h>

typedef struct _iobuf FILE;
FILE* __acrt_iob_func(unsigned index);
int __stdio_common_vfprintf(unsigned long long options, FILE* f, const char* format, void* locale, va_list args);
int __stdio_common_vsprintf(unsigned long long options, char* to, size_t n, const char* format, void* locale, va_list args);
#define stdin (__acrt_iob_func(0))
#define stdout (__acrt_iob_func(1))
#define stderr (__acrt_iob_func(2))
#define EOF (-1)

int fflush(FILE* f);
int fputs(const char* s, FILE* f);
int fputc(int c, FILE* f);
int puts(const char* s);
size_t fwrite(const void* data, size_t size, size_t count, FILE* f);

static inline int vfprintf(FILE* f, const char* format, va_list args) {
  return __stdio_common_vfprintf(0, f, format, NULL, args);
}
static inline int fprintf(FILE* f, const char* format, ...) {
  va_list args;
  va_start(args, format);
  int n = vfprintf(f, format, args);
  va_end(args);
  return n;
}
static inline int printf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  int n = vfprintf(stdout, format, args);
  va_end(args);
  return n;
}
static inline int vsnprintf(char* to, size_t n, const char* format, va_list args) {
  int r = __stdio_common_vsprintf(2 /* the C99 behaviour: the length it needed */, to, n, format, NULL, args);
  return r < 0 ? -1 : r;
}
static inline int snprintf(char* to, size_t n, const char* format, ...) {
  va_list args;
  va_start(args, format);
  int r = vsnprintf(to, n, format, args);
  va_end(args);
  return r;
}

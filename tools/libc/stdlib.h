/* tools/libc: see string.h */
#pragma once
#include <stddef.h>

char* getenv(const char* name);
int atoi(const char* s);
long atol(const char* s);
double atof(const char* s);
long strtol(const char* s, char** end, int base);
unsigned long strtoul(const char* s, char** end, int base);
long long strtoll(const char* s, char** end, int base);
unsigned long long strtoull(const char* s, char** end, int base);
double strtod(const char* s, char** end);
float strtof(const char* s, char** end);
int abs(int x);
long labs(long x);
long long llabs(long long x);
void* malloc(size_t n);
void* calloc(size_t count, size_t n);
void* realloc(void* p, size_t n);
void free(void* p);
void qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*));
__declspec(noreturn) void abort(void);
__declspec(noreturn) void exit(int code);

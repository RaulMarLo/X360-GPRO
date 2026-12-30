// Small runtime for the plugin: what the Microsoft SDK and the C library would
// otherwise provide. Derived from hidforge360 (GPL-3.0).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <xbox360/xboxkrnl.h>
#include <xbox360/xam.h>

typedef unsigned int UINT32;
typedef int INT32;
typedef short INT16;

#define _In_
#define _Out_
#define _Inout_

#ifndef NT_ERROR
#define NT_ERROR(Status) ((((ULONG)(Status)) >> 30) == 3)
#endif

extern "C" {
void *memset(void *dst, int value, size_t size);
void *memcpy(void *dst, const void *src, size_t size);
int memcmp(const void *a, const void *b, size_t size);
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void free(void *pointer);
}

// Safe in USB callbacks: it only appends to a memory buffer. A thread writes
// the buffer to wheelprobe.log.
void hid_log(const char *format, ...);
#define LOG hid_log

DWORD GetTickCount();
void ShimSleep(LONG ms);
void *ShimModuleHandle(const char *name);
bool ShimGetProc(void *module, ULONG ordinal, void *out);
int ShimAddressValid(const void *address);
DWORD ShimKernelBuild();
bool ShimTrayOpen();
void ShimFlushCode(void *address, ULONG length);
bool ShimStartThread(void (*routine)(PVOID), ULONG stack);
bool ShimStartLog();

static inline LONG InterlockedExchange(volatile LONG *target, LONG value) {
    return __atomic_exchange_n(target, value, __ATOMIC_SEQ_CST);
}

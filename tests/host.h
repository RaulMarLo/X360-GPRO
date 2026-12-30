// PC stand-ins for the console types and helpers.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef uint8_t BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef int32_t LONG;
#define NT_ERROR(s) ((((uint32_t)(s)) >> 30) == 3)
void hid_log(const char* format, ...);
#define LOG hid_log
DWORD GetTickCount();
int ShimAddressValid(const void* address);
static inline LONG InterlockedExchange(volatile LONG* t, LONG v) { return __atomic_exchange_n(t, v, __ATOMIC_SEQ_CST); }

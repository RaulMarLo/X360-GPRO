#include "shim.h"

#include <stdarg.h>

// The shim macros redirect these names for the driver sources; the shim
// itself needs the real imports.
#undef XexGetProcedureAddress
#undef GetModuleHandleA

extern "C" {

void *memset(void *dst, int value, size_t size) {
    volatile unsigned char *d = (volatile unsigned char *)dst;
    while (size--) {
        *d++ = (unsigned char)value;
    }
    return dst;
}

void *memcpy(void *dst, const void *src, size_t size) {
    volatile unsigned char *d = (volatile unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (size--) {
        *d++ = *s++;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t size) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (; size--; x++, y++) {
        if (*x != *y) {
            return *x < *y ? -1 : 1;
        }
    }
    return 0;
}

// Pool memory, so the driver can allocate inside USB completion callbacks.
void *malloc(size_t size) {
    return ExAllocatePoolWithTag(size, 0x57505242); // 'WPRB'
}

void *calloc(size_t count, size_t size) {
    size_t total = count * size;
    void *pointer = malloc(total);
    if (pointer) {
        memset(pointer, 0, total);
    }
    return pointer;
}

void free(void *pointer) {
    if (pointer) {
        ExFreePool(pointer);
    }
}

// Static objects with destructors register them here. A system module is
// never unloaded in practice, so nothing is recorded.
void *__dso_handle = 0;
int __cxa_atexit(void (*)(void *), void *, void *) {
    return 0;
}
void __cxa_pure_virtual() {
    for (;;) {
    }
}

} // extern "C"

// ---------------------------------------------------------------------------
// Log
// ---------------------------------------------------------------------------

#define LOG_CAPACITY (160 * 1024)
static char g_logBuffer[LOG_CAPACITY];
static volatile LONG g_logLength;
static volatile LONG g_logDirty;

struct LineBuffer {
    char text[320];
    unsigned length;
};

static void line_put(LineBuffer *line, char c) {
    if (line->length < sizeof(line->text)) {
        line->text[line->length++] = c;
    }
}

static void line_number(LineBuffer *line, unsigned long value, unsigned base, bool upper, int width, char pad,
                        bool negative) {
    char digits[24];
    int n = 0;
    const char *alphabet = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        digits[n++] = alphabet[value % base];
        value /= base;
    } while (value && n < (int)sizeof(digits));
    int total = n + (negative ? 1 : 0);
    if (negative && pad == '0') {
        line_put(line, '-');
    }
    for (; total < width; total++) {
        line_put(line, pad);
    }
    if (negative && pad != '0') {
        line_put(line, '-');
    }
    while (n) {
        line_put(line, digits[--n]);
    }
}

void hid_log(const char *format, ...) {
    LineBuffer line;
    line.length = 0;
    line_number(&line, GetTickCount(), 10, false, 7, ' ', false);
    line_put(&line, ' ');

    va_list args;
    va_start(args, format);
    for (const char *p = format; *p; p++) {
        if (*p != '%') {
            if (*p == '\n' && (p == format || p[-1] != '\r')) {
                line_put(&line, '\r');
            }
            line_put(&line, *p);
            continue;
        }
        p++;
        char pad = ' ';
        int width = 0;
        if (*p == '0') {
            pad = '0';
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p++ - '0');
        }
        while (*p == 'l' || *p == 'h') {
            p++;
        }
        switch (*p) {
        case 'd':
        case 'i': {
            long value = va_arg(args, long);
            bool negative = value < 0;
            line_number(&line, negative ? (unsigned long)(-value) : (unsigned long)value, 10, false, width, pad,
                        negative);
            break;
        }
        case 'u':
            line_number(&line, va_arg(args, unsigned long), 10, false, width, pad, false);
            break;
        case 'x':
            line_number(&line, va_arg(args, unsigned long), 16, false, width, pad, false);
            break;
        case 'X':
            line_number(&line, va_arg(args, unsigned long), 16, true, width, pad, false);
            break;
        case 'p':
            line_number(&line, va_arg(args, unsigned long), 16, true, 8, '0', false);
            break;
        case 's': {
            const char *text = va_arg(args, const char *);
            for (text = text ? text : "(null)"; *text; text++) {
                line_put(&line, *text);
            }
            break;
        }
        case 'c':
            line_put(&line, (char)va_arg(args, int));
            break;
        case '%':
            line_put(&line, '%');
            break;
        case 0:
            p--;
            break;
        default:
            line_put(&line, '?');
            break;
        }
    }
    va_end(args);

    // Reserve the range first so concurrent callers never overlap.
    LONG start = __atomic_fetch_add(&g_logLength, (LONG)line.length, __ATOMIC_SEQ_CST);
    if (start < 0 || start + (LONG)line.length > LOG_CAPACITY) {
        __atomic_fetch_sub(&g_logLength, (LONG)line.length, __ATOMIC_SEQ_CST);
        return;
    }
    memcpy(&g_logBuffer[start], line.text, line.length);
    InterlockedExchange(&g_logDirty, 1);
}

// The system may run from USB storage or from the internal disk.
static const char *const kLogPaths[] = {
    "\\Device\\Mass0\\wheelprobe.log",
    "\\Device\\Mass1\\wheelprobe.log",
    "\\Device\\Mass2\\wheelprobe.log",
    "\\Device\\Harddisk0\\Partition1\\wheelprobe.log",
};

static void write_log_file() {
    LONG length = g_logLength;
    if (length > LOG_CAPACITY) {
        length = LOG_CAPACITY;
    }
    for (unsigned i = 0; i < sizeof(kLogPaths) / sizeof(kLogPaths[0]); i++) {
        USHORT chars = 0;
        while (kLogPaths[i][chars]) {
            chars++;
        }
        OBJECT_STRING name;
        name.Length = chars;
        name.MaximumLength = (USHORT)(chars + 1);
        name.Buffer = (char *)kLogPaths[i];

        OBJECT_ATTRIBUTES attributes;
        attributes.RootDirectory = NULL;
        attributes.ObjectName = &name;
        attributes.Attributes = OBJ_CASE_INSENSITIVE;

        IO_STATUS_BLOCK io;
        HANDLE file = NULL;
        NTSTATUS status = NtCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io, NULL,
                                       FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_SUPERSEDE,
                                       FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
        if (!NT_SUCCESS(status)) {
            continue;
        }
        status = NtWriteFile(file, NULL, NULL, NULL, &io, g_logBuffer, (ULONG)length, NULL);
        NtClose(file);
        if (NT_SUCCESS(status)) {
            return;
        }
    }
}

// Only this thread touches the disk; the USB callbacks only fill the buffer.
static void log_thread(PVOID) {
    for (;;) {
        ShimSleep(500);
        if (InterlockedExchange(&g_logDirty, 0)) {
            write_log_file();
        }
    }
}

// ---------------------------------------------------------------------------
// Imports and helpers
// ---------------------------------------------------------------------------

void ShimSleep(LONG ms) {
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

void *ShimModuleHandle(const char *name) {
    PLDR_DATA_TABLE_ENTRY handle = NULL;
    if (!NT_SUCCESS(XexGetModuleHandle(name, &handle))) {
        return NULL;
    }
    return handle;
}

bool ShimGetProc(void *module, ULONG ordinal, void *out) {
    PVOID address = NULL;
    NTSTATUS status = XexGetProcedureAddress((PLDR_DATA_TABLE_ENTRY)module, ordinal, &address);
    *(PVOID *)out = NT_SUCCESS(status) ? address : NULL;
    return NT_SUCCESS(status) && address;
}

DWORD GetTickCount() {
    // 100 ns units since boot, converted to milliseconds.
    return (DWORD)(KeTimeStampBundle.InterruptTime / 10000ULL);
}

int ShimAddressValid(const void *address) {
    return MmIsAddressValid((PVOID)address) ? 1 : 0;
}

DWORD ShimKernelBuild() {
    return XboxKrnlVersion.Build;
}

bool ShimTrayOpen() {
    BYTE input[16], output[16];
    memset(input, 0, sizeof(input));
    memset(output, 0, sizeof(output));
    input[0] = 0x0A;
    HalSendSMCMessage((PSMC_MESSAGE)input, (PSMC_MESSAGE)output);
    return output[1] == 0x60;
}

// Makes freshly written instructions visible to every processor.
void ShimFlushCode(void *address, ULONG length) {
    KeFlushCacheRange(address, length);
    KeSweepIcacheRange(address, length);
}

// System thread on hardware threads 3 and 4: it survives title changes.
bool ShimStartThread(void (*routine)(PVOID), ULONG stack) {
    HANDLE thread = NULL;
    NTSTATUS status = ExCreateThread(&thread, stack, NULL, NULL, routine, NULL, EX_CREATE_FLAG_SYSTEM | 0x18000424);
    if (!NT_SUCCESS(status)) {
        return false;
    }
    if (thread) {
        NtClose(thread);
    }
    return true;
}

bool ShimStartLog() {
    return ShimStartThread(log_thread, 0x10000);
}

/*
 * hakuX native core — runtime library exports.
 *
 * ANSI_STRING / UNICODE_STRING: { USHORT Length, USHORT MaximumLength,
 * Buffer }, lengths in bytes. TIME_FIELDS: Year, Month, Day, Hour, Minute,
 * Second, Milliseconds, Weekday (CSHORT each). Times are FILETIMEs.
 */
#include "native/kernel/kernel.h"
#include "native/kernel/rtl_case.h"

#include <ctype.h>
#include <stdio.h>

static uint16_t str_len(NcKernel *k, uint32_t s)
{
    return *(uint16_t *)nc_vm_host(k->vm, s);
}

static uint16_t str_max(NcKernel *k, uint32_t s)
{
    return *(uint16_t *)nc_vm_host(k->vm, s + 2);
}

static uint32_t str_buf(NcKernel *k, uint32_t s)
{
    return nc_vm_rd32(k->vm, s + 4);
}

static void str_set(NcKernel *k, uint32_t s, uint16_t len, uint16_t max, uint32_t buf)
{
    *(uint16_t *)nc_vm_host(k->vm, s) = len;
    *(uint16_t *)nc_vm_host(k->vm, s + 2) = max;
    nc_vm_wr32(k->vm, s + 4, buf);
}

/* Kernel pool blocks for strings, freed by RtlFree*String (same header as ExAllocatePool). */
static uint32_t str_alloc(NcKernel *k, uint32_t size)
{
    uint32_t p = nc_pool_alloc(k, size + 16);
    if (!p) {
        return 0;
    }
    nc_vm_wr32(k->vm, p, size);
    return p + 16;
}

static void str_free(NcKernel *k, uint32_t buf)
{
    if (buf) {
        nc_pool_free(k, buf - 16, nc_vm_rd32(k->vm, buf - 16) + 16);
    }
}

/* RtlInitAnsiString(DestinationString, SourceString) */
static uint64_t RtlInitAnsiString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint16_t len = a[1] ? (uint16_t)strlen((const char *)nc_vm_host(k->vm, a[1])) : 0;
    str_set(k, a[0], len, a[1] ? len + 1 : 0, a[1]);
    return 0;
}

/* RtlInitUnicodeString(DestinationString, SourceString) */
static uint64_t RtlInitUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint16_t len = 0;
    if (a[1]) {
        const uint16_t *w = nc_vm_host(k->vm, a[1]);
        while (w[len / 2]) {
            len += 2;
        }
    }
    str_set(k, a[0], len, a[1] ? len + 2 : 0, a[1]);
    return 0;
}

static int compare(NcKernel *k, uint32_t s1, uint32_t s2, bool nocase)
{
    const uint8_t *p1 = nc_vm_host(k->vm, str_buf(k, s1)), *p2 = nc_vm_host(k->vm, str_buf(k, s2));
    uint16_t n1 = str_len(k, s1), n2 = str_len(k, s2);
    for (uint16_t i = 0; i < n1 && i < n2; i++) {
        int c1 = nocase ? toupper(p1[i]) : p1[i], c2 = nocase ? toupper(p2[i]) : p2[i];
        if (c1 != c2) {
            return c1 - c2;
        }
    }
    return (int)n1 - (int)n2;
}

/* RtlCompareString(String1, String2, CaseInSensitive) -> LONG */
static uint64_t RtlCompareString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return (uint32_t)compare(k, a[0], a[1], a[2] & 0xff);
}

/* RtlEqualString(String1, String2, CaseInSensitive) -> BOOLEAN */
static uint64_t RtlEqualString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return str_len(k, a[0]) == str_len(k, a[1]) && compare(k, a[0], a[1], a[2] & 0xff) == 0;
}

/* RtlCompareMemoryUlong(Source, Length, Pattern) -> bytes that match */
static uint64_t RtlCompareMemoryUlong(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t n = 0;
    while (n + 4 <= a[1] && nc_vm_rd32(k->vm, a[0] + n) == a[2]) {
        n += 4;
    }
    return n;
}

/* The memory routines run as guest code (kernel.c's install_fast_paths);
 * these are the same in the kernel, for NC_NO_FAST. */

/* RtlCompareMemory(Source1, Source2, Length) -> the bytes alike from the start */
static uint64_t RtlCompareMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint8_t *p = nc_vm_host(k->vm, a[0]), *q = nc_vm_host(k->vm, a[1]);
    uint32_t n = 0;
    while (n < a[2] && p[n] == q[n]) {
        n++;
    }
    return n;
}

/* RtlZeroMemory(Destination, Length) */
static uint64_t RtlZeroMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    memset(nc_vm_host(k->vm, a[0]), 0, a[1]);
    return 0;
}

/* RtlFillMemory(Destination, Length, Fill) */
static uint64_t RtlFillMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    memset(nc_vm_host(k->vm, a[0]), (uint8_t)a[2], a[1]);
    return 0;
}

/* RtlFillMemoryUlong(Destination, Length, Pattern): Length / 4 words */
static uint64_t RtlFillMemoryUlong(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    for (uint32_t n = 0; n + 4 <= a[1]; n += 4) {
        nc_vm_wr32(k->vm, a[0] + n, a[2]);
    }
    return 0;
}

/* RtlMoveMemory(Destination, Source, Length): the ranges may overlap */
static uint64_t RtlMoveMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    memmove(nc_vm_host(k->vm, a[0]), nc_vm_host(k->vm, a[1]), a[2]);
    return 0;
}

/* RtlLowerChar(Character) / RtlUpperChar(Character): ASCII case only */
static uint64_t RtlLowerChar(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint8_t c = (uint8_t)a[0];
    return c >= 'A' && c <= 'Z' ? c + 32u : c;
}

static uint64_t RtlUpperChar(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint8_t c = (uint8_t)a[0];
    return c >= 'a' && c <= 'z' ? c - 32u : c;
}

/* RtlUpcaseUnicodeChar(SourceCharacter) -> WCHAR (Midtown Madness 3, on its save names) */
static uint64_t RtlUpcaseUnicodeChar(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_rtl_upcase((uint16_t)a[0]);
}

/* RtlUpcaseUnicodeString(DestinationString, SourceString, AllocateDestinationString) -> NTSTATUS */
static uint64_t RtlUpcaseUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t n = str_len(k, a[1]) & ~1u;
    uint32_t buf = str_buf(k, a[0]);
    uint16_t max = str_max(k, a[0]);
    if (a[2] & 0xff) {
        max = n;
        buf = str_alloc(k, max);
        if (!buf) {
            return NC_STATUS_NO_MEMORY;
        }
    } else if (max < n) {
        return 0x80000005u; /* STATUS_BUFFER_OVERFLOW */
    }
    const uint16_t *src = nc_vm_host(k->vm, str_buf(k, a[1]));
    uint16_t *dst = nc_vm_host(k->vm, buf);
    for (uint16_t i = 0; i < n / 2; i++) {
        dst[i] = nc_rtl_upcase(src[i]);
    }
    str_set(k, a[0], n, max, buf);
    return NC_STATUS_SUCCESS;
}

/* RtlUpcaseUnicodeToMultiByteN(MultiByteString, MaxBytesInMultiByteString,
 * BytesInMultiByteString, UnicodeString, BytesInUnicodeString) -> NTSTATUS:
 * the code page is Latin-1 (what isn't in it becomes '?'). */
static uint64_t RtlUpcaseUnicodeToMultiByteN(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t n = a[4] / 2 < a[1] ? a[4] / 2 : a[1];
    uint8_t *dst = nc_vm_host(k->vm, a[0]);
    const uint16_t *src = nc_vm_host(k->vm, a[3]);
    for (uint32_t i = 0; i < n; i++) {
        const uint16_t c = nc_rtl_upcase(src[i]);
        dst[i] = c < 0x100 ? (uint8_t)c : '?';
    }
    if (a[2]) {
        nc_vm_wr32(k->vm, a[2], n);
    }
    return NC_STATUS_SUCCESS;
}

/* RtlUpperString(DestinationString, SourceString): as much of it as fits, ASCII case */
static uint64_t RtlUpperString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t max = str_max(k, a[0]);
    const uint16_t n = str_len(k, a[1]) < max ? str_len(k, a[1]) : max;
    const uint8_t *src = nc_vm_host(k->vm, str_buf(k, a[1]));
    uint8_t *dst = nc_vm_host(k->vm, str_buf(k, a[0]));
    for (uint16_t i = 0; i < n; i++) {
        dst[i] = (uint8_t)toupper(src[i]);
    }
    *(uint16_t *)nc_vm_host(k->vm, a[0]) = n;
    return 0;
}

/* RtlAnsiStringToUnicodeString(DestinationString, SourceString, AllocateDestinationString) */
static uint64_t RtlAnsiStringToUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t n = str_len(k, a[1]);
    uint32_t buf = str_buf(k, a[0]);
    uint16_t max = str_max(k, a[0]);
    if (a[2] & 0xff) {
        max = (uint16_t)(n * 2 + 2);
        buf = str_alloc(k, max);
        if (!buf) {
            return NC_STATUS_NO_MEMORY;
        }
    } else if (max < n * 2) {
        return 0x80000005u; /* STATUS_BUFFER_OVERFLOW */
    }
    const uint8_t *src = nc_vm_host(k->vm, str_buf(k, a[1]));
    uint16_t *dst = nc_vm_host(k->vm, buf);
    for (uint16_t i = 0; i < n; i++) {
        dst[i] = src[i];
    }
    if (max >= n * 2 + 2) {
        dst[n] = 0;
    }
    str_set(k, a[0], (uint16_t)(n * 2), max, buf);
    return NC_STATUS_SUCCESS;
}

/* RtlUnicodeStringToAnsiString(DestinationString, SourceString, AllocateDestinationString) */
static uint64_t RtlUnicodeStringToAnsiString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t n = str_len(k, a[1]) / 2;
    uint32_t buf = str_buf(k, a[0]);
    uint16_t max = str_max(k, a[0]);
    if (a[2] & 0xff) {
        max = (uint16_t)(n + 1);
        buf = str_alloc(k, max);
        if (!buf) {
            return NC_STATUS_NO_MEMORY;
        }
    } else if (max < n) {
        return 0x80000005u;
    }
    const uint16_t *src = nc_vm_host(k->vm, str_buf(k, a[1]));
    uint8_t *dst = nc_vm_host(k->vm, buf);
    for (uint16_t i = 0; i < n; i++) {
        dst[i] = src[i] < 0x100 ? (uint8_t)src[i] : '?';
    }
    if (max > n) {
        dst[n] = 0;
    }
    str_set(k, a[0], n, max, buf);
    return NC_STATUS_SUCCESS;
}

/* RtlFreeAnsiString(AnsiString) / RtlFreeUnicodeString(UnicodeString) */
static uint64_t RtlFreeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    str_free(k, str_buf(k, a[0]));
    str_set(k, a[0], 0, 0, 0);
    return 0;
}

/* RtlNtStatusToDosError(Status) */
static uint64_t RtlNtStatusToDosError(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_rtl_status_to_dos(a[0]);
}

uint32_t nc_rtl_status_to_dos(uint32_t status)
{
    /* NT's own rules first: a customer status is its own code; 0xD is 0xC; a
     * Win32 error carried in a status (0xC001xxxx, or HRESULT_FROM_WIN32's
     * 0x8007xxxx) is that error. XNet's sockets hand Winsock errors through
     * here as 0x8007xxxx: WSAEWOULDBLOCK (0x80072733) must come out 10035, or
     * Halo takes a non-blocking connect for a failure and can't create a
     * System Link game. */
    if (!status || (status & 0x20000000u)) {
        return status;
    }
    if ((status & 0xF0000000u) == 0xD0000000u) {
        status &= ~0x10000000u;
    }
    if ((status >> 16) == 0xC001u || (status >> 16) == 0x8007u) {
        return status & 0xFFFFu;
    }
    /* every status the kernel returns (Windows' mapping) */
    static const uint32_t map[][2] = {
        {0x00000000u, 0},   {0x00000102u, 258}, {0x00000103u, 997}, {0x80000005u, 234}, {0x80000006u, 18},
        {0xC0000001u, 31},  {0xC0000002u, 1},   {0xC0000003u, 87},  {0xC0000008u, 6},   {0xC000000Du, 87},
        {0xC000000Fu, 2},   {0xC0000010u, 1},   {0xC0000011u, 38},  {0xC0000017u, 8},   {0xC0000018u, 487},
        {0xC0000022u, 5},   {0xC0000023u, 122}, {0xC0000024u, 6},   {0xC000002Du, 487}, {0xC0000033u, 123},
        {0xC0000034u, 2},   {0xC0000035u, 183}, {0xC000003Au, 3},   {0xC0000043u, 32},  {0xC0000047u, 298},
        {0xC0000056u, 5},   {0xC000007Fu, 112}, {0xC000009Au, 1450}, {0xC000009Cu, 23}, {0xC000009Fu, 487},
        {0xC00000A0u, 487}, {0xC00000A2u, 19},  {0xC00000BAu, 5},   {0xC0000101u, 145}, {0xC0000103u, 267},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i][0] == status) {
            return map[i][1];
        }
    }
    return 317; /* ERROR_MR_MID_NOT_FOUND */
}

/* --------------------------------------------------------------- time */

static bool leap(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static const int k_month_days[2][12] = {
    {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31},
    {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31},
};

/* RtlTimeToTimeFields(Time, TimeFields) */
static uint64_t RtlTimeToTimeFields(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint64_t t = (uint64_t)nc_vm_rd32(k->vm, a[0]) | ((uint64_t)nc_vm_rd32(k->vm, a[0] + 4) << 32);
    uint64_t ms_total = t / 10000u;
    uint64_t days = ms_total / 86400000u;
    uint32_t ms_day = (uint32_t)(ms_total % 86400000u);
    int16_t tf[8];
    tf[7] = (int16_t)((days + 1) % 7); /* 1601-01-01 was a Monday */
    int y = 1601;
    while (days >= (uint64_t)(leap(y) ? 366 : 365)) {
        days -= leap(y) ? 366 : 365;
        y++;
    }
    int m = 0;
    while (days >= (uint64_t)k_month_days[leap(y)][m]) {
        days -= (uint64_t)k_month_days[leap(y)][m];
        m++;
    }
    tf[0] = (int16_t)y;
    tf[1] = (int16_t)(m + 1);
    tf[2] = (int16_t)(days + 1);
    tf[3] = (int16_t)(ms_day / 3600000u);
    tf[4] = (int16_t)(ms_day / 60000u % 60);
    tf[5] = (int16_t)(ms_day / 1000u % 60);
    tf[6] = (int16_t)(ms_day % 1000u);
    memcpy(nc_vm_host(k->vm, a[1]), tf, sizeof(tf));
    return 0;
}

/* RtlTimeFieldsToTime(TimeFields, Time) -> BOOLEAN */
static uint64_t RtlTimeFieldsToTime(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    int16_t tf[8];
    memcpy(tf, nc_vm_host(k->vm, a[0]), sizeof(tf));
    if (tf[0] < 1601 || tf[1] < 1 || tf[1] > 12 || tf[2] < 1 || tf[2] > k_month_days[leap(tf[0])][tf[1] - 1]) {
        return 0;
    }
    uint64_t days = 0;
    for (int y = 1601; y < tf[0]; y++) {
        days += leap(y) ? 366 : 365;
    }
    for (int m = 0; m < tf[1] - 1; m++) {
        days += (uint64_t)k_month_days[leap(tf[0])][m];
    }
    days += (uint64_t)(tf[2] - 1);
    uint64_t ms = days * 86400000ull + (uint64_t)tf[3] * 3600000u + (uint64_t)tf[4] * 60000u +
                  (uint64_t)tf[5] * 1000u + (uint64_t)tf[6];
    uint64_t t = ms * 10000u;
    nc_vm_wr32(k->vm, a[1], (uint32_t)t);
    nc_vm_wr32(k->vm, a[1] + 4, (uint32_t)(t >> 32));
    return 1;
}

/* ------------------------------------------------------ more strings */

#define STATUS_BUFFER_TOO_SMALL 0xC0000023u
#define STATUS_BUFFER_OVERFLOW  0x80000005u

/* RtlAppendStringToString(Destination, Source) -> NTSTATUS */
static uint64_t RtlAppendStringToString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t n = str_len(k, a[1]), len = str_len(k, a[0]);
    if (!n) {
        return NC_STATUS_SUCCESS;
    }
    if ((uint32_t)len + n > str_max(k, a[0])) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    memmove(nc_vm_host(k->vm, str_buf(k, a[0]) + len), nc_vm_host(k->vm, str_buf(k, a[1])), n);
    *(uint16_t *)nc_vm_host(k->vm, a[0]) = (uint16_t)(len + n);
    return NC_STATUS_SUCCESS;
}

/* Appends n bytes of UTF-16 at src to the UNICODE_STRING dst, NUL-terminated when it fits. */
static uint32_t append_unicode(NcKernel *k, uint32_t dst, uint32_t src, uint32_t n)
{
    const uint16_t len = str_len(k, dst), max = str_max(k, dst);
    n &= ~1u;
    if (!n) {
        return NC_STATUS_SUCCESS;
    }
    if (len + n > max) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    uint8_t *d = nc_vm_host(k->vm, str_buf(k, dst));
    memmove(d + len, nc_vm_host(k->vm, src), n);
    if (len + n + 2 <= max) {
        d[len + n] = d[len + n + 1] = 0;
    }
    *(uint16_t *)nc_vm_host(k->vm, dst) = (uint16_t)(len + n);
    return NC_STATUS_SUCCESS;
}

/* RtlAppendUnicodeStringToString(Destination, Source) -> NTSTATUS */
static uint64_t RtlAppendUnicodeStringToString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return append_unicode(k, a[0], str_buf(k, a[1]), str_len(k, a[1]));
}

static uint32_t wstr_bytes(NcKernel *k, uint32_t va)
{
    uint32_t n = 0;
    if (va) {
        const uint16_t *w = nc_vm_host(k->vm, va);
        while (w[n / 2] && n < 0xFFFC) {
            n += 2;
        }
    }
    return n;
}

/* RtlAppendUnicodeToString(Destination, Source: PCWSTR) -> NTSTATUS */
static uint64_t RtlAppendUnicodeToString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return a[1] ? append_unicode(k, a[0], a[1], wstr_bytes(k, a[1])) : NC_STATUS_SUCCESS;
}

/* RtlCopyString(Destination, Source): as much as fits; no Source empties it */
static uint64_t RtlCopyString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!a[1]) {
        *(uint16_t *)nc_vm_host(k->vm, a[0]) = 0;
        return 0;
    }
    const uint16_t max = str_max(k, a[0]);
    const uint16_t n = str_len(k, a[1]) < max ? str_len(k, a[1]) : max;
    memmove(nc_vm_host(k->vm, str_buf(k, a[0])), nc_vm_host(k->vm, str_buf(k, a[1])), n);
    *(uint16_t *)nc_vm_host(k->vm, a[0]) = n;
    return 0;
}

/* RtlCopyUnicodeString(Destination, Source): as much as fits, NUL-terminated when it fits */
static uint64_t RtlCopyUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!a[1]) {
        *(uint16_t *)nc_vm_host(k->vm, a[0]) = 0;
        return 0;
    }
    const uint16_t max = str_max(k, a[0]) & ~1u;
    const uint16_t n = (str_len(k, a[1]) < max ? str_len(k, a[1]) : max) & ~1u;
    uint8_t *d = nc_vm_host(k->vm, str_buf(k, a[0]));
    memmove(d, nc_vm_host(k->vm, str_buf(k, a[1])), n);
    if (n + 2 <= str_max(k, a[0])) {
        d[n] = d[n + 1] = 0;
    }
    *(uint16_t *)nc_vm_host(k->vm, a[0]) = n;
    return 0;
}

/* RtlCreateUnicodeString(DestinationString, SourceString: PCWSTR) -> BOOLEAN */
static uint64_t RtlCreateUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t n = wstr_bytes(k, a[1]) + 2;
    if (n > 0xFFFE) {
        return 0;
    }
    const uint32_t buf = str_alloc(k, n);
    if (!buf) {
        return 0;
    }
    memcpy(nc_vm_host(k->vm, buf), nc_vm_host(k->vm, a[1]), n);
    str_set(k, a[0], (uint16_t)(n - 2), (uint16_t)n, buf);
    return 1;
}

/* The inverse of nc_rtl_upcase over the same scripts. */
static uint16_t downcase(uint16_t c)
{
    if (c < 'A') {
        return c;
    }
    if (c <= 'Z') {
        return (uint16_t)(c + 32);
    }
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) {
        return (uint16_t)(c + 32);
    }
    if (c == 0x178) {
        return 0xFF;
    }
    if (c >= 0x100 && c <= 0x17F) {
        if (c <= 0x137 || (c >= 0x14A && c <= 0x177)) {
            return (uint16_t)(c & 1 ? c : c + 1);
        }
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) {
            return (uint16_t)(c & 1 ? c + 1 : c);
        }
        return c;
    }
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) {
        return (uint16_t)(c + 32);
    }
    if (c >= 0x410 && c <= 0x42F) {
        return (uint16_t)(c + 32);
    }
    if (c >= 0x400 && c <= 0x40F) {
        return (uint16_t)(c + 80);
    }
    if (c >= 0xFF21 && c <= 0xFF3A) {
        return (uint16_t)(c + 32);
    }
    return c;
}

/* RtlDowncaseUnicodeChar(SourceCharacter) -> WCHAR */
static uint64_t RtlDowncaseUnicodeChar(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return downcase((uint16_t)a[0]);
}

/* RtlDowncaseUnicodeString(DestinationString, SourceString, AllocateDestinationString) -> NTSTATUS */
static uint64_t RtlDowncaseUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint16_t n = str_len(k, a[1]) & ~1u;
    uint32_t buf = str_buf(k, a[0]);
    uint16_t max = str_max(k, a[0]);
    if (a[2] & 0xff) {
        max = n;
        buf = str_alloc(k, max);
        if (!buf) {
            return NC_STATUS_NO_MEMORY;
        }
    } else if (max < n) {
        return STATUS_BUFFER_OVERFLOW;
    }
    const uint16_t *src = nc_vm_host(k->vm, str_buf(k, a[1]));
    uint16_t *dst = nc_vm_host(k->vm, buf);
    for (uint16_t i = 0; i < n / 2; i++) {
        dst[i] = downcase(src[i]);
    }
    str_set(k, a[0], n, max, buf);
    return NC_STATUS_SUCCESS;
}

static int compare_unicode(NcKernel *k, uint32_t s1, uint32_t s2, bool nocase)
{
    const uint16_t *p1 = nc_vm_host(k->vm, str_buf(k, s1)), *p2 = nc_vm_host(k->vm, str_buf(k, s2));
    const uint16_t n1 = str_len(k, s1) / 2, n2 = str_len(k, s2) / 2;
    for (uint16_t i = 0; i < n1 && i < n2; i++) {
        const int c1 = nocase ? nc_rtl_upcase(p1[i]) : p1[i], c2 = nocase ? nc_rtl_upcase(p2[i]) : p2[i];
        if (c1 != c2) {
            return c1 - c2;
        }
    }
    return (int)n1 - (int)n2;
}

/* RtlCompareUnicodeString(String1, String2, CaseInSensitive) -> LONG */
static uint64_t RtlCompareUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return (uint32_t)compare_unicode(k, a[0], a[1], a[2] & 0xff);
}

/* RtlEqualUnicodeString(String1, String2, CaseInSensitive) -> BOOLEAN */
static uint64_t RtlEqualUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return str_len(k, a[0]) == str_len(k, a[1]) && compare_unicode(k, a[0], a[1], a[2] & 0xff) == 0;
}

/* ------------------------------------------------ multibyte (Latin-1) */

/* RtlMultiByteToUnicodeN(UnicodeString, MaxBytesInUnicodeString, BytesInUnicodeString,
 * MultiByteString, BytesInMultiByteString) -> NTSTATUS */
static uint64_t RtlMultiByteToUnicodeN(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t n = a[4] < a[1] / 2 ? a[4] : a[1] / 2;
    uint16_t *dst = nc_vm_host(k->vm, a[0]);
    const uint8_t *src = nc_vm_host(k->vm, a[3]);
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = src[i];
    }
    if (a[2]) {
        nc_vm_wr32(k->vm, a[2], n * 2);
    }
    return NC_STATUS_SUCCESS;
}

/* RtlMultiByteToUnicodeSize(BytesInUnicodeString, MultiByteString, BytesInMultiByteString) -> NTSTATUS */
static uint64_t RtlMultiByteToUnicodeSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_vm_wr32(k->vm, a[0], a[2] * 2);
    return NC_STATUS_SUCCESS;
}

/* RtlUnicodeToMultiByteN(MultiByteString, MaxBytesInMultiByteString, BytesInMultiByteString,
 * UnicodeString, BytesInUnicodeString) -> NTSTATUS */
static uint64_t RtlUnicodeToMultiByteN(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t n = a[4] / 2 < a[1] ? a[4] / 2 : a[1];
    uint8_t *dst = nc_vm_host(k->vm, a[0]);
    const uint16_t *src = nc_vm_host(k->vm, a[3]);
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = src[i] < 0x100 ? (uint8_t)src[i] : '?';
    }
    if (a[2]) {
        nc_vm_wr32(k->vm, a[2], n);
    }
    return NC_STATUS_SUCCESS;
}

/* RtlUnicodeToMultiByteSize(BytesInMultiByteString, UnicodeString, BytesInUnicodeString) -> NTSTATUS */
static uint64_t RtlUnicodeToMultiByteSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_vm_wr32(k->vm, a[0], a[2] / 2);
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------------------ integers */

/* NT's string-to-ULONG: blanks, a sign, then digits in Base (0: a 0x, 0o
 * or 0b prefix chooses, else 10); it stops at the first non-digit. */
static uint32_t to_integer(const uint16_t *s, uint32_t n, uint32_t base, uint32_t *out)
{
    uint32_t i = 0;
    while (i < n && s[i] && s[i] <= ' ') {
        i++;
    }
    bool neg = false;
    if (i < n && (s[i] == '-' || s[i] == '+')) {
        neg = s[i] == '-';
        i++;
    }
    if (!base) {
        base = 10;
        if (i + 1 < n && s[i] == '0') {
            const uint16_t p = s[i + 1];
            if (p == 'x' || p == 'X') {
                base = 16;
            } else if (p == 'o' || p == 'O') {
                base = 8;
            } else if (p == 'b' || p == 'B') {
                base = 2;
            }
            if (base != 10) {
                i += 2;
            }
        }
    } else if (base != 2 && base != 8 && base != 10 && base != 16) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    uint32_t v = 0;
    for (; i < n && s[i]; i++) {
        const uint16_t c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break;
        }
        if (d >= base) {
            break;
        }
        v = v * base + d;
    }
    *out = neg ? (uint32_t)-(int32_t)v : v;
    return NC_STATUS_SUCCESS;
}

/* RtlCharToInteger(String, Base, Value) -> NTSTATUS */
static uint64_t RtlCharToInteger(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint16_t w[128];
    const uint8_t *s = nc_vm_host(k->vm, a[0]);
    uint32_t n = 0;
    while (n < 127 && s[n]) {
        w[n] = s[n];
        n++;
    }
    w[n] = 0;
    uint32_t v = 0;
    const uint32_t st = to_integer(w, n, a[1], &v);
    if (st == NC_STATUS_SUCCESS) {
        nc_vm_wr32(k->vm, a[2], v);
    }
    return st;
}

/* RtlUnicodeStringToInteger(String, Base, Value) -> NTSTATUS */
static uint64_t RtlUnicodeStringToInteger(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t v = 0;
    const uint32_t st = to_integer(nc_vm_host(k->vm, str_buf(k, a[0])), str_len(k, a[0]) / 2, a[1], &v);
    if (st == NC_STATUS_SUCCESS) {
        nc_vm_wr32(k->vm, a[2], v);
    }
    return st;
}

/* Value's digits in base (0: 10) into out; their count, or 0 for a bad base. */
static unsigned integer_digits(uint32_t value, uint32_t base, char out[40])
{
    if (!base) {
        base = 10;
    }
    if (base != 2 && base != 8 && base != 10 && base != 16) {
        return 0;
    }
    char tmp[40];
    unsigned n = 0;
    do {
        const uint32_t d = value % base;
        tmp[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        value /= base;
    } while (value);
    for (unsigned i = 0; i < n; i++) {
        out[i] = tmp[n - 1 - i];
    }
    return n;
}

/* RtlIntegerToChar(Value, Base, OutputLength, String) -> NTSTATUS */
static uint64_t RtlIntegerToChar(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char d[40];
    const unsigned n = integer_digits(a[0], a[1], d);
    if (!n) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    const int32_t len = (int32_t)a[2];
    if (len >= 0 && (uint32_t)len < n) {
        return STATUS_BUFFER_OVERFLOW;
    }
    uint8_t *s = nc_vm_host(k->vm, a[3]);
    memcpy(s, d, n);
    if (len < 0 || (uint32_t)len > n) {
        s[n] = 0;
    }
    return NC_STATUS_SUCCESS;
}

/* RtlIntegerToUnicodeString(Value, Base, String) -> NTSTATUS */
static uint64_t RtlIntegerToUnicodeString(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char d[40];
    const unsigned n = integer_digits(a[0], a[1], d);
    if (!n) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    const uint16_t max = str_max(k, a[2]);
    if (n * 2 > max) {
        return STATUS_BUFFER_OVERFLOW;
    }
    uint16_t *w = nc_vm_host(k->vm, str_buf(k, a[2]));
    for (unsigned i = 0; i < n; i++) {
        w[i] = (uint8_t)d[i];
    }
    if (n * 2 + 2 <= max) {
        w[n] = 0;
    }
    *(uint16_t *)nc_vm_host(k->vm, a[2]) = (uint16_t)(n * 2);
    return NC_STATUS_SUCCESS;
}

/* RtlUlongByteSwap(Source) / RtlUshortByteSwap(Source), fastcall */
static uint64_t RtlUlongByteSwap(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return __builtin_bswap32(a[0]);
}

static uint64_t RtlUshortByteSwap(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return __builtin_bswap16((uint16_t)a[0]);
}

/* RtlExtendedIntegerMultiply(Multiplicand, Multiplier: LONG) -> LARGE_INTEGER */
static uint64_t RtlExtendedIntegerMultiply(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const int64_t m = (int64_t)((uint64_t)a[0] | (uint64_t)a[1] << 32);
    return (uint64_t)(m * (int64_t)(int32_t)a[2]);
}

/* RtlExtendedLargeIntegerDivide(Dividend, Divisor: ULONG, Remainder) -> LARGE_INTEGER (unsigned) */
static uint64_t RtlExtendedLargeIntegerDivide(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint64_t d = (uint64_t)a[0] | (uint64_t)a[1] << 32;
    if (!a[2]) {
        return 0;
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], (uint32_t)(d % a[2]));
    }
    return d / a[2];
}

/* RtlExtendedMagicDivide(Dividend, MagicDivisor, ShiftCount: CCHAR) -> LARGE_INTEGER:
 * the high 64 bits of |Dividend| * MagicDivisor, shifted, with Dividend's sign */
static uint64_t RtlExtendedMagicDivide(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const int64_t d = (int64_t)((uint64_t)a[0] | (uint64_t)a[1] << 32);
    const uint64_t magic = (uint64_t)a[2] | (uint64_t)a[3] << 32;
    const uint64_t ud = d < 0 ? (uint64_t)-d : (uint64_t)d;
    uint64_t q = (uint64_t)(((unsigned __int128)ud * magic) >> 64) >> (a[4] & 63);
    return d < 0 ? (uint64_t)-(int64_t)q : q;
}

/* RtlMapGenericMask(AccessMask, GenericMapping): GENERIC_READ/WRITE/EXECUTE/ALL to the mapping's rights */
static uint64_t RtlMapGenericMask(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t m = nc_vm_rd32(k->vm, a[0]);
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t bit = 0x80000000u >> i;
        if (m & bit) {
            m = (m & ~bit) | nc_vm_rd32(k->vm, a[1] + 4 * i);
        }
    }
    nc_vm_wr32(k->vm, a[0], m);
    return 0;
}

/* ------------------------------------------------------ stack frames */

static bool mapped(NcKernel *k, uint32_t va, uint32_t len)
{
    return nc_vm_phys(k->vm, va) != UINT32_MAX && nc_vm_phys(k->vm, va + len - 1) != UINT32_MAX;
}

/* Return addresses up the guest's EBP chain from the frame of the kernel
 * call's caller (its return address first), at most max. */
static unsigned walk_frames(NcKernel *k, NcFrame *f, uint32_t *out, unsigned max)
{
    unsigned n = 0;
    if (!max) {
        return 0;
    }
    out[n++] = nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP));
    uint32_t ebp = nc_frame_gpr(f, NC_EBP);
    const uint32_t base = nc_vm_rd32(k->vm, k->kpcr_va + 4), limit = nc_vm_rd32(k->vm, k->kpcr_va + 8);
    while (n < max && ebp >= limit && ebp + 8 <= base && !(ebp & 3) && mapped(k, ebp, 8)) {
        const uint32_t ret = nc_vm_rd32(k->vm, ebp + 4), next = nc_vm_rd32(k->vm, ebp);
        if (!ret) {
            break;
        }
        out[n++] = ret;
        if (next <= ebp) {
            break;
        }
        ebp = next;
    }
    return n;
}

/* RtlGetCallersAddress(CallersAddress, CallersCaller): the return addresses of
 * the routine that called it and of that routine's caller */
static uint64_t RtlGetCallersAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t r[3] = {0};
    walk_frames(k, f, r, 3);
    if (a[0]) {
        nc_vm_wr32(k->vm, a[0], r[1]);
    }
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], r[2]);
    }
    return 0;
}

/* RtlWalkFrameChain(Callers, Count, Flags) -> ULONG frames written */
static uint64_t RtlWalkFrameChain(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t r[64];
    const unsigned n = walk_frames(k, f, r, a[1] < 64 ? a[1] : 64);
    for (unsigned i = 0; i < n; i++) {
        nc_vm_wr32(k->vm, a[0] + 4 * i, r[i]);
    }
    return n;
}

/* RtlCaptureStackBackTrace(FramesToSkip, FramesToCapture, BackTrace, BackTraceHash) -> USHORT */
static uint64_t RtlCaptureStackBackTrace(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t r[96];
    const uint32_t want = a[0] + a[1] < 96 ? a[0] + a[1] : 96;
    const unsigned n = walk_frames(k, f, r, want);
    uint32_t hash = 0, got = 0;
    for (unsigned i = a[0]; i < n; i++, got++) {
        nc_vm_wr32(k->vm, a[2] + 4 * got, r[i]);
        hash += r[i];
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], hash);
    }
    return got;
}

/* ---------------------------------------------------------- printf */

/* The guest's NUL-terminated string at va, as far as its pages are mapped. */
static size_t guest_cstr(NcKernel *k, uint32_t va, char *buf, size_t cap, bool wide, int prec)
{
    size_t n = 0;
    const size_t step = wide ? 2 : 1;
    for (; n + 1 < cap && (prec < 0 || n < (size_t)prec); n++) {
        const uint32_t p = va + (uint32_t)(n * step);
        if ((!n || !(p & (NC_PAGE - 1)) || !((p + step - 1) & (NC_PAGE - 1))) && !mapped(k, p, (uint32_t)step)) {
            break;
        }
        const uint16_t c = wide ? *(const uint16_t *)nc_vm_host(k->vm, p) : *(const uint8_t *)nc_vm_host(k->vm, p);
        if (!c) {
            break;
        }
        buf[n] = c < 0x100 ? (char)c : '?';
    }
    buf[n] = 0;
    return n;
}

/* MSVC's printf over the guest's arguments at argp: flags, width and
 * precision (also *), h/l/ll/L/w/I64 sizes, d i u o x X c C s S Z p e E f g G
 * a A n %. Writes at most cap - 1 chars to out; returns the full length. */
size_t nc_rtl_format(NcKernel *k, uint32_t fmt_va, uint32_t argp, char *out, size_t cap)
{
    char fmt[1024];
    guest_cstr(k, fmt_va, fmt, sizeof(fmt), false, -1);
    size_t n = 0;
#define PUT(c)                                                                                                         \
    do {                                                                                                               \
        if (n + 1 < cap)                                                                                               \
            out[n] = (c);                                                                                              \
        n++;                                                                                                           \
    } while (0)
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            PUT(*p);
            continue;
        }
        p++;
        char flags[8];
        size_t nf = 0;
        while (*p && strchr("-+ #0", *p)) {
            if (nf < sizeof(flags) - 1) {
                flags[nf++] = *p;
            }
            p++;
        }
        flags[nf] = 0;
        int width = -1, prec = -1;
        if (*p == '*') {
            width = (int32_t)nc_vm_rd32(k->vm, argp);
            argp += 4;
            p++;
        } else if (isdigit((unsigned char)*p)) {
            width = 0;
            while (isdigit((unsigned char)*p)) {
                width = width * 10 + (*p++ - '0');
            }
        }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') {
                prec = (int32_t)nc_vm_rd32(k->vm, argp);
                argp += 4;
                p++;
            } else {
                while (isdigit((unsigned char)*p)) {
                    prec = prec * 10 + (*p++ - '0');
                }
            }
        }
        int size = 0; /* 1 h, 2 l/w, 3 64-bit */
        for (;;) {
            if (*p == 'h') {
                size = 1;
                p++;
            } else if (*p == 'l' && p[1] == 'l') {
                size = 3;
                p += 2;
            } else if (*p == 'l' || *p == 'w') {
                size = 2;
                p++;
            } else if (*p == 'L') {
                size = 3;
                p++;
            } else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
                size = 3;
                p += 3;
            } else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') {
                size = 0;
                p += 3;
            } else if (*p == 'I') {
                p++;
            } else {
                break;
            }
        }
        if (!*p) {
            break;
        }
        char spec[48];
        char conv = *p;
        char tmp[512];
        int len = 0;
        if (width < -1) {
            /* a negative * width is a left-justified one */
            width = -width;
            if (nf < sizeof(flags) - 1) {
                flags[nf++] = '-';
                flags[nf] = 0;
            }
        }
        char wbuf[16] = "", pbuf[16] = "";
        if (width >= 0) {
            snprintf(wbuf, sizeof(wbuf), "%d", width);
        }
        if (prec >= 0) {
            snprintf(pbuf, sizeof(pbuf), ".%d", prec);
        }
        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            uint64_t v = nc_vm_rd32(k->vm, argp);
            argp += 4;
            if (size == 3) {
                v |= (uint64_t)nc_vm_rd32(k->vm, argp) << 32;
                argp += 4;
            } else if (conv == 'd' || conv == 'i') {
                v = (uint64_t)(int64_t)(size == 1 ? (int16_t)v : (int32_t)v);
            } else if (size == 1) {
                v &= 0xFFFF;
            }
            snprintf(spec, sizeof(spec), "%%%s%s%sll%c", flags, wbuf, pbuf, conv);
            len = snprintf(tmp, sizeof(tmp), spec, v);
            break;
        }
        case 'p':
            len = snprintf(tmp, sizeof(tmp), "%08X", nc_vm_rd32(k->vm, argp));
            argp += 4;
            break;
        case 'c':
        case 'C': {
            const uint32_t v = nc_vm_rd32(k->vm, argp);
            argp += 4;
            const bool wide = conv == 'C' ? size != 1 : size == 2;
            const uint16_t c = wide ? (uint16_t)v : (uint8_t)v;
            snprintf(spec, sizeof(spec), "%%%s%sc", flags, wbuf);
            len = snprintf(tmp, sizeof(tmp), spec, c < 0x100 ? (char)c : '?');
            break;
        }
        case 's':
        case 'S':
        case 'Z': {
            const uint32_t v = nc_vm_rd32(k->vm, argp);
            argp += 4;
            char str[256];
            bool wide = conv == 'S' ? size != 1 : size == 2;
            if (!v) {
                strcpy(str, "(null)");
            } else if (conv == 'Z') {
                /* ANSI_STRING (%Z) or UNICODE_STRING (%wZ) */
                const uint16_t sl = *(const uint16_t *)nc_vm_host(k->vm, v);
                const uint32_t sb = nc_vm_rd32(k->vm, v + 4);
                int max = wide ? sl / 2 : sl;
                if (prec >= 0 && prec < max) {
                    max = prec;
                }
                if (sb) {
                    guest_cstr(k, sb, str, sizeof(str), wide, max);
                } else {
                    str[0] = 0;
                }
            } else {
                guest_cstr(k, v, str, sizeof(str), wide, prec);
            }
            snprintf(spec, sizeof(spec), "%%%s%ss", flags, wbuf);
            len = snprintf(tmp, sizeof(tmp), spec, str);
            break;
        }
        case 'e':
        case 'E':
        case 'f':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            uint64_t bits = (uint64_t)nc_vm_rd32(k->vm, argp) | (uint64_t)nc_vm_rd32(k->vm, argp + 4) << 32;
            argp += 8;
            double d;
            memcpy(&d, &bits, sizeof(d));
            snprintf(spec, sizeof(spec), "%%%s%s%s%c", flags, wbuf, pbuf, conv);
            len = snprintf(tmp, sizeof(tmp), spec, d);
            break;
        }
        case 'n':
            /* the count so far; MSVC's CRT may refuse it, the kernel's writes it */
            {
                const uint32_t v = nc_vm_rd32(k->vm, argp);
                argp += 4;
                if (v && mapped(k, v, 4)) {
                    if (size == 1) {
                        *(uint16_t *)nc_vm_host(k->vm, v) = (uint16_t)n;
                    } else {
                        nc_vm_wr32(k->vm, v, (uint32_t)n);
                    }
                }
            }
            break;
        case '%':
            PUT('%');
            break;
        default:
            PUT('%');
            PUT(conv);
            break;
        }
        if (len > (int)sizeof(tmp) - 1) {
            len = sizeof(tmp) - 1;
        }
        for (int i = 0; i < len; i++) {
            PUT(tmp[i]);
        }
    }
    if (cap) {
        out[n < cap ? n : cap - 1] = 0;
    }
#undef PUT
    return n;
}

/* Writes the formatted text to the guest's Buffer: at most count chars
 * (count < 0: no limit). MSVC's _snprintf: the length written, or -1 when it
 * didn't fit (then no NUL). */
static uint32_t sprintf_to(NcKernel *k, uint32_t buffer, int64_t count, uint32_t fmt, uint32_t argp)
{
    static char out[65536];
    const size_t len = nc_rtl_format(k, fmt, argp, out, sizeof(out));
    const size_t have = len < sizeof(out) ? len : sizeof(out) - 1;
    if (count >= 0 && (int64_t)have > count) {
        memcpy(nc_vm_host(k->vm, buffer), out, (size_t)count);
        return 0xFFFFFFFFu;
    }
    memcpy(nc_vm_host(k->vm, buffer), out, have);
    if (count < 0 || (int64_t)have < count) {
        *(char *)nc_vm_host(k->vm, buffer + (uint32_t)have) = 0;
    }
    return (uint32_t)have;
}

/* RtlSprintf(Buffer, Format, ...) -> int (cdecl) */
static uint64_t RtlSprintf(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return sprintf_to(k, a[0], -1, a[1], nc_frame_gpr(f, NC_ESP) + 12);
}

/* RtlSnprintf(Buffer, BufferSize, Format, ...) -> int (cdecl) */
static uint64_t RtlSnprintf(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return sprintf_to(k, a[0], a[1], a[2], nc_frame_gpr(f, NC_ESP) + 16);
}

/* RtlVsprintf(Buffer, Format, va_list) -> int (cdecl) */
static uint64_t RtlVsprintf(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return sprintf_to(k, a[0], -1, a[1], a[2]);
}

/* RtlVsnprintf(Buffer, BufferSize, Format, va_list) -> int (cdecl) */
static uint64_t RtlVsnprintf(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return sprintf_to(k, a[0], a[1], a[2], a[3]);
}

/* ---------------------------------------------------------- checks */

/* RtlAssert(FailedAssertion, FileName, LineNumber, Message): a checked
 * build's assert; logged, and the title goes on as a retail kernel would. */
static uint64_t RtlAssert(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char e[160] = "", file[160] = "", msg[160] = "";
    if (a[0]) {
        guest_cstr(k, a[0], e, sizeof(e), false, -1);
    }
    if (a[1]) {
        guest_cstr(k, a[1], file, sizeof(file), false, -1);
    }
    if (a[3]) {
        guest_cstr(k, a[3], msg, sizeof(msg), false, -1);
    }
    static unsigned s_logged;
    if (s_logged++ < 32) {
        nc_log("hakuX-native", "rtl: assertion %s failed at %s:%u %s (from %08x)", e, file, a[2], msg,
               nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    }
    return 0;
}

/* RtlRip(ApiName, Expression, Message): XAPI's fatal-usage report; logged. */
static uint64_t RtlRip(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char api[96] = "", e[160] = "", msg[160] = "";
    if (a[0]) {
        guest_cstr(k, a[0], api, sizeof(api), false, -1);
    }
    if (a[1]) {
        guest_cstr(k, a[1], e, sizeof(e), false, -1);
    }
    if (a[2]) {
        guest_cstr(k, a[2], msg, sizeof(msg), false, -1);
    }
    static unsigned s_logged;
    if (s_logged++ < 32) {
        nc_log("hakuX-native", "rtl: RIP %s: %s %s (from %08x)", api, e, msg,
               nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    }
    return 0;
}

void nc_rtl_register(NcKernel *k)
{
    nc_kernel_impl(k, "RtlAppendStringToString", RtlAppendStringToString);
    nc_kernel_impl(k, "RtlAppendUnicodeStringToString", RtlAppendUnicodeStringToString);
    nc_kernel_impl(k, "RtlAppendUnicodeToString", RtlAppendUnicodeToString);
    nc_kernel_impl(k, "RtlCopyString", RtlCopyString);
    nc_kernel_impl(k, "RtlCopyUnicodeString", RtlCopyUnicodeString);
    nc_kernel_impl(k, "RtlCreateUnicodeString", RtlCreateUnicodeString);
    nc_kernel_impl(k, "RtlDowncaseUnicodeChar", RtlDowncaseUnicodeChar);
    nc_kernel_impl(k, "RtlDowncaseUnicodeString", RtlDowncaseUnicodeString);
    nc_kernel_impl(k, "RtlCompareUnicodeString", RtlCompareUnicodeString);
    nc_kernel_impl(k, "RtlEqualUnicodeString", RtlEqualUnicodeString);
    nc_kernel_impl(k, "RtlMultiByteToUnicodeN", RtlMultiByteToUnicodeN);
    nc_kernel_impl(k, "RtlMultiByteToUnicodeSize", RtlMultiByteToUnicodeSize);
    nc_kernel_impl(k, "RtlUnicodeToMultiByteN", RtlUnicodeToMultiByteN);
    nc_kernel_impl(k, "RtlUnicodeToMultiByteSize", RtlUnicodeToMultiByteSize);
    nc_kernel_impl(k, "RtlCharToInteger", RtlCharToInteger);
    nc_kernel_impl(k, "RtlUnicodeStringToInteger", RtlUnicodeStringToInteger);
    nc_kernel_impl(k, "RtlIntegerToChar", RtlIntegerToChar);
    nc_kernel_impl(k, "RtlIntegerToUnicodeString", RtlIntegerToUnicodeString);
    nc_kernel_impl(k, "RtlUlongByteSwap", RtlUlongByteSwap);
    nc_kernel_impl(k, "RtlUshortByteSwap", RtlUshortByteSwap);
    nc_kernel_impl(k, "RtlExtendedIntegerMultiply", RtlExtendedIntegerMultiply);
    nc_kernel_impl(k, "RtlExtendedLargeIntegerDivide", RtlExtendedLargeIntegerDivide);
    nc_kernel_impl(k, "RtlExtendedMagicDivide", RtlExtendedMagicDivide);
    nc_kernel_impl(k, "RtlMapGenericMask", RtlMapGenericMask);
    nc_kernel_impl(k, "RtlGetCallersAddress", RtlGetCallersAddress);
    nc_kernel_impl(k, "RtlWalkFrameChain", RtlWalkFrameChain);
    nc_kernel_impl(k, "RtlCaptureStackBackTrace", RtlCaptureStackBackTrace);
    nc_kernel_impl(k, "RtlSprintf", RtlSprintf);
    nc_kernel_impl(k, "RtlSnprintf", RtlSnprintf);
    nc_kernel_impl(k, "RtlVsprintf", RtlVsprintf);
    nc_kernel_impl(k, "RtlVsnprintf", RtlVsnprintf);
    nc_kernel_impl(k, "RtlAssert", RtlAssert);
    nc_kernel_impl(k, "RtlRip", RtlRip);

    nc_kernel_impl(k, "RtlInitAnsiString", RtlInitAnsiString);
    nc_kernel_impl(k, "RtlInitUnicodeString", RtlInitUnicodeString);
    nc_kernel_impl(k, "RtlCompareString", RtlCompareString);
    nc_kernel_impl(k, "RtlEqualString", RtlEqualString);
    nc_kernel_impl(k, "RtlCompareMemoryUlong", RtlCompareMemoryUlong);
    nc_kernel_impl(k, "RtlCompareMemory", RtlCompareMemory);
    nc_kernel_impl(k, "RtlZeroMemory", RtlZeroMemory);
    nc_kernel_impl(k, "RtlFillMemory", RtlFillMemory);
    nc_kernel_impl(k, "RtlFillMemoryUlong", RtlFillMemoryUlong);
    nc_kernel_impl(k, "RtlMoveMemory", RtlMoveMemory);
    nc_kernel_impl(k, "RtlLowerChar", RtlLowerChar);
    nc_kernel_impl(k, "RtlUpperChar", RtlUpperChar);
    nc_kernel_impl(k, "RtlUpcaseUnicodeChar", RtlUpcaseUnicodeChar);
    nc_kernel_impl(k, "RtlUpcaseUnicodeString", RtlUpcaseUnicodeString);
    nc_kernel_impl(k, "RtlUpcaseUnicodeToMultiByteN", RtlUpcaseUnicodeToMultiByteN);
    nc_kernel_impl(k, "RtlUpperString", RtlUpperString);
    nc_kernel_impl(k, "RtlAnsiStringToUnicodeString", RtlAnsiStringToUnicodeString);
    nc_kernel_impl(k, "RtlUnicodeStringToAnsiString", RtlUnicodeStringToAnsiString);
    nc_kernel_impl(k, "RtlFreeAnsiString", RtlFreeString);
    nc_kernel_impl(k, "RtlFreeUnicodeString", RtlFreeString);
    nc_kernel_impl(k, "RtlNtStatusToDosError", RtlNtStatusToDosError);
    nc_kernel_impl(k, "RtlTimeToTimeFields", RtlTimeToTimeFields);
    nc_kernel_impl(k, "RtlTimeFieldsToTime", RtlTimeFieldsToTime);
}

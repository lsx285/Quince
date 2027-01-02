#pragma once
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#include <ntstatus.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

#undef min
#undef max
#define countof(a) (sizeof(a) / sizeof((a)[0]))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))

NTSYSAPI NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG, LARGE_INTEGER *, ULONG *);
NTSYSAPI NTSTATUS NTAPI NtFsControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, ULONG, void *, ULONG, void *, ULONG);

[[noreturn]] void die(const char *fmt, ...);

static inline u16 rd16(const void *p) { u16 v; memcpy(&v, p, 2); return v; }
static inline u32 rd32(const void *p) { u32 v; memcpy(&v, p, 4); return v; }
static inline u64 rd64(const void *p) { u64 v; memcpy(&v, p, 8); return v; }
static inline u32 be32(const void *p) { return _byteswap_ulong(rd32(p)); }
static inline u64 be64(const void *p) { return _byteswap_uint64(rd64(p)); }
static inline u16 be16(const void *p) { return _byteswap_ushort(rd16(p)); }

typedef struct {
    const u8 *data;
    u64 size;
} View;

View map_handle(HANDLE f);
View map_file(const wchar_t *path);

size_t inflate_zlib(const u8 *src, size_t n, u8 *dst, size_t cap);
size_t xz_decode(const u8 *src, size_t n, u8 *dst, size_t cap);
size_t lzfse_decode(const u8 *src, size_t n, u8 *dst, size_t cap);
size_t lzvn_decode(const u8 *src, size_t n, u8 *dst, size_t cap);
size_t lzbitmap_decode(const u8 *src, size_t n, u8 *dst, size_t cap);

enum { S_FMT = 0170000, S_DIR = 0040000, S_REG = 0100000, S_LNK = 0120000 };

typedef struct HostRoot HostRoot;
HostRoot *host_root(const wchar_t *dir);
bool host_mkdir(HostRoot *r, const char *path, size_t len, u32 mode);
bool host_symlink(HostRoot *r, const char *path, size_t len, const char *target, size_t tlen);
bool host_link(HostRoot *r, const char *path, const char *target);
HANDLE host_create(HostRoot *r, const char *path, size_t len, u32 mode, u64 size);
bool host_write(HANDLE h, const void *data, u64 size, u64 offset);

void unxip(const wchar_t *archive, const wchar_t *out);
void apfs_extract(View image, const wchar_t *out);
void aea_decrypt(const u8 *p, u64 size, const wchar_t *key, HANDLE out);
void udif_expand(View v, HANDLE out);

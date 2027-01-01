#include "base.h"
#include <wincrypt.h>

typedef struct {
    const u8 *src;
    HANDLE out, slots, idle;
    volatile LONG pending;
} Dmg;

typedef struct {
    Dmg *d;
    u32 type;
    u64 at, size, off, packed;
} Run;

static void CALLBACK run_job(PTP_CALLBACK_INSTANCE, void *arg)
{
    Run *r = arg;
    Dmg *d = r->d;
    const u8 *s = d->src + r->off;
    u8 *buf = r->type == 1 ? nullptr : malloc(r->size + 64);
    size_t n = r->type == 1 ? r->packed
             : r->type == 0x80000005 ? inflate_zlib(s, r->packed, buf, r->size)
             : r->type == 0x80000007 ? lzfse_decode(s, r->packed, buf, r->size)
             : r->type == 0x80000008 ? xz_decode(s, r->packed, buf, r->size) : 0;
    if (n != r->size || !host_write(d->out, buf ? buf : s, n, r->at)) die("disk image run at %llu is corrupt (type %x)", r->at, r->type);
    free(buf);
    free(r);
    ReleaseSemaphore(d->slots, 1, nullptr);
    if (!InterlockedDecrement(&d->pending)) SetEvent(d->idle);
}

void udif_expand(View v, HANDLE out)
{
    const u8 *k = v.data + v.size - 512;
    if (v.size < 512 || memcmp(k, "koly", 4)) die("not a UDIF image");
    u64 xo = be64(k + 216), xn = be64(k + 224), data = be64(k + 24);
    if (xo + xn > v.size) die("disk image is truncated");
    char *xml = malloc(xn + 1);
    memcpy(xml, v.data + xo, xn);
    xml[xn] = 0;
    Dmg d = {v.data, out, CreateSemaphoreW(nullptr, 64, 64, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr), 1};
    char *p = strstr(xml, "<key>blkx</key>"), *stop = p ? strstr(p, "</array>") : nullptr;
    if (!stop) die("disk image has no block table");
    while ((p = strstr(p, "<data>")) && p < stop) {
        char *e = strstr(p += 6, "</data>");
        DWORD n = (DWORD)(e - p);
        u8 *m = malloc(n);
        if (!CryptStringToBinaryA(p, n, CRYPT_STRING_BASE64, m, &n, nullptr, nullptr) || n < 204 || memcmp(m, "mish", 4)) die("bad block table");
        u64 first = be64(m + 8);
        u32 runs = be32(m + 200);
        for (u32 i = 0; i < runs && 204 + (i + 1) * 40 <= n; i++) {
            const u8 *r = m + 204 + i * 40;
            u32 type = be32(r);
            if (type == 0 || type == 2 || type == 0x7FFFFFFE) continue;
            if (type == 0xFFFFFFFF) break;
            Run *j = malloc(sizeof *j);
            *j = (Run){&d, type, (first + be64(r + 8)) * 512, be64(r + 16) * 512, data + be64(r + 24), be64(r + 32)};
            if (j->off + j->packed > v.size) die("disk image is truncated");
            WaitForSingleObject(d.slots, INFINITE);
            InterlockedIncrement(&d.pending);
            TrySubmitThreadpoolCallback(run_job, j, nullptr);
        }
        free(m);
        p = e;
    }
    if (InterlockedDecrement(&d.pending)) WaitForSingleObject(d.idle, INFINITE);
    free(xml);
}

#include "base.h"
#include <bcrypt.h>
#include <winhttp.h>
#include <wincrypt.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")

static BCRYPT_ALG_HANDLE aes_ecb, aes_gcm;

typedef struct {
    const void *p;
    size_t n;
} Part;

static void hmac(const u8 *key, u32 klen, const Part *part, u32 n, u8 out[32])
{
    BCRYPT_HASH_HANDLE h;
    BCryptCreateHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, &h, nullptr, 0, (u8 *)key, klen, 0);
    for (u32 i = 0; i < n; i++) BCryptHashData(h, (u8 *)part[i].p, (ULONG)part[i].n, 0);
    BCryptFinishHash(h, out, 32, 0);
    BCryptDestroyHash(h);
}

static void expand(const u8 prk[32], const u8 *info, size_t ilen, u8 *out, u32 len)
{
    u8 t[32];
    for (u8 i = 1; len; i++) {
        hmac(prk, 32, (Part[]){{t, i > 1 ? 32 : 0}, {info, ilen}, {&i, 1}}, 3, t);
        u32 n = min(len, 32u);
        memcpy(out, t, n);
        out += n;
        len -= n;
    }
}

static void hkdf(const u8 *ikm, const u8 *salt, u32 slen, const void *info, size_t ilen, u8 *out, u32 len)
{
    u8 prk[32];
    hmac(salt, slen, &(Part){ikm, 32}, 1, prk);
    expand(prk, info, ilen, out, len);
}

static void aes_ctr(const u8 key[32], const u8 iv[16], const u8 *src, u8 *dst, size_t n)
{
    BCRYPT_KEY_HANDLE k;
    BCryptGenerateSymmetricKey(aes_ecb, &k, nullptr, 0, (u8 *)key, 32, 0);
    u64 hi = be64(iv), lo = be64(iv + 8);
    u64 ks[1024];
    for (size_t at = 0; at < n;) {
        size_t c = min(n - at, sizeof ks);
        for (u32 i = 0; i < (c + 15) / 16; i++) {
            ks[i * 2] = _byteswap_uint64(hi);
            ks[i * 2 + 1] = _byteswap_uint64(lo);
            hi += !++lo;
        }
        ULONG got, len = (ULONG)((c + 15) & ~15ull);
        BCryptEncrypt(k, (u8 *)ks, len, nullptr, nullptr, 0, (u8 *)ks, len, &got, 0);
        for (size_t i = 0; i < c; i++) dst[at + i] = src[at + i] ^ ((u8 *)ks)[i];
        at += c;
    }
    BCryptDestroyKey(k);
}

static bool open_box(const u8 k[80], const u8 *tag, Part salt, const u8 *src, u8 *dst, size_t n)
{
    u8 mac[32];
    u64 slen = salt.n;
    hmac(k, 32, (Part[]){salt, {src, n}, {&slen, 8}}, 3, mac);
    if (memcmp(mac, tag, 32)) return false;
    aes_ctr(k + 32, k + 64, src, dst, n);
    return true;
}

static u32 base64(const char *s, size_t n, u8 *out, u32 cap)
{
    DWORD len = cap;
    return CryptStringToBinaryA(s, (DWORD)n, CRYPT_STRING_BASE64_ANY, out, &len, nullptr, nullptr) ? len : 0;
}

static u32 json_b64(const char *js, size_t n, const char *key, u8 *out, u32 cap)
{
    char buf[4096];
    if (n >= sizeof buf) return 0;
    memcpy(buf, js, n);
    buf[n] = 0;
    char *p = strstr(buf, key), *q;
    if (!p || !(p = strchr(p + strlen(key) + 1, '"')) || !(q = strchr(++p, '"'))) return 0;
    return base64(p, q - p, out, cap);
}

static u32 http_get(const char *url, size_t n, u8 *out, u32 cap)
{
    wchar_t w[1024], host[256], path[512];
    w[MultiByteToWideChar(CP_UTF8, 0, url, (int)n, w, 1023)] = 0;
    URL_COMPONENTS u = {sizeof u, .lpszHostName = host, .dwHostNameLength = 256, .lpszUrlPath = path, .dwUrlPathLength = 512};
    if (!WinHttpCrackUrl(w, 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return 0;
    size_t hl = wcslen(host);
    if (hl < 10 || wcscmp(host + hl - 10, L".apple.com")) return 0;
    HINTERNET s = WinHttpOpen(L"quince", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    HINTERNET c = WinHttpConnect(s, host, u.nPort, 0);
    HINTERNET r = WinHttpOpenRequest(c, L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);
    DWORD status = 0, len = sizeof status, got, total = 0;
    if (WinHttpSendRequest(r, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr) &&
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr) && status == 200)
        while (total < cap && WinHttpReadData(r, out + total, cap - total, &got) && got) total += got;
    WinHttpCloseHandle(r);
    WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return total;
}

static void labeled_extract(const u8 *salt, u32 slen, const u8 *suite, u32 sn, const char *label, const void *ikm, size_t n, u8 out[32])
{
    hmac(salt, slen, (Part[]){{"HPKE-v1", 7}, {suite, sn}, {label, strlen(label)}, {ikm, n}}, 4, out);
}

static void labeled_expand(const u8 prk[32], const u8 *suite, u32 sn, const char *label, const void *info, size_t n, u8 *out, u32 len)
{
    u8 b[512] = {(u8)(len >> 8), (u8)len}, *p = b + 2;
    memcpy(p, "HPKE-v1", 7), p += 7;
    memcpy(p, suite, sn), p += sn;
    memcpy(p, label, strlen(label)), p += strlen(label);
    memcpy(p, info, n), p += n;
    expand(prk, b, p - b, out, len);
}

static bool hpke_open(const u8 *der, u32 dn, const u8 enc[65], const u8 *ct, u32 cn, u8 key[32])
{
    const u8 *d = nullptr, *pub = nullptr;
    for (u32 i = 0; i + 68 <= dn + 34u && i + 34 <= dn; i++) {
        if (!d && der[i] == 4 && der[i + 1] == 32) d = der + i + 2;
        if (d && i + 68 <= dn && der[i] == 3 && der[i + 1] == 66 && !der[i + 2] && der[i + 3] == 4) pub = der + i + 3;
    }
    if (!d || !pub) return false;
    struct {
        BCRYPT_ECCKEY_BLOB h;
        u8 xy[64], d[32];
    } priv = {{BCRYPT_ECDH_PRIVATE_P256_MAGIC, 32}}, peer = {{BCRYPT_ECDH_PUBLIC_P256_MAGIC, 32}};
    memcpy(priv.xy, pub + 1, 64);
    memcpy(priv.d, d, 32);
    memcpy(peer.xy, enc + 1, 64);
    BCRYPT_KEY_HANDLE sk, pk, gk;
    BCRYPT_SECRET_HANDLE sec;
    u8 dh[32], ctx[130], shared[32], prk[32], sched[65] = {}, k[32], nonce[12];
    ULONG got;
    if (BCryptImportKeyPair(BCRYPT_ECDH_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPRIVATE_BLOB, &sk, (u8 *)&priv, sizeof priv, 0) ||
        BCryptImportKeyPair(BCRYPT_ECDH_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPUBLIC_BLOB, &pk, (u8 *)&peer, sizeof peer - 32, 0) ||
        BCryptSecretAgreement(sk, pk, &sec, 0) || BCryptDeriveKey(sec, BCRYPT_KDF_RAW_SECRET, nullptr, dh, 32, &got, 0)) return false;
    for (u32 i = 0; i < 16; i++) {
        u8 t = dh[i];
        dh[i] = dh[31 - i];
        dh[31 - i] = t;
    }
    static const u8 kem[] = {'K', 'E', 'M', 0, 0x10}, suite[] = {'H', 'P', 'K', 'E', 0, 0x10, 0, 1, 0, 2};
    memcpy(ctx, enc, 65);
    memcpy(ctx + 65, pub, 65);
    labeled_extract(nullptr, 0, kem, 5, "eae_prk", dh, 32, prk);
    labeled_expand(prk, kem, 5, "shared_secret", ctx, 130, shared, 32);
    labeled_extract(nullptr, 0, suite, 10, "psk_id_hash", "", 0, sched + 1);
    labeled_extract(nullptr, 0, suite, 10, "info_hash", "", 0, sched + 33);
    labeled_extract(shared, 32, suite, 10, "secret", "", 0, prk);
    labeled_expand(prk, suite, 10, "key", sched, 65, k, 32);
    labeled_expand(prk, suite, 10, "base_nonce", sched, 65, nonce, 12);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce;
    info.cbNonce = 12;
    info.pbTag = (u8 *)ct + cn - 16;
    info.cbTag = 16;
    BCryptGenerateSymmetricKey(aes_gcm, &gk, nullptr, 0, k, 32, 0);
    return cn == 48 && !BCryptDecrypt(gk, (u8 *)ct, 32, &info, nullptr, 0, key, 32, &got, 0);
}

static void fetch_key(const u8 *auth, u32 n, u8 key[32])
{
    Part url = {}, resp = {};
    for (u32 at = 0; at + 4 <= n;) {
        u32 len = rd32(auth + at);
        if (len < 5 || at + len > n) break;
        const char *name = (const char *)auth + at + 4;
        size_t nl = strnlen(name, len - 4) + 1;
        Part v = {name + nl, len - 4 - nl};
        if (!strcmp(name, "com.apple.wkms.fcs-key-url")) url = v;
        if (!strcmp(name, "com.apple.wkms.fcs-response")) resp = v;
        at += len;
    }
    u8 pem[4096], der[1024], enc[128], ct[128];
    if (!url.p || !resp.p) die("image has no public key reference");
    u32 pn = http_get(url.p, url.n, pem, sizeof pem), dn = 0, cn = json_b64(resp.p, resp.n, "\"wrapped-key\"", ct, sizeof ct);
    if (!pn) die("cannot fetch the image key");
    DWORD len = sizeof der;
    if (CryptStringToBinaryA((char *)pem, pn, CRYPT_STRING_BASE64HEADER, der, &len, nullptr, nullptr)) dn = len;
    if (json_b64(resp.p, resp.n, "\"enc-request\"", enc, sizeof enc) != 65 || !hpke_open(der, dn, enc, ct, cn, key)) die("cannot unwrap the image key");
}

typedef struct {
    HANDLE out, idle;
    volatile LONG pending;
    u32 algo, check;
    HANDLE slots;
} Aea;

typedef struct {
    Aea *a;
    u8 key[32];
    const u8 *src, *tag;
    u32 index, raw, packed;
    u64 off;
} Segment;

static void CALLBACK segment_job(PTP_CALLBACK_INSTANCE, void *arg)
{
    Segment *s = arg;
    Aea *a = s->a;
    u8 info[10] = "AEA_SK", k[80], *buf = malloc((size_t)s->packed + s->raw + 64), *plain = buf;
    memcpy(info + 6, &s->index, 4);
    hkdf(s->key, nullptr, 0, info, 10, k, 80);
    if (!open_box(k, s->tag, (Part){}, s->src, buf, s->packed)) die("image segment at %llu fails authentication", s->off);
    if (s->packed != s->raw) {
        plain = buf + s->packed;
        size_t got = a->algo == 'e' ? lzfse_decode(buf, s->packed, plain, s->raw) : a->algo == 'x' ? xz_decode(buf, s->packed, plain, s->raw)
                   : a->algo == 'z' ? inflate_zlib(buf, s->packed, plain, s->raw) : 0;
        if (got != s->raw) die("image segment at %llu does not decompress (%c)", s->off, a->algo);
    }
    if (!host_write(a->out, plain, s->raw, s->off)) die("write failed");
    free(buf);
    free(s);
    ReleaseSemaphore(a->slots, 1, nullptr);
    if (!InterlockedDecrement(&a->pending)) SetEvent(a->idle);
}

void aea_decrypt(const u8 *p, u64 size, const wchar_t *key, HANDLE out)
{
    BCryptOpenAlgorithmProvider(&aes_ecb, BCRYPT_AES_ALGORITHM, nullptr, 0);
    BCryptSetProperty(aes_ecb, BCRYPT_CHAINING_MODE, (u8 *)BCRYPT_CHAIN_MODE_ECB, sizeof BCRYPT_CHAIN_MODE_ECB, 0);
    BCryptOpenAlgorithmProvider(&aes_gcm, BCRYPT_AES_ALGORITHM, nullptr, 0);
    BCryptSetProperty(aes_gcm, BCRYPT_CHAINING_MODE, (u8 *)BCRYPT_CHAIN_MODE_GCM, sizeof BCRYPT_CHAIN_MODE_GCM, 0);
    if (size < 164 || memcmp(p, "AEA1", 4) || p[4] != 1) die("not a symmetric AEA image");
    u32 alen = rd32(p + 8);
    const u8 *auth = p + 12, *salt = auth + alen, *root = salt + 32, *tag = root + 80, *at = tag + 32;
    if (164ull + alen > size) die("image is truncated");
    u8 user[32], main[32], k[80], hdr[48], info[11] = "AEA_AMK";
    if (!key) fetch_key(auth, alen, user);
    else if (!CryptStringToBinaryW(key, 0, CRYPT_STRING_BASE64, user, &(DWORD){sizeof user}, nullptr, nullptr)) die("bad image key");
    memcpy(info + 7, p + 4, 4);
    hkdf(user, salt, 32, info, 11, main, 32);
    hkdf(main, nullptr, 0, "AEA_RHEK", 8, k, 80);
    u8 *sd = malloc(32 + alen);
    memcpy(sd, tag, 32);
    memcpy(sd + 32, auth, alen);
    if (!open_box(k, root, (Part){sd, 32 + alen}, root + 32, hdr, 48)) die("image root header fails authentication");
    free(sd);
    u64 total = rd64(hdr);
    u32 segment = rd32(hdr + 16), per = rd32(hdr + 20), check = hdr[25] == 0 ? 0 : hdr[25] == 1 ? 8 : 32, ent = 8 + check, hn = ent * per;
    printf("%llu MB, %u KB segments, algorithm %c\n", total >> 20, segment >> 10, hdr[24]);
    Aea a = {out, CreateEventW(nullptr, TRUE, FALSE, nullptr), 1, hdr[24], check, CreateSemaphoreW(nullptr, 256, 256, nullptr)};
    u8 *table = malloc(hn);
    u64 off = 0;
    for (u32 c = 0; off < total; c++) {
        u8 ci[10] = "AEA_CK", ck[32];
        memcpy(ci + 6, &c, 4);
        if (at + hn + 32 + 32ull * per > p + size) die("image is truncated");
        hkdf(main, nullptr, 0, ci, 10, ck, 32);
        hkdf(ck, nullptr, 0, "AEA_CHEK", 8, k, 80);
        const u8 *next = at + hn, *tags = next + 32, *body = tags + 32ull * per;
        if (!open_box(k, tag, (Part){next, 32 + 32ull * per}, at, table, hn)) die("image cluster %u fails authentication", c);
        for (u32 i = 0; i < per && off < total; i++) {
            u32 raw = rd32(table + i * ent), packed = rd32(table + i * ent + 4);
            if (!raw) continue;
            if (body + packed > p + size) die("image is truncated");
            Segment *s = malloc(sizeof *s);
            *s = (Segment){&a, {}, body, tags + 32ull * i, i, raw, packed, off};
            memcpy(s->key, ck, 32);
            WaitForSingleObject(a.slots, INFINITE);
            InterlockedIncrement(&a.pending);
            TrySubmitThreadpoolCallback(segment_job, s, nullptr);
            body += packed;
            off += raw;
        }
        tag = next;
        at = body;
    }
    if (InterlockedDecrement(&a.pending)) WaitForSingleObject(a.idle, INFINITE);
    free(table);
}

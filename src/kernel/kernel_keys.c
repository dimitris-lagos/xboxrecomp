/*
 * kernel_keys.c - Console key material behind the key data exports
 *
 * Why this exists:
 *   XAPI signs save games with HMAC-SHA1, keyed from two kernel data exports.
 *   XboxSignatureKey is per title: on a console the kernel derives it when it
 *   loads the XBE, as HMAC-SHA1(XboxCertificateKey, certificate.SignatureKey)
 *   truncated to 16 bytes, where XboxCertificateKey is a constant inside the
 *   retail kernel. XboxHDKey is per console: the HDD key from its EEPROM,
 *   applied as an outer HMAC that makes a "NoCopy" signature console-bound.
 *   The runtime exported zeros for both, so a recompiled title computed
 *   signatures no console would accept and rejected the saves a console had
 *   written.
 *
 *   Neither value can ship with the toolkit. The certificate key is
 *   Microsoft's and the HDD key is the user's; both come from the user's own
 *   console, through a local key file that RECOMP_XBOX_KEYS names, and only
 *   then. Nothing here prints a key, a file path or a
 *   line of the file: diagnostics carry a line number and a reason, and a
 *   loaded key is only ever named by the first 8 hex digits of its SHA-256.
 *
 * Order matters: the title signs during its earliest profile and settings
 * loads, so the exports are filled from kernel_data_init(), before the entry
 * point runs. Without a key file the exports stay zero exactly as before and
 * one notice says how to enable real-console signatures.
 */

#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern ptrdiff_t g_xbox_mem_offset;

#define KEYS_LOG_PREFIX "  Console keys: "

/* The XBE header is copied to XBOX_BASE_ADDRESS with its size capped at
 * 64 KB (xbox_MemoryLayoutInit); the certificate must lie inside that copy. */
#define XBE_HEADER_COPY_MAX     0x10000u
#define XBE_HDR_MAGIC           0x48454258u     /* "XBEH" */
#define XBE_HDR_BASE_ADDRESS    0x104u
#define XBE_HDR_CERT_ADDRESS    0x118u
#define XBE_CERT_SIGNATURE_KEY  0x0C0u
#define XBE_CERT_ALT_SIG_KEYS   0x0D0u
#define XBE_CERT_KEYS_END       (XBE_CERT_ALT_SIG_KEYS + 16 * XBOX_KEY_SIZE)

/* The key file is a handful of short lines; anything bigger is not one. */
#define KEYS_FILE_MAX           4096

/* -- Scrubbing ----------------------------------------------
 *
 * memset on a buffer that is about to go out of scope is exactly what an
 * optimiser removes. The volatile store is the portable way to keep it. */
void xbox_KeysWipe(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--)
        *v++ = 0;
}

/* -- SHA-256, fingerprints only -----------------------------
 *
 * Nothing the title calls uses SHA-256; this is here so a log line can name
 * a key without revealing it. 8 hex digits of SHA-256 identify a key to the
 * user who has the file (a mismatch means a typo or a stale file) and give
 * nothing to anyone else. */

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static uint32_t sha256_rotr(uint32_t v, int n)
{
    return (v >> n) | (v << (32 - n));
}

static void sha256_block(uint32_t h[8], const unsigned char blk[64])
{
    uint32_t w[64], a, b, c, d, e, f, g, hh;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)blk[i * 4] << 24 | (uint32_t)blk[i * 4 + 1] << 16
             | (uint32_t)blk[i * 4 + 2] << 8 | (uint32_t)blk[i * 4 + 3];
    for (; i < 64; i++) {
        uint32_t s0 = sha256_rotr(w[i - 15], 7) ^ sha256_rotr(w[i - 15], 18)
                    ^ (w[i - 15] >> 3);
        uint32_t s1 = sha256_rotr(w[i - 2], 17) ^ sha256_rotr(w[i - 2], 19)
                    ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        uint32_t s1 = sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    xbox_KeysWipe(w, sizeof w);
}

static void sha256(const void *data, size_t len, unsigned char out[32])
{
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const unsigned char *p = (const unsigned char *)data;
    unsigned char blk[64];
    uint64_t bits = (uint64_t)len * 8;
    size_t rest, i;

    while (len >= 64) {
        sha256_block(h, p);
        p += 64;
        len -= 64;
    }
    rest = len;
    memcpy(blk, p, rest);
    blk[rest++] = 0x80;
    if (rest > 56) {
        memset(blk + rest, 0, 64 - rest);
        sha256_block(h, blk);
        rest = 0;
    }
    memset(blk + rest, 0, 56 - rest);
    for (i = 0; i < 8; i++)
        blk[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_block(h, blk);
    for (i = 0; i < 8; i++) {
        out[i * 4]     = (unsigned char)(h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)h[i];
    }
    xbox_KeysWipe(blk, sizeof blk);
}

void xbox_KeysFingerprint(const void *data, size_t len, char out[XBOX_KEY_FINGERPRINT_CHARS])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char digest[32];
    int i;

    sha256(data, len, digest);
    for (i = 0; i < 4; i++) {
        out[i * 2]     = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 15];
    }
    out[8] = 0;
    xbox_KeysWipe(digest, sizeof digest);
}

/* -- Derivation ---------------------------------------------
 *
 * The kernel's own HMAC-SHA1 (XcHMAC) is the primitive XAPI builds its
 * signatures on, so the derived key is computed with the same code the title
 * will later run against it. */
void xbox_KeysDeriveSignatureKey(const UCHAR *certificate_key,
                                 const UCHAR *certificate_field,
                                 UCHAR *out)
{
    UCHAR digest[20];

    xbox_XcHMAC(certificate_key, XBOX_KEY_SIZE, certificate_field, XBOX_KEY_SIZE,
                NULL, 0, digest);
    memcpy(out, digest, XBOX_KEY_SIZE);
    xbox_KeysWipe(digest, sizeof digest);
}

/* -- Key file -----------------------------------------------
 *
 *   # comment
 *   XboxCertificateKey = <32 hex digits>
 *   XboxHDKey          = <32 hex digits>
 *   XboxSignatureKey   = <32 hex digits>   (optional, overrides the derivation)
 *
 * Unknown names are rejected rather than skipped: a misspelt name that fell
 * through silently would leave an export at zero and read as "corrupt save".
 * The diagnostics name the line, never its text, because the text is the key. */

static const struct {
    const char *name;
    unsigned    bit;
    size_t      offset;
} s_key_names[] = {
    { "XboxCertificateKey", XBOX_KEY_HAVE_CERTIFICATE, offsetof(XBOX_CONSOLE_KEYS, CertificateKey) },
    { "XboxHDKey",          XBOX_KEY_HAVE_HD,          offsetof(XBOX_CONSOLE_KEYS, HDKey) },
    { "XboxSignatureKey",   XBOX_KEY_HAVE_SIGNATURE,   offsetof(XBOX_CONSOLE_KEYS, SignatureKey) },
};

static int keys_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

static int keys_hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Case-insensitive match of [s, s+n) against a name. Locale-free on
 * purpose: strcasecmp/_stricmp differ by host and honour the C locale. */
static int keys_name_is(const char *s, size_t n, const char *name)
{
    size_t i;

    for (i = 0; i < n; i++) {
        char a = s[i], b = name[i];
        if (!b)
            return 0;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return name[n] == 0;
}

/* One line, already stripped of its comment. Returns NULL when it was taken,
 * else the reason it was not. An empty line is taken. */
static const char *keys_parse_line(const char *line, size_t len, XBOX_CONSOLE_KEYS *keys)
{
    const char *eq, *name, *value;
    size_t name_len, value_len, k, i;
    UCHAR *dst;

    while (len && keys_is_space(line[0])) { line++; len--; }
    while (len && keys_is_space(line[len - 1])) len--;
    if (!len)
        return NULL;

    eq = memchr(line, '=', len);
    if (!eq)
        return "no '=' separator";

    name = line;
    name_len = (size_t)(eq - line);
    while (name_len && keys_is_space(name[name_len - 1])) name_len--;
    value = eq + 1;
    value_len = len - (size_t)(value - line);
    while (value_len && keys_is_space(value[0])) { value++; value_len--; }

    for (k = 0; k < sizeof s_key_names / sizeof s_key_names[0]; k++)
        if (keys_name_is(name, name_len, s_key_names[k].name))
            break;
    if (k == sizeof s_key_names / sizeof s_key_names[0])
        return "unknown key name";
    if (keys->Present & s_key_names[k].bit)
        return "key named twice";
    if (value_len != 2 * XBOX_KEY_SIZE)
        return "value is not 32 hex digits";

    dst = (UCHAR *)keys + s_key_names[k].offset;
    for (i = 0; i < XBOX_KEY_SIZE; i++) {
        int hi = keys_hex_value(value[i * 2]);
        int lo = keys_hex_value(value[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            xbox_KeysWipe(dst, XBOX_KEY_SIZE);
            return "value is not 32 hex digits";
        }
        dst[i] = (UCHAR)(hi << 4 | lo);
    }
    keys->Present |= s_key_names[k].bit;
    return NULL;
}

int xbox_KeysParse(const char *text, XBOX_CONSOLE_KEYS *keys)
{
    int rejected = 0;
    int line_no = 0;

    /* A UTF-8 byte order mark, which some editors prepend, would otherwise
     * turn the first name into an unknown one. */
    if (strncmp(text, "\xEF\xBB\xBF", 3) == 0)
        text += 3;

    while (*text) {
        const char *end = strchr(text, '\n');
        size_t len = end ? (size_t)(end - text) : strlen(text);
        const char *hash = memchr(text, '#', len);
        const char *why;

        line_no++;
        why = keys_parse_line(text, hash ? (size_t)(hash - text) : len, keys);
        if (why) {
            rejected++;
            fprintf(stderr, KEYS_LOG_PREFIX "line %d ignored: %s\n", line_no, why);
        }
        if (!end)
            break;
        text = end + 1;
    }
    return rejected;
}

int xbox_KeysLoadFile(const char *path, XBOX_CONSOLE_KEYS *keys)
{
    char text[KEYS_FILE_MAX + 1];
    size_t got;
    FILE *f;

    f = fopen(path, "rb");
    if (!f)
        return 0;
    got = fread(text, 1, KEYS_FILE_MAX + 1, f);
    fclose(f);

    if (got > KEYS_FILE_MAX) {
        /* Not a key file. Say so without reading further. */
        fprintf(stderr, KEYS_LOG_PREFIX "key file is larger than %d bytes; ignored\n",
                KEYS_FILE_MAX);
        xbox_KeysWipe(text, sizeof text);
        return 1;
    }
    text[got] = 0;
    /* An embedded NUL would end the parse early and hide what follows. */
    if (strlen(text) != got)
        fprintf(stderr, KEYS_LOG_PREFIX "key file contains a NUL byte; lines after it ignored\n");
    xbox_KeysParse(text, keys);
    xbox_KeysWipe(text, sizeof text);
    return 1;
}

/* -- Installing into the exports ----------------------------
 *
 * The exports live in the kernel data area of guest memory, where the title
 * reads them through its thunk table. That is unavoidable -- the real kernel
 * exposes the same bytes to the title -- so the only copies worth guarding
 * are the host-side ones, and those are wiped. */

static UCHAR *keys_export(uint32_t kdata_offset)
{
    return (UCHAR *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + kdata_offset) + g_xbox_mem_offset);
}

/* The loaded XBE's certificate, or NULL when the header at XBOX_BASE_ADDRESS
 * is not one (a harness with no image) or does not reach the key fields. */
static const UCHAR *keys_certificate(void)
{
    const UCHAR *hdr = (const UCHAR *)((uintptr_t)XBOX_BASE_ADDRESS + g_xbox_mem_offset);
    uint32_t magic, base, cert_va, cert_off, cert_size;

    memcpy(&magic, hdr, 4);
    /* The identity layout keeps the executable's "MZ" in the guest's copy;
     * the magic as loaded says whether it is an XBE. */
    if (magic != XBE_HDR_MAGIC && xbox_XbeHeaderMagic() != XBE_HDR_MAGIC)
        return NULL;
    memcpy(&base, hdr + XBE_HDR_BASE_ADDRESS, 4);
    memcpy(&cert_va, hdr + XBE_HDR_CERT_ADDRESS, 4);
    if (cert_va < base)
        return NULL;
    cert_off = cert_va - base;
    if (cert_off > XBE_HEADER_COPY_MAX - XBE_CERT_KEYS_END)
        return NULL;
    /* The certificate's own Size field: a certificate too old to carry the
     * key fields reports it, and so does a header whose copy stopped short. */
    memcpy(&cert_size, hdr + cert_off, 4);
    if (cert_size < XBE_CERT_KEYS_END)
        return NULL;
    return hdr + cert_off;
}

void xbox_KeysInstall(const XBOX_CONSOLE_KEYS *keys)
{
    const UCHAR *cert = keys_certificate();
    char fp[XBOX_KEY_FINGERPRINT_CHARS];
    UCHAR derived[XBOX_KEY_SIZE];
    int i;

    if (keys->Present & XBOX_KEY_HAVE_HD) {
        memcpy(keys_export(KDATA_HD_KEY), keys->HDKey, XBOX_KEY_SIZE);
        xbox_KeysFingerprint(keys->HDKey, XBOX_KEY_SIZE, fp);
        fprintf(stderr, KEYS_LOG_PREFIX "XboxHDKey from the key file (fp %s)\n", fp);
    } else {
        /* XAPI treats an all-zero XboxHDKey as "ask the EEPROM" and keys the
         * NoCopy layer from that image instead: a stable signature no console
         * shares, with nothing in the log to say why. Name it here. */
        fprintf(stderr, KEYS_LOG_PREFIX "XboxHDKey not in the key file; NoCopy "
                        "signatures will use the EEPROM fallback and not match the console\n");
    }

    if (keys->Present & XBOX_KEY_HAVE_SIGNATURE) {
        memcpy(keys_export(KDATA_SIGNATURE_KEY), keys->SignatureKey, XBOX_KEY_SIZE);
        xbox_KeysFingerprint(keys->SignatureKey, XBOX_KEY_SIZE, fp);
        fprintf(stderr, KEYS_LOG_PREFIX "XboxSignatureKey from the key file (fp %s)\n", fp);
    } else if ((keys->Present & XBOX_KEY_HAVE_CERTIFICATE) && cert) {
        xbox_KeysDeriveSignatureKey(keys->CertificateKey, cert + XBE_CERT_SIGNATURE_KEY, derived);
        memcpy(keys_export(KDATA_SIGNATURE_KEY), derived, XBOX_KEY_SIZE);
        xbox_KeysFingerprint(derived, XBOX_KEY_SIZE, fp);
        fprintf(stderr, KEYS_LOG_PREFIX "XboxSignatureKey derived from the XBE "
                        "certificate (fp %s)\n", fp);
    } else if (keys->Present & XBOX_KEY_HAVE_CERTIFICATE) {
        fprintf(stderr, KEYS_LOG_PREFIX "no XBE certificate in guest memory; "
                        "XboxSignatureKey left zero\n");
    } else {
        fprintf(stderr, KEYS_LOG_PREFIX "neither XboxCertificateKey nor XboxSignatureKey "
                        "in the key file; XboxSignatureKey left zero\n");
    }

    if ((keys->Present & XBOX_KEY_HAVE_CERTIFICATE) && cert) {
        UCHAR *alt = keys_export(KDATA_ALT_SIGNATURE_KEYS);
        for (i = 0; i < 16; i++)
            xbox_KeysDeriveSignatureKey(keys->CertificateKey,
                                        cert + XBE_CERT_ALT_SIG_KEYS + i * XBOX_KEY_SIZE,
                                        alt + i * XBOX_KEY_SIZE);
        xbox_KeysFingerprint(alt, 16 * XBOX_KEY_SIZE, fp);
        fprintf(stderr, KEYS_LOG_PREFIX "XboxAlternateSignatureKeys derived (fp %s)\n", fp);
    }

    xbox_KeysWipe(derived, sizeof derived);
}

void xbox_KeysInit(void)
{
    XBOX_CONSOLE_KEYS keys;
    const char *env = getenv("RECOMP_XBOX_KEYS");

    memset(&keys, 0, sizeof keys);

    /* Only an explicit path. No default location: one beside the saves would
     * travel with every copy of them a player shares. */
    if (!env || !*env) {
        fprintf(stderr, KEYS_LOG_PREFIX "none; save signatures will not match a console. "
                        "Point RECOMP_XBOX_KEYS at a key file (see README, \"Console keys\")\n");
        return;
    }
    if (!xbox_KeysLoadFile(env, &keys)) {
        fprintf(stderr, KEYS_LOG_PREFIX "RECOMP_XBOX_KEYS names a file that cannot be "
                        "read; save signatures will not match a console\n");
        return;
    }
    if (!keys.Present) {
        fprintf(stderr, KEYS_LOG_PREFIX "the key file holds no usable key; save signatures "
                        "will not match a console\n");
        return;
    }

    xbox_KeysInstall(&keys);
    xbox_KeysWipe(&keys, sizeof keys);
}

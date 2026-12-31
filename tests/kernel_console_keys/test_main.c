/*
 * Console keys behind the key data exports.
 *
 * XAPI signs save games with HMAC-SHA1 keyed from XboxSignatureKey (per
 * title, derived by the kernel from the XBE certificate and a kernel
 * constant) and XboxHDKey (per console). Both exports were zeros, so a
 * recompiled title's signatures matched no console's. kernel_keys.c fills
 * them from a local key file, and this test pins what that must and must not
 * do:
 *
 *   - the key file parses as documented, and a bad line is refused by line
 *     number without the line being echoed;
 *   - XboxSignatureKey is HMAC-SHA1(certificate key, certificate field)
 *     truncated to 16 bytes, checked against vectors computed independently
 *     (Python's hmac/hashlib) from synthetic keys;
 *   - a title reading the exports through its thunk table, the path
 *     xbox_kernel_bridge_init rewrites, sees those bytes;
 *   - nothing the runtime logs contains a key.
 *
 * Every key here is made up. Real console keys never appear in a test.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* XBOX_BASE_ADDRESS, KDATA_* */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (value && *value) setenv(name, value, 1); else unsetenv(name);
#endif
}

static int all_zero(const UCHAR *p, size_t n)
{
    while (n--) if (*p++) return 0;
    return 1;
}

/* Synthetic material. The derived vectors below were computed from these
 * with Python: hmac.new(key, field, hashlib.sha1).hexdigest()[:32]. */
static const UCHAR CERT_KEY[16] = {
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
};
static const char CERT_KEY_HEX[] = "101112131415161718191a1b1c1d1e1f";
static const UCHAR CERT_FIELD[16] = {
    0xa5, 0x5a, 0x0f, 0x1e, 0x2d, 0x3c, 0x4b, 0x5a,
    0x69, 0x78, 0x87, 0x96, 0xa5, 0xb4, 0xc3, 0xd2
};
static const UCHAR DERIVED[16] = {
    0xe2, 0xc0, 0x5d, 0x7b, 0xb9, 0x56, 0x3d, 0xde,
    0x93, 0x62, 0x7c, 0x29, 0xf8, 0xda, 0x4d, 0x77
};
static const UCHAR HD_KEY[16] = {
    0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
    0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10
};
static const char HD_KEY_HEX[] = "0123456789abcdeffedcba9876543210";
/* Alternate field i is 16 bytes of i; three of the 16 derived values. */
static const struct { int index; UCHAR key[16]; } ALT[] = {
    {  0, { 0xd2, 0x1b, 0x30, 0xca, 0x6e, 0x66, 0x38, 0xa1,
            0x9a, 0xea, 0x1a, 0x74, 0xc1, 0x60, 0xf8, 0xd6 } },
    {  5, { 0xd8, 0xba, 0xf5, 0x31, 0xb1, 0x18, 0x81, 0x6e,
            0x1b, 0xa1, 0xa3, 0xac, 0x5e, 0xdd, 0x26, 0xdb } },
    { 15, { 0xf6, 0x36, 0x40, 0x59, 0x41, 0x4e, 0xca, 0x15,
            0xaf, 0xd8, 0xe2, 0xdb, 0xdf, 0xfc, 0xde, 0xf2 } },
};
/* sha256(CERT_KEY)[:4], sha256(HD_KEY)[:4]: what the log may say. */
static const char FP_CERT_KEY[] = "fc2e2c73";
static const char FP_HD_KEY[]   = "411d3f1d";

static const char KEY_FILE[] = "console-keys-test.txt";
static const char LOG_FILE[] = "console-keys-test.log";

static int write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf) {
        size_t got = fread(buf, 1, (size_t)n, f);
        buf[got] = 0;
    }
    fclose(f);
    return buf;
}

static void to_upper(char *s)
{
    for (; *s; s++) if (*s >= 'a' && *s <= 'f') *s = (char)(*s - 'a' + 'A');
}

/* A header the loader would have copied to XBOX_BASE_ADDRESS: magic, base
 * address, certificate address, and a certificate with its Size and keys. */
static void build_xbe_header(uint8_t *mem)
{
    const uint32_t base = XBOX_BASE_ADDRESS, cert_va = XBOX_BASE_ADDRESS + 0x184;
    uint8_t *hdr = mem + XBOX_BASE_ADDRESS;
    uint8_t *cert = mem + cert_va;
    uint32_t cert_size = 0x1EC;
    int i;

    memcpy(hdr, "XBEH", 4);
    memcpy(hdr + 0x104, &base, 4);
    memcpy(hdr + 0x118, &cert_va, 4);
    memcpy(cert, &cert_size, 4);
    memcpy(cert + 0xC0, CERT_FIELD, 16);
    for (i = 0; i < 16; i++)
        memset(cert + 0xD0 + i * 16, i, 16);
}

int main(void)
{
    char detail[160];
    char fp[XBOX_KEY_FINGERPRINT_CHARS];

    setvbuf(stdout, NULL, _IONBF, 0);

    /* -- Fingerprints: SHA-256 against the FIPS 180 vectors ------- */
    {
        static const char msg56[] =
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        UCHAR seq[64];
        int i;
        for (i = 0; i < 64; i++) seq[i] = (UCHAR)i;

        xbox_KeysFingerprint("abc", 3, fp);
        check(strcmp(fp, "ba7816bf") == 0, "fingerprint(\"abc\") is ba7816bf", fp);
        xbox_KeysFingerprint("", 0, fp);
        check(strcmp(fp, "e3b0c442") == 0, "fingerprint(\"\") is e3b0c442", fp);
        xbox_KeysFingerprint(msg56, 56, fp);
        check(strcmp(fp, "248d6a61") == 0, "fingerprint(56-byte message) is 248d6a61", fp);
        xbox_KeysFingerprint(seq, 64, fp);
        check(strcmp(fp, "fdeab9ac") == 0, "fingerprint(64-byte message) is fdeab9ac", fp);
    }

    /* -- Derivation against the Python vector ---------------------- */
    {
        UCHAR out[16];
        xbox_KeysDeriveSignatureKey(CERT_KEY, CERT_FIELD, out);
        check(memcmp(out, DERIVED, 16) == 0,
              "XboxSignatureKey = HMAC-SHA1(cert key, cert field)[0..15]", NULL);
    }

    /* -- Parsing: valid text in every accepted spelling ------------ */
    {
        XBOX_CONSOLE_KEYS keys;
        int rejected;
        memset(&keys, 0, sizeof keys);
        rejected = xbox_KeysParse(
            "# console keys (synthetic)\r\n"
            "\r\n"
            "XboxCertificateKey = 101112131415161718191A1B1C1D1E1F   # upper case hex\n"
            "  xboxhdkey=0123456789abcdeffedcba9876543210\n"
            "XboxSignatureKey\t=\te2c05d7bb9563dde93627c29f8da4d77", &keys);
        snprintf(detail, sizeof detail, "%d rejected, present 0x%x", rejected, keys.Present);
        check(rejected == 0 && keys.Present == (XBOX_KEY_HAVE_CERTIFICATE | XBOX_KEY_HAVE_HD
                                                | XBOX_KEY_HAVE_SIGNATURE),
              "valid key file: every line taken", detail);
        check(memcmp(keys.CertificateKey, CERT_KEY, 16) == 0, "  XboxCertificateKey bytes", NULL);
        check(memcmp(keys.HDKey, HD_KEY, 16) == 0, "  XboxHDKey bytes", NULL);
        check(memcmp(keys.SignatureKey, DERIVED, 16) == 0, "  XboxSignatureKey bytes", NULL);

        /* An editor's UTF-8 byte order mark, and a file with no final newline. */
        memset(&keys, 0, sizeof keys);
        rejected = xbox_KeysParse("\xEF\xBB\xBFXboxHDKey = 0123456789abcdeffedcba9876543210", &keys);
        check(rejected == 0 && keys.Present == XBOX_KEY_HAVE_HD
              && memcmp(keys.HDKey, HD_KEY, 16) == 0,
              "a byte order mark and a missing final newline are tolerated", NULL);
    }

    /* -- Parsing: malformed lines are refused, the good one kept --- */
    {
        XBOX_CONSOLE_KEYS keys;
        int rejected;
        memset(&keys, 0, sizeof keys);
        rejected = xbox_KeysParse(
            "XboxHDKey 0123456789abcdeffedcba9876543210\n"      /* no '=' */
            "XboxHDKey = 0123456789abcdef\n"                    /* too short */
            "XboxHDKey = 0123456789abcdeffedcba98765432zz\n"    /* not hex */
            "HddKey = 0123456789abcdeffedcba9876543210\n"       /* unknown name */
            "XboxHDKey = 0123456789abcdeffedcba9876543210\n"    /* good */
            "XboxHDKey = ffffffffffffffffffffffffffffffff\n",   /* twice */
            &keys);
        snprintf(detail, sizeof detail, "%d rejected, present 0x%x", rejected, keys.Present);
        check(rejected == 5 && keys.Present == XBOX_KEY_HAVE_HD,
              "malformed key file: five lines refused, one taken", detail);
        check(memcmp(keys.HDKey, HD_KEY, 16) == 0,
              "  the taken line's bytes, not the duplicate's", NULL);
        check(all_zero(keys.CertificateKey, 16) && all_zero(keys.SignatureKey, 16),
              "  refused lines leave nothing behind", NULL);
    }

    /* -- Loading: a missing file is reported as such, keys untouched - */
    {
        XBOX_CONSOLE_KEYS keys;
        int loaded;
        memset(&keys, 0, sizeof keys);
        remove(KEY_FILE);
        loaded = xbox_KeysLoadFile(KEY_FILE, &keys);
        check(loaded == 0 && keys.Present == 0, "missing key file: not loaded", NULL);
    }

    /* -- Through the bridge: a title reading the exports ----------- */
    {
        const uint32_t THUNK_VA = 0x20000;
        uint8_t *mem = VirtualAlloc(NULL, 16 * 1024 * 1024,
                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        uint32_t hd_va, sig_va, alt_va;
        char *log;
        size_t k;

        check(mem != NULL, "guest memory stand-in allocated", NULL);
        if (!mem) {
            printf("\n%d failure(s); the rest needs guest memory.\n", failures);
            return 1;
        }
        g_xbox_mem_offset = (ptrdiff_t)mem;
        build_xbe_header(mem);

        /* Three data imports, as an XBE stores them: 0x80000000 | ordinal. */
        *(uint32_t *)(mem + THUNK_VA)     = 0x80000000u | 323u;   /* XboxHDKey */
        *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 325u;   /* XboxSignatureKey */
        *(uint32_t *)(mem + THUNK_VA + 8) = 0x80000000u | 354u;   /* XboxAlternateSignatureKeys */
        xbox_kernel_set_thunk_address(THUNK_VA, 3);

        /* Everything the runtime says from here lands in a file, so the
         * log can be searched for key material afterwards. */
        fflush(stderr);
        if (!freopen(LOG_FILE, "w", stderr))
            check(0, "stderr captured to a file", NULL);

        /* No key file, no variable: the exports stay zero, as before. */
        set_env("RECOMP_XBOX_KEYS", "");
        xbox_kernel_bridge_init();

        hd_va  = *(uint32_t *)(mem + THUNK_VA);
        sig_va = *(uint32_t *)(mem + THUNK_VA + 4);
        alt_va = *(uint32_t *)(mem + THUNK_VA + 8);
        snprintf(detail, sizeof detail, "thunks 0x%08X 0x%08X 0x%08X", hd_va, sig_va, alt_va);
        check(hd_va && sig_va && alt_va && !(hd_va & 0x80000000u),
              "data ordinals 323/325/354 rewritten to guest addresses", detail);
        check(all_zero(mem + hd_va, 16) && all_zero(mem + sig_va, 16)
              && all_zero(mem + alt_va, 256),
              "without a key file the exports are zero", NULL);

        /* An empty key file, and one with nothing usable in it, change nothing. */
        check(write_file(KEY_FILE, ""), "empty key file written", NULL);
        set_env("RECOMP_XBOX_KEYS", KEY_FILE);
        xbox_KeysInit();
        check(all_zero(mem + hd_va, 16) && all_zero(mem + sig_va, 16)
              && all_zero(mem + alt_va, 256),
              "an empty key file leaves the exports zero", NULL);
        check(write_file(KEY_FILE, "# nothing here\nXboxHDKey = 0123\n"),
              "key file with no usable key written", NULL);
        xbox_KeysInit();
        check(all_zero(mem + hd_va, 16) && all_zero(mem + sig_va, 16)
              && all_zero(mem + alt_va, 256),
              "a key file with no usable key leaves the exports zero", NULL);

        /* With a key file: the same init the bridge runs, which must now
         * fill XboxHDKey and derive the rest from the certificate. */
        {
            char text[256];
            snprintf(text, sizeof text,
                     "# synthetic test keys\n"
                     "XboxCertificateKey = %s\n"
                     "XboxHDKey = %s\n", CERT_KEY_HEX, HD_KEY_HEX);
            check(write_file(KEY_FILE, text), "key file written", NULL);
        }
        set_env("RECOMP_XBOX_KEYS", KEY_FILE);
        xbox_KeysInit();

        check(memcmp(mem + hd_va, HD_KEY, 16) == 0,
              "XboxHDKey export holds the key file's value", NULL);
        check(memcmp(mem + sig_va, DERIVED, 16) == 0,
              "XboxSignatureKey export holds the derived value", NULL);
        for (k = 0; k < sizeof ALT / sizeof ALT[0]; k++) {
            snprintf(detail, sizeof detail, "entry %d", ALT[k].index);
            check(memcmp(mem + alt_va + ALT[k].index * 16, ALT[k].key, 16) == 0,
                  "XboxAlternateSignatureKeys entry derived from its field", detail);
        }

        /* An explicit XboxSignatureKey overrides the derivation. */
        {
            XBOX_CONSOLE_KEYS keys;
            memset(&keys, 0, sizeof keys);
            memcpy(keys.CertificateKey, CERT_KEY, 16);
            memset(keys.SignatureKey, 0x77, 16);
            keys.Present = XBOX_KEY_HAVE_CERTIFICATE | XBOX_KEY_HAVE_SIGNATURE;
            xbox_KeysInstall(&keys);
            check(mem[sig_va] == 0x77 && mem[sig_va + 15] == 0x77,
                  "explicit XboxSignatureKey overrides the derived one", NULL);
            check(memcmp(mem + alt_va + 5 * 16, ALT[1].key, 16) == 0,
                  "  alternates still derived from the certificate", NULL);
        }

        /* The log: fingerprints yes, key material no. */
        fflush(stderr);
        log = read_file(LOG_FILE);
        check(log != NULL, "captured log readable", NULL);
        if (log) {
            char upper[64];
            check(strstr(log, "Console keys:") != NULL, "log mentions the console keys", NULL);
            check(strstr(log, FP_HD_KEY) != NULL,
                  "log carries the XboxHDKey fingerprint", NULL);
            check(strstr(log, FP_CERT_KEY) == NULL,
                  "log does not fingerprint the certificate key itself", NULL);
            check(strstr(log, HD_KEY_HEX) == NULL && strstr(log, CERT_KEY_HEX) == NULL,
                  "log contains no key in lower-case hex", NULL);
            snprintf(upper, sizeof upper, "%s", HD_KEY_HEX);
            to_upper(upper);
            check(strstr(log, upper) == NULL, "log contains no key in upper-case hex", NULL);
            snprintf(upper, sizeof upper, "%s", CERT_KEY_HEX);
            to_upper(upper);
            check(strstr(log, upper) == NULL, "  nor the certificate key", NULL);
            /* The first 8 hex digits of a key are the shape of a fingerprint
             * and must not be one. */
            check(strstr(log, "01234567") == NULL && strstr(log, "10111213") == NULL,
                  "no key prefix masquerades as a fingerprint", NULL);
            /* The warning path: a bad line is named, not shown. */
            {
                XBOX_CONSOLE_KEYS keys;
                memset(&keys, 0, sizeof keys);
                xbox_KeysParse("XboxHDKey = 0123456789abcdeffedcba987654321\n", &keys);
                fflush(stderr);
                free(log);
                log = read_file(LOG_FILE);
            }
            check(log && strstr(log, "line 1 ignored") != NULL,
                  "a refused line is reported by number", NULL);
            check(log && strstr(log, "0123456789abcdeffedcba987654321") == NULL,
                  "  and its text is not echoed", NULL);
            free(log);
        }

        remove(KEY_FILE);
        VirtualFree(mem, 0, MEM_RELEASE);
    }

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

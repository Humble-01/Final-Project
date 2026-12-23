#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "pwhash.h"

/* ====================================================================== */
/* SHA-256                                                                */
/* ====================================================================== */

typedef struct {
    uint32_t h[8];
    uint64_t total;          /* bytes hashed so far */
    unsigned char buf[64];
    size_t   buflen;
} Sha256;

static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR(x, n)  (((x) >> (n)) | ((x) << (32 - (n))))

/* process one 64-byte block */
static void sha256_block(uint32_t h[8], const unsigned char p[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4*i] << 24) | ((uint32_t)p[4*i+1] << 16) |
               ((uint32_t)p[4*i+2] << 8) |  (uint32_t)p[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19)  ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1  = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch  = (e & f) ^ (~e & g);
        uint32_t t1  = hh + S1 + ch + K[i] + w[i];
        uint32_t S0  = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2  = S0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256_init(Sha256 *s)
{
    static const uint32_t iv[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    memcpy(s->h, iv, sizeof(iv));
    s->total = 0;
    s->buflen = 0;
}

static void sha256_update(Sha256 *s, const void *data, size_t len)
{
    const unsigned char *p = data;
    s->total += len;
    while (len > 0) {
        size_t take = 64 - s->buflen;
        if (take > len) take = len;
        memcpy(s->buf + s->buflen, p, take);
        s->buflen += take;
        p += take;
        len -= take;
        if (s->buflen == 64) { sha256_block(s->h, s->buf); s->buflen = 0; }
    }
}

static void sha256_final(Sha256 *s, unsigned char out[32])
{
    uint64_t bits = s->total * 8;
    unsigned char pad = 0x80;
    sha256_update(s, &pad, 1);
    unsigned char zero = 0;
    while (s->buflen != 56) sha256_update(s, &zero, 1);
    unsigned char lenbytes[8];
    for (int i = 0; i < 8; i++) lenbytes[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(s, lenbytes, 8);
    for (int i = 0; i < 8; i++) {
        out[4*i]   = (unsigned char)(s->h[i] >> 24);
        out[4*i+1] = (unsigned char)(s->h[i] >> 16);
        out[4*i+2] = (unsigned char)(s->h[i] >> 8);
        out[4*i+3] = (unsigned char) s->h[i];
    }
}

void pw_sha256(const void *data, size_t len, unsigned char out[32])
{
    Sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, out);
}

/* ====================================================================== */
/* HMAC-SHA256 and PBKDF2                                                 */
/* ====================================================================== */

/* HMAC(K, m) = H((K ^ opad) || H((K ^ ipad) || m)).
 * The two states after absorbing the pads never change, so PBKDF2 computes them
 * once and copies them for every iteration: 2 compressions per HMAC instead of 4. */
typedef struct { Sha256 inner, outer; } Hmac;

static void hmac_init(Hmac *m, const unsigned char *key, size_t keylen)
{
    unsigned char k[64] = {0}, ipad[64], opad[64];
    if (keylen > 64) pw_sha256(key, keylen, k);          /* long keys are hashed first */
    else             memcpy(k, key, keylen);
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    sha256_init(&m->inner); sha256_update(&m->inner, ipad, 64);
    sha256_init(&m->outer); sha256_update(&m->outer, opad, 64);
}

static void hmac_compute(const Hmac *m, const void *msg, size_t len, unsigned char out[32])
{
    Sha256 in = m->inner, o = m->outer;
    unsigned char tmp[32];
    sha256_update(&in, msg, len);
    sha256_final(&in, tmp);
    sha256_update(&o, tmp, 32);
    sha256_final(&o, out);
}

/* PBKDF2 with a 32-byte output = exactly one block T1 (RFC 8018):
 *   U1 = HMAC(P, salt || 00000001),  Ui = HMAC(P, U(i-1)),  T1 = U1 ^ U2 ^ ... ^ Uc */
void pw_pbkdf2_sha256(const void *pw, size_t pwlen, const void *salt, size_t saltlen,
                      unsigned long iterations, unsigned char out[32])
{
    Hmac m;
    hmac_init(&m, pw, pwlen);

    unsigned char msg[64 + 4];                            /* salt (<= 64 bytes here) + block index */
    if (saltlen > 64) saltlen = 64;
    memcpy(msg, salt, saltlen);
    msg[saltlen] = 0; msg[saltlen+1] = 0; msg[saltlen+2] = 0; msg[saltlen+3] = 1;

    unsigned char u[32], t[32];
    hmac_compute(&m, msg, saltlen + 4, u);
    memcpy(t, u, 32);
    for (unsigned long i = 1; i < iterations; i++) {
        hmac_compute(&m, u, 32, u);
        for (int j = 0; j < 32; j++) t[j] ^= u[j];
    }
    memcpy(out, t, 32);
}

/* ====================================================================== */
/* stored string:  pbkdf2$<iterations>$<salt hex>$<hash hex>              */
/* ====================================================================== */

#define SALT_BYTES  16
#define HASH_BYTES  32
#define PREFIX      "pbkdf2$"

static void to_hex(const unsigned char *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2*i] = d[in[i] >> 4]; out[2*i+1] = d[in[i] & 15]; }
    out[2*n] = '\0';
}

static int from_hex(const char *s, size_t n, unsigned char *out)   /* s must be exactly 2n hex chars */
{
    if (strlen(s) != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        int v[2];
        for (int k = 0; k < 2; k++) {
            char ch = s[2*i + k];
            if      (ch >= '0' && ch <= '9') v[k] = ch - '0';
            else if (ch >= 'a' && ch <= 'f') v[k] = ch - 'a' + 10;
            else return -1;
        }
        out[i] = (unsigned char)(v[0] * 16 + v[1]);
    }
    return 0;
}

static int random_bytes(unsigned char *buf, size_t n)
{
    FILE *fp = fopen("/dev/urandom", "rb");
    if (!fp) return -1;
    size_t got = fread(buf, 1, n, fp);
    fclose(fp);
    return got == n ? 0 : -1;
}

/* constant-time compare: no early exit, so the time does not reveal how many bytes matched */
static int equal_ct(const unsigned char *a, const unsigned char *b, size_t n)
{
    unsigned char diff = 0;
    for (size_t i = 0; i < n; i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

/* split "pbkdf2$ITER$SALT$HASH"; 0 on success */
static int parse_stored(const char *stored, unsigned long *iter,
                        unsigned char salt[SALT_BYTES], unsigned char hash[HASH_BYTES])
{
    if (strncmp(stored, PREFIX, strlen(PREFIX)) != 0) return -1;
    const char *p = stored + strlen(PREFIX);

    char *end;
    unsigned long it = strtoul(p, &end, 10);
    if (end == p || *end != '$' || it == 0 || it > 10000000UL) return -1;
    p = end + 1;

    char salthex[2*SALT_BYTES + 1];
    const char *dollar = strchr(p, '$');
    if (!dollar || (size_t)(dollar - p) != 2*SALT_BYTES) return -1;
    memcpy(salthex, p, 2*SALT_BYTES);
    salthex[2*SALT_BYTES] = '\0';
    if (from_hex(salthex, SALT_BYTES, salt) < 0) return -1;
    if (from_hex(dollar + 1, HASH_BYTES, hash) < 0) return -1;

    *iter = it;
    return 0;
}

int pw_hash(const char *password, char *out, size_t outsz)
{
    unsigned char salt[SALT_BYTES], hash[HASH_BYTES];
    if (random_bytes(salt, sizeof(salt)) < 0) return -1;
    pw_pbkdf2_sha256(password, strlen(password), salt, sizeof(salt), PW_ITERATIONS, hash);

    char salthex[2*SALT_BYTES + 1], hashhex[2*HASH_BYTES + 1];
    to_hex(salt, sizeof(salt), salthex);
    to_hex(hash, sizeof(hash), hashhex);
    int n = snprintf(out, outsz, PREFIX "%d$%s$%s", PW_ITERATIONS, salthex, hashhex);
    return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

int pw_verify(const char *password, const char *stored)
{
    unsigned long iter;
    unsigned char salt[SALT_BYTES], want[HASH_BYTES], got[HASH_BYTES];

    if (strncmp(stored, PREFIX, strlen(PREFIX)) != 0) {            /* old plaintext entry */
        size_t a = strlen(password), b = strlen(stored);
        unsigned char diff = (a != b);
        for (size_t i = 0; i < (a < b ? a : b); i++) diff |= (unsigned char)(password[i] ^ stored[i]);
        return diff == 0;
    }
    if (parse_stored(stored, &iter, salt, want) < 0) return 0;     /* damaged entry: never matches */

    pw_pbkdf2_sha256(password, strlen(password), salt, sizeof(salt), iter, got);
    return equal_ct(got, want, HASH_BYTES);
}

int pw_needs_upgrade(const char *stored)
{
    unsigned long iter;
    unsigned char salt[SALT_BYTES], hash[HASH_BYTES];
    if (parse_stored(stored, &iter, salt, hash) < 0) return 1;     /* plaintext (or unreadable) */
    return iter < PW_ITERATIONS;
}

/* ====================================================================== */
/* self test                                                              */
/* ====================================================================== */

static int hex_eq(const unsigned char *bin, size_t n, const char *hex)
{
    char buf[2*64 + 1];
    to_hex(bin, n, buf);
    return strcmp(buf, hex) == 0;
}

int pw_selftest(void)
{
    unsigned char d[32];
    int ok = 1;

    /* SHA-256 known answers (FIPS 180-4 examples) */
    pw_sha256("", 0, d);
    ok &= hex_eq(d, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    pw_sha256("abc", 3, d);
    ok &= hex_eq(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    pw_sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, d);   /* spans two blocks */
    ok &= hex_eq(d, 32, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* PBKDF2-HMAC-SHA256 known answers (password / salt, dkLen 32) */
    pw_pbkdf2_sha256("password", 8, "salt", 4, 1, d);
    ok &= hex_eq(d, 32, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    pw_pbkdf2_sha256("password", 8, "salt", 4, 2, d);
    ok &= hex_eq(d, 32, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    pw_pbkdf2_sha256("password", 8, "salt", 4, 4096, d);
    ok &= hex_eq(d, 32, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");

    /* round trip, salts differ, wrong password and damaged entries are rejected */
    char h1[PW_HASH_MAX], h2[PW_HASH_MAX];
    ok &= (pw_hash("secret", h1, sizeof(h1)) == 0) && (pw_hash("secret", h2, sizeof(h2)) == 0);
    ok &= strcmp(h1, h2) != 0;
    ok &= pw_verify("secret", h1) && pw_verify("secret", h2);
    ok &= !pw_verify("Secret", h1) && !pw_verify("", h1);
    ok &= !pw_verify("secret", "pbkdf2$20000$zz");
    ok &= pw_verify("legacy", "legacy") && !pw_verify("legacy", "other");   /* plaintext fallback */
    ok &= !pw_needs_upgrade(h1) && pw_needs_upgrade("legacy");
    return ok;
}

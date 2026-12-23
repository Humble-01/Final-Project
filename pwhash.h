#ifndef PWHASH_H
#define PWHASH_H

#include <stddef.h>

/*
 * Small self-contained password hashing module (no external library).
 *
 *   SHA-256  ->  HMAC-SHA256  ->  PBKDF2-HMAC-SHA256   (FIPS 180-4, RFC 2104, RFC 8018)
 *
 * Stored form (plain text, no spaces, safe to keep in users.txt):
 *
 *     pbkdf2$<iterations>$<salt as 32 hex chars>$<hash as 64 hex chars>
 *
 * The iteration count and the salt are stored inside the string, so verifying never needs
 * anything else, and the iteration count can be raised later without breaking old accounts.
 */

#define PW_ITERATIONS   200000    /* cost of one guess; hashing runs in a forked child, so this may be large */
#define PW_HASH_MAX     128       /* a buffer of this size always fits a stored string */

/* Hash `password` with a fresh random salt. Writes the stored string to `out`.
 * Returns 0 on success, -1 on failure (no /dev/urandom, buffer too small). */
int pw_hash(const char *password, char *out, size_t outsz);

/* 1 if `password` matches `stored`, else 0.
 * `stored` may also be an OLD PLAINTEXT entry (anything not starting with "pbkdf2$"):
 * it is then compared as plain text, so existing accounts keep working until upgraded. */
int pw_verify(const char *password, const char *stored);

/* 1 if `stored` is plaintext or uses fewer iterations than PW_ITERATIONS (rehash it after a good login) */
int pw_needs_upgrade(const char *stored);

/* Building blocks, public so they can be tested against known answer vectors. */
void pw_sha256(const void *data, size_t len, unsigned char out[32]);
void pw_pbkdf2_sha256(const void *pw, size_t pwlen, const void *salt, size_t saltlen,
                      unsigned long iterations, unsigned char out[32]);

/* Runs known-answer tests (SHA-256, PBKDF2, hash/verify round trip). 1 = all passed. */
int pw_selftest(void);

#endif

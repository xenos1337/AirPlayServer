#ifndef DIGEST_H
#define DIGEST_H

/* Writes 32 random hex digits and a terminator. Returns 0 on success, -1 if
 * result is too small or no random data is available. */
int digest_generate_nonce(char *result, int resultlen);
int digest_is_valid(const char *our_realm, const char *password,
                    const char *our_nonce, const char *method,
                    const char *our_uri, const char *authorization);

#endif

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "compat.h"
#include "digest.h"
#include "utils.h"
#include "crypto/crypto.h"

#ifdef WIN32
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

static void
digest_md5_to_hex(const unsigned char *md5buf, char *md5hex)
{
	int i;
	for (i=0; i<MD5_SIZE*2; i++) {
		int val = (i%2) ? md5buf[i/2]&0x0f : (md5buf[i/2]&0xf0)>>4;
		md5hex[i] = (val<10) ? '0'+val : 'a'+(val-10);
	}
}

static void
digest_get_response(const char *username, const char *realm,
                    const char *password, const char *nonce,
                    const char *method, const char *uri,
                    char *response)
{
	MD5_CTX md5ctx;
	unsigned char md5buf[MD5_SIZE];
	char md5hex[MD5_SIZE*2];

	/* Calculate first inner MD5 hash */
	MD5_Init(&md5ctx);
	MD5_Update(&md5ctx, (const unsigned char *)username, (int)strlen(username));
	MD5_Update(&md5ctx, (const unsigned char *)":", 1);
	MD5_Update(&md5ctx, (const unsigned char *)realm, (int)strlen(realm));
	MD5_Update(&md5ctx, (const unsigned char *)":", 1);
	MD5_Update(&md5ctx, (const unsigned char *)password, (int)strlen(password));
	MD5_Final(md5buf, &md5ctx);
	digest_md5_to_hex(md5buf, md5hex);

	/* Calculate second inner MD5 hash */
	MD5_Init(&md5ctx);
	MD5_Update(&md5ctx, (const unsigned char *)method, (int)strlen(method));
	MD5_Update(&md5ctx, (const unsigned char *)":", 1);
	MD5_Update(&md5ctx, (const unsigned char *)uri, (int)strlen(uri));
	MD5_Final(md5buf, &md5ctx);

	/* Calculate outer MD5 hash */
	MD5_Init(&md5ctx);
	MD5_Update(&md5ctx, (const unsigned char *)md5hex, sizeof(md5hex));
	MD5_Update(&md5ctx, (const unsigned char *)":", 1);
	MD5_Update(&md5ctx, (const unsigned char *)nonce, (int)strlen(nonce));
	MD5_Update(&md5ctx, (const unsigned char *)":", 1);
	digest_md5_to_hex(md5buf, md5hex);
	MD5_Update(&md5ctx, (const unsigned char *)md5hex, sizeof(md5hex));
	MD5_Final(md5buf, &md5ctx);

	/* Store the final result to response */
	digest_md5_to_hex(md5buf, response);
}

int
digest_generate_nonce(char *result, int resultlen)
{
	unsigned char random[MD5_SIZE];
	char hex[MD5_SIZE*2];

	if (resultlen < (int)sizeof(hex) + 1) {
		return -1;
	}
#ifdef WIN32
	if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		return -1;
	}
#else
	{
		FILE *source = fopen("/dev/urandom", "rb");
		size_t count = source ? fread(random, 1, sizeof(random), source) : 0;
		if (source) {
			fclose(source);
		}
		if (count != sizeof(random)) {
			return -1;
		}
	}
#endif
	digest_md5_to_hex(random, hex);
	memset(result, 0, resultlen);
	memcpy(result, hex, sizeof(hex));
	return 0;
}

int
digest_is_valid(const char *our_realm, const char *password,
                const char *our_nonce, const char *method,
                const char *our_uri, const char *authorization)
{
	char *auth;
	char *current;
	char *value;
	int success = 0;

	/* Get values from authorization */
	char *username = NULL;
	char *realm = NULL;
	char *nonce = NULL;
	char *uri = NULL;
	char *response = NULL;

	/* Buffer for our response */
	char our_response[MD5_SIZE*2+1];

	if (!authorization) {
		return 0;
	}
	current = auth = strdup(authorization);
	if (!auth) {
		return 0;
	}

	/* Check that the type is digest */
	if (strncmp("Digest", current, 6)) {
		free(auth);
		return 0;
	}
	current += 6;

	while ((value = utils_strsep(&current, ",")) != NULL) {
		char *first, *last;

		if (*value == '\0') {
			continue;
		}

		/* Find first and last characters */
		first = value;
		last = value+strlen(value)-1;

		/* Trim spaces from the value */
		while (*first == ' ' && first < last) first++;
		while (*last == ' ' && last > first) last--;

		/* Validate the last character */
		if (*last != '"') continue;
		else *last = '\0';

		/* Store value if it is relevant */
		if (!strncmp("username=\"", first, 10)) {
			username = first+10;
		} else if (!strncmp("realm=\"", first, 7)) {
			realm = first+7;
		} else if (!strncmp("nonce=\"", first, 7)) {
			nonce = first+7;
		} else if (!strncmp("uri=\"", first, 5)) {
			uri = first+5;
		} else if (!strncmp("response=\"", first, 10)) {
			response = first+10;
		}
	}

	if (username && realm && nonce && uri && response &&
		!strcmp(realm, our_realm) && !strcmp(nonce, our_nonce) && !strcmp(uri, our_uri) &&
		strlen(response) == MD5_SIZE*2) {
		unsigned char difference = 0;
		int i;

		/* Calculate our response */
		memset(our_response, 0, sizeof(our_response));
		digest_get_response(username, realm, password, nonce,
		                    method, uri, our_response);
		/* Compare without stopping at the first difference. */
		for (i = 0; i < MD5_SIZE*2; i++) {
			difference |= (unsigned char)(response[i] ^ our_response[i]);
		}
		success = difference == 0;
	}
	free(auth);

	return success;
}

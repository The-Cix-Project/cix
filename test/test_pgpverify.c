/*
 * ADR-0254: OpenPGP clearsign verification.
 *
 * The fixtures are embedded rather than fetched: this must run in a
 * build container with no network and no gpg, and a test that needs
 * either is a test that silently stops running.
 *
 * The signed document is deliberately SIXTY-FIVE lines. A short one
 * would pass against a broken implementation: canonicalisation turns
 * LF into CRLF, so a k-line document grows by up to k bytes, and the
 * original malloc(len + 2) was an underestimate for anything past two
 * lines. Against kernel.org's real ~200-line sha256sums.asc it overran
 * the heap outright. A four-line fixture fits in the slack and proves
 * nothing.
 */
#include "pgpverify.h"
#include "pgp_node_doc.h"
#include "test_pgp_fixture.h"

#include <openssl/evp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failures;

static void fail(const char *what, const char *detail)
{
	fprintf(stderr, "  FAIL: %s (%s)\n", what, detail);
	g_failures++;
}

static enum pgp_verify_result verify(const char *doc, const char *fpr, char **text)
{
	char err[256];

	err[0] = '\0';
	return pgp_clearsign_verify(doc, strlen(doc), TEST_KEY, sizeof(TEST_KEY) - 1, fpr, text, NULL,
	                            err, sizeof(err));
}

/* ---- detached signatures, Ed25519 and subkeys (ADR-0428) ---------- */

/*
 * The packets are built here, from keys made here: a build container has
 * no gpg, and what is under test is the framing, the key selection and
 * the hash, against signatures OpenSSL made.
 */
struct buf {
	unsigned char b[4096];
	size_t n;
};

static void put(struct buf *o, const void *p, size_t n)
{
	memcpy(o->b + o->n, p, n);
	o->n += n;
}

static void put8(struct buf *o, unsigned v)
{
	o->b[o->n++] = (unsigned char)v;
}

static void put_mpi(struct buf *o, const unsigned char *v, size_t n)
{
	unsigned bits;

	while (n > 0 && v[0] == 0) {
		v++;
		n--;
	}
	bits = (unsigned)n * 8;
	if (n > 0) {
		unsigned top = v[0];

		while ((top & 0x80) == 0) {
			top <<= 1;
			bits--;
		}
	}
	put8(o, bits >> 8);
	put8(o, bits & 0xff);
	put(o, v, n);
}

/* A new-format packet with a five-byte length. */
static void put_packet(struct buf *o, unsigned tag, const struct buf *body)
{
	put8(o, 0xc0 | tag);
	put8(o, 255);
	put8(o, (unsigned)(body->n >> 24));
	put8(o, (unsigned)(body->n >> 16) & 0xff);
	put8(o, (unsigned)(body->n >> 8) & 0xff);
	put8(o, (unsigned)body->n & 0xff);
	put(o, body->b, body->n);
}

/* One key as a packet body, and its fingerprint in hex. */
static void key_body(EVP_PKEY *k, struct buf *o, char fpr[PGP_FINGERPRINT_HEX_MAX])
{
	static const unsigned char HEAD[] = { 4, 0x60, 0, 0, 0, 22, 9, 0x2b, 0x06, 0x01,
		                              0x04, 0x01, 0xda, 0x47, 0x0f, 0x01 };
	unsigned char point[33], md[20], hdr[3];
	size_t len = 32;
	unsigned int mdlen = 0;
	EVP_MD_CTX *c = EVP_MD_CTX_new();
	int i;

	o->n = 0;
	put(o, HEAD, sizeof(HEAD));
	point[0] = 0x40;
	EVP_PKEY_get_raw_public_key(k, point + 1, &len);
	put_mpi(o, point, 33);
	hdr[0] = 0x99;
	hdr[1] = (unsigned char)(o->n >> 8);
	hdr[2] = (unsigned char)o->n;
	EVP_DigestInit_ex(c, EVP_sha1(), NULL);
	EVP_DigestUpdate(c, hdr, 3);
	EVP_DigestUpdate(c, o->b, o->n);
	EVP_DigestFinal_ex(c, md, &mdlen);
	EVP_MD_CTX_free(c);
	for (i = 0; i < 20; i++)
		snprintf(fpr + i * 2, 3, "%02X", md[i]);
}

/* A signature packet by `k` over `data`, naming `hash_algo`. */
static void put_sig(struct buf *o, EVP_PKEY *k, unsigned hash_algo, const char *data, size_t n)
{
	struct buf body;
	unsigned char md[64], sig[64], trailer[6] = { 4, 0xff, 0, 0, 0, 6 };
	unsigned int mdlen = 0;
	size_t siglen = sizeof(sig);
	EVP_MD_CTX *c = EVP_MD_CTX_new();

	body.n = 0;
	put8(&body, 4);
	put8(&body, 0); /* over a binary document */
	put8(&body, 22);
	put8(&body, hash_algo);
	put8(&body, 0);
	put8(&body, 0);
	EVP_DigestInit_ex(c, hash_algo == 2 ? EVP_sha1() : EVP_sha512(), NULL);
	EVP_DigestUpdate(c, data, n);
	EVP_DigestUpdate(c, body.b, 6);
	EVP_DigestUpdate(c, trailer, 6);
	EVP_DigestFinal_ex(c, md, &mdlen);
	EVP_MD_CTX_free(c);
	c = EVP_MD_CTX_new();
	EVP_DigestSignInit(c, NULL, NULL, NULL, k);
	EVP_DigestSign(c, sig, &siglen, md, mdlen);
	EVP_MD_CTX_free(c);
	put8(&body, 0);
	put8(&body, 0);
	put8(&body, md[0]);
	put8(&body, md[1]);
	put_mpi(&body, sig, 32);
	put_mpi(&body, sig + 32, 32);
	put_packet(o, 2, &body);
}

static size_t armor(const char *what, const struct buf *in, char *out)
{
	size_t n = (size_t)sprintf(out, "-----BEGIN PGP %s-----\n\n", what), i;

	for (i = 0; i < in->n; i += 48) {
		size_t k = in->n - i < 48 ? in->n - i : 48;

		n += (size_t)EVP_EncodeBlock((unsigned char *)out + n, in->b + i, (int)k);
		out[n++] = '\n';
	}
	return n + (size_t)sprintf(out + n, "-----END PGP %s-----\n", what);
}

static void test_detached(void)
{
	static const char DATA[] = "the release archive, byte for byte";
	EVP_PKEY *primary = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
	EVP_PKEY *sub = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
	EVP_PKEY *other = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
	char pfpr[PGP_FINGERPRINT_HEX_MAX], sfpr[PGP_FINGERPRINT_HEX_MAX], err[256], path[64];
	static char key[8192], arm[8192];
	struct buf body, block, sig, two, old;
	enum pgp_verify_result r;
	size_t key_len, arm_len;
	FILE *f;
	int i;

	if (primary == NULL || sub == NULL || other == NULL) {
		fail("could not make the test keys", "EVP_PKEY_Q_keygen");
		return;
	}
	block.n = sig.n = two.n = old.n = 0;
	key_body(primary, &body, pfpr);
	put_packet(&block, 6, &body);
	key_body(sub, &body, sfpr);
	put_packet(&block, 14, &body);
	key_len = armor("PUBLIC KEY BLOCK", &block, key);

	snprintf(path, sizeof(path), "/tmp/cix_pgp_detached_%d", (int)getpid());
	f = fopen(path, "wb");
	if (f == NULL) {
		fail("could not write the signed file", path);
		return;
	}
	fwrite(DATA, 1, sizeof(DATA) - 1, f);
	fclose(f);

	put_sig(&sig, sub, 10, DATA, sizeof(DATA) - 1);
	r = pgp_detached_verify(path, (char *)sig.b, sig.n, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_OK)
		fail("a subkey's Ed25519 signature did not verify under its own pin", err);
	arm_len = armor("SIGNATURE", &sig, arm);
	r = pgp_detached_verify(path, arm, arm_len, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_OK)
		fail("the same signature, armored, did not verify", err);

	/* the pin names the key that signs, so the primary's does not cover it */
	r = pgp_detached_verify(path, (char *)sig.b, sig.n, key, key_len, pfpr, err, sizeof(err));
	if (r != PGP_VERIFY_BAD_SIGNATURE)
		fail("a subkey's signature passed under the primary key's pin",
		     pgp_verify_result_name(r));

	/* someone else signed first: the pinned key's signature still counts */
	put_sig(&two, other, 10, DATA, sizeof(DATA) - 1);
	r = pgp_detached_verify(path, (char *)two.b, two.n, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_BAD_SIGNATURE)
		fail("an unpinned key's signature was accepted", pgp_verify_result_name(r));
	put(&two, sig.b, sig.n);
	r = pgp_detached_verify(path, (char *)two.b, two.n, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_OK)
		fail("the second of two signatures was not tried", err);

	put_sig(&old, sub, 2, DATA, sizeof(DATA) - 1);
	r = pgp_detached_verify(path, (char *)old.b, old.n, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_UNSUPPORTED || strstr(err, "SHA-1") == NULL)
		fail("a SHA-1 signature was not refused by name", err);

	r = pgp_detached_verify(path, "nothing", 7, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_MALFORMED)
		fail("text that is not a signature was not refused", pgp_verify_result_name(r));

	/*
	 * About one Ed25519 half in 128 starts with a zero byte, which its
	 * MPI drops. Every one of these must verify all the same.
	 */
	for (i = 0; i < 600; i++) {
		char d[32];
		int n = snprintf(d, sizeof(d), "release %d", i);

		f = fopen(path, "wb");
		if (f == NULL)
			break;
		fwrite(d, 1, (size_t)n, f);
		fclose(f);
		sig.n = 0;
		put_sig(&sig, sub, 10, d, (size_t)n);
		if (pgp_detached_verify(path, (char *)sig.b, sig.n, key, key_len, sfpr, err,
		                        sizeof(err)) != PGP_VERIFY_OK) {
			fail("a signature with a short number did not verify", d);
			break;
		}
	}

	/* the last signature, over a file that has since changed */
	f = fopen(path, "ab");
	if (f != NULL) {
		fputc('x', f);
		fclose(f);
	}
	r = pgp_detached_verify(path, (char *)sig.b, sig.n, key, key_len, sfpr, err, sizeof(err));
	if (r != PGP_VERIFY_BAD_SIGNATURE)
		fail("an archive changed after signing was accepted", pgp_verify_result_name(r));

	unlink(path);
	EVP_PKEY_free(primary);
	EVP_PKEY_free(sub);
	EVP_PKEY_free(other);
}

int main(void)
{
	char *text = NULL;
	char sha[65];
	char *tampered;
	char *truncated;
	enum pgp_verify_result r;
	size_t i;

	{
		char err[256] = "", *listed = NULL, sum[65] = "";

		r = pgp_clearsign_verify(NODE_DOC, sizeof(NODE_DOC) - 1, NODE_KEY, sizeof(NODE_KEY) - 1,
		                         NODE_FPR, &listed, NULL, err, sizeof(err));
		if (r != PGP_VERIFY_OK)
			fail("Node's Ed25519 checksum list did not verify", err);
		else if (pgp_checksum_lookup(listed, "node-v24.24.0.tar.gz", sum, sizeof(sum)) != 0)
			fail("Node's list does not name its own archive", sum);
		free(listed);
	}

	r = verify(SIGNED_DOC, TEST_FPR, &text);
	if (r != PGP_VERIFY_OK)
		fail("a valid clearsigned document did not verify", pgp_verify_result_name(r));
	else if (text == NULL)
		fail("verified but returned no text", "text is NULL");

	if (text != NULL) {
		if (strstr(text, "this line is dash-escaped and must survive unescaping") == NULL)
			fail("dash-escaped line was not unescaped", "marker absent");
		if (strstr(text, "not signed   ") != NULL)
			fail("trailing whitespace was not stripped", "spaces survived");
		if (strstr(text, "\r\n") == NULL)
			fail("canonical text is not CRLF", "no CRLF found");

		if (pgp_checksum_lookup(text, "linux-7.2.3.tar.xz", sha, sizeof(sha)) != 0)
			fail("checksum lookup failed on verified text", "not found");
		else if (strlen(sha) != 64)
			fail("checksum is not 64 hex characters", sha);
		if (pgp_checksum_lookup(text, "linux-does-not-exist.tar.xz", sha, sizeof(sha)) == 0)
			fail("lookup invented a checksum for an absent file", sha);
	}
	free(text);
	text = NULL;

	/* one altered hex digit -- the exact attack this file exists to stop */
	tampered = strdup(SIGNED_DOC);
	if (tampered == NULL)
		return 1;
	for (i = 0; tampered[i] != '\0'; i++) {
		if (strncmp(tampered + i, "  linux-7.2.3.tar.xz", 20) == 0) {
			tampered[i - 1] = (char)(tampered[i - 1] == 'a' ? 'b' : 'a');
			break;
		}
	}
	r = verify(tampered, TEST_FPR, &text);
	if (r != PGP_VERIFY_BAD_SIGNATURE)
		fail("a tampered checksum was not rejected", pgp_verify_result_name(r));
	if (text != NULL)
		fail("failed verification still returned text", "text is not NULL");
	free(tampered);

	text = NULL;
	r = verify(SIGNED_DOC, "0000000000000000000000000000000000000000", &text);
	if (r != PGP_VERIFY_WRONG_KEY)
		fail("a wrong pinned fingerprint was accepted", pgp_verify_result_name(r));

	text = NULL;
	r = verify(SIGNED_DOC, "", &text);
	if (r != PGP_VERIFY_WRONG_KEY)
		fail("an empty fingerprint was not refused", pgp_verify_result_name(r));

	truncated = strdup(SIGNED_DOC);
	if (truncated == NULL)
		return 1;
	truncated[strlen(truncated) - 200] = '\0';
	text = NULL;
	r = verify(truncated, TEST_FPR, &text);
	if (r == PGP_VERIFY_OK)
		fail("a truncated document verified", "should be malformed or bad");
	free(truncated);


	{
		char err[256];

		if (pgp_key_check(TEST_KEY, sizeof(TEST_KEY) - 1, TEST_FPR, err, sizeof(err)) !=
		    PGP_VERIFY_OK)
			fail("the key is not usable under its own fingerprint", err);
		if (pgp_key_check("not a key", 9, TEST_FPR, err, sizeof(err)) == PGP_VERIFY_OK)
			fail("text that is not a key passed as one", TEST_FPR);
	}
	test_detached();
	if (g_failures > 0) {
		fprintf(stderr, "PGP VERIFY: FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("PGP VERIFY: ok (valid, canonicalisation, lookup, tampered, wrong key, no pin, "
	       "truncated, key check, detached, subkey, SHA-1 refused)\n");
	return 0;
}

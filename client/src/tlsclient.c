#include "tlsclient.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* The host's CA chain as cixd stages it into every container (pkg.h's
 * PKG_IMAGE_CA_BUNDLE_PATH). */
#define CONTAINER_CA_BUNDLE "/etc/ssl/certs/cix-ca-bundle.pem"

/* ------------------------------------------------------------------ */
/* The CAs given with `cixctl trust add`: one PEM file beside the token. */

static int trust_file_path(char *out, size_t out_size, const char *suffix)
{
	const char *home = getenv("HOME");

	if (home == NULL || home[0] == '\0' ||
	    (size_t)snprintf(out, out_size, "%s/.cixctl_ca.pem%s", home, suffix) >= out_size)
		return -1;
	return 0;
}

/* Every certificate of a PEM file. Returns the count, or -1 when the file
 * cannot be opened. A file with none in it is 0. */
#define TRUST_MAX 32

static int certs_read(const char *path, X509 **out)
{
	FILE *f = fopen(path, "r");
	int n = 0;

	if (f == NULL)
		return -1;
	while (n < TRUST_MAX && (out[n] = PEM_read_X509(f, NULL, NULL, NULL)) != NULL)
		n++;
	ERR_clear_error(); /* the end of the file is reported as an error */
	fclose(f);
	return n;
}

static void certs_free(X509 **certs, int n)
{
	while (n > 0)
		X509_free(certs[--n]);
}

/* Made at the first connection, and again after the trusted CAs change. */
static SSL_CTX *g_ctx;

static int certs_write(X509 *const *certs, int n)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	FILE *f;
	int fd, i, ok = 1;

	if (trust_file_path(path, sizeof(path), "") != 0 ||
	    trust_file_path(tmp, sizeof(tmp), ".new") != 0)
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	f = fdopen(fd, "w");
	if (f == NULL) {
		close(fd);
		return -1;
	}
	for (i = 0; i < n && ok; i++)
		ok = PEM_write_X509(f, certs[i]) == 1;
	if (fclose(f) != 0)
		ok = 0;
	if (!ok || rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	SSL_CTX_free(g_ctx);
	g_ctx = NULL;
	return 0;
}

static void fingerprint_of(X509 *cert, char *out, size_t out_size)
{
	unsigned char md[EVP_MAX_MD_SIZE];
	unsigned int len = 0, i;

	out[0] = '\0';
	if (X509_digest(cert, EVP_sha256(), md, &len) != 1)
		return;
	for (i = 0; i < len && 2 * i + 3 <= out_size; i++)
		snprintf(out + 2 * i, out_size - 2 * i, "%02x", md[i]);
}

static void cert_print(X509 *cert)
{
	char fp[2 * EVP_MAX_MD_SIZE + 1];
	BIO *bio = BIO_new_fp(stdout, BIO_NOCLOSE);

	fingerprint_of(cert, fp, sizeof(fp));
	if (bio == NULL)
		return;
	BIO_printf(bio, "%s  ", fp);
	X509_NAME_print_ex(bio, X509_get_subject_name(cert), 0, XN_FLAG_ONELINE);
	BIO_printf(bio, "  until ");
	ASN1_TIME_print(bio, X509_get0_notAfter(cert));
	BIO_printf(bio, "\n");
	BIO_free(bio);
}

int cix_trust_command(int argc, char **argv)
{
	X509 *have[TRUST_MAX], *new_ones[TRUST_MAX];
	char path[PATH_MAX];
	int n, m, i, j, rc = 0;

	if (trust_file_path(path, sizeof(path), "") != 0) {
		fprintf(stderr, "cixctl: no HOME, so there is nowhere to keep a trusted CA\n");
		return 1;
	}
	n = certs_read(path, have);
	if (n < 0) {
		if (errno != ENOENT) {
			fprintf(stderr, "cixctl: cannot read %s: %s\n", path, strerror(errno));
			return 1;
		}
		n = 0;
	}

	if (argc == 0 || (argc == 1 && strcmp(argv[0], "ls") == 0)) {
		for (i = 0; i < n; i++)
			cert_print(have[i]);
		if (n == 0)
			printf("(no CA added; this machine's own store is used)\n");
	} else if (argc == 2 && strcmp(argv[0], "add") == 0) {
		int kept = n;

		m = certs_read(argv[1], new_ones);
		if (m <= 0) {
			fprintf(stderr, "cixctl: %s: %s\n", argv[1],
			        m < 0 ? strerror(errno) : "holds no PEM certificate");
			certs_free(have, n);
			return 1;
		}
		for (i = 0; i < m && rc == 0; i++) {
			if (X509_check_ca(new_ones[i]) == 0) {
				fprintf(stderr, "cixctl: %s holds a certificate that is not a CA's; give the "
				                "box's CA certificate, not the box's own\n",
				        argv[1]);
				rc = 1;
				break;
			}
			for (j = 0; j < kept; j++)
				if (X509_cmp(have[j], new_ones[i]) == 0)
					break;
			if (j < kept)
				continue; /* already there */
			if (kept == TRUST_MAX) {
				fprintf(stderr, "cixctl: %s is full (%d CAs)\n", path, TRUST_MAX);
				rc = 1;
				break;
			}
			have[kept++] = new_ones[i];
		}
		if (rc == 0 && certs_write(have, kept) != 0) {
			fprintf(stderr, "cixctl: cannot write %s: %s\n", path, strerror(errno));
			rc = 1;
		}
		if (rc == 0)
			for (i = 0; i < m; i++)
				cert_print(new_ones[i]);
		certs_free(new_ones, m); /* the added ones are these same objects */
	} else if (argc == 2 && strcmp(argv[0], "rm") == 0) {
		char fp[2 * EVP_MAX_MD_SIZE + 1];
		X509 *left[TRUST_MAX];
		int k = 0;

		for (i = 0; i < n; i++) {
			fingerprint_of(have[i], fp, sizeof(fp));
			if (strcasecmp(fp, argv[1]) != 0)
				left[k++] = have[i];
		}
		if (k == n) {
			fprintf(stderr, "cixctl: no trusted CA has the fingerprint %s\n", argv[1]);
			rc = 1;
		} else if (certs_write(left, k) != 0) {
			fprintf(stderr, "cixctl: cannot write %s: %s\n", path, strerror(errno));
			rc = 1;
		}
	} else {
		fprintf(stderr, "usage: cixctl trust [ls] | add PATH | rm FINGERPRINT\n");
		rc = 2;
	}
	certs_free(have, n);
	return rc;
}

/* ------------------------------------------------------------------ */
/* The transport.                                                      */



static SSL_CTX *ctx_get(void)
{
	char path[PATH_MAX];

	if (g_ctx != NULL)
		return g_ctx;
	g_ctx = SSL_CTX_new(TLS_client_method());
	if (g_ctx == NULL)
		return NULL;
	SSL_CTX_set_min_proto_version(g_ctx, TLS1_2_VERSION);
	SSL_CTX_set_verify(g_ctx, SSL_VERIFY_PEER, NULL);
	/* A read then returns when it has taken in a record that carries no
	 * data (a session ticket), instead of waiting for one that does: the
	 * console has a keyboard to serve meanwhile. */
	SSL_CTX_clear_mode(g_ctx, SSL_MODE_AUTO_RETRY);
	/* cixd closes the connection without the closing record; whether an
	 * answer is whole is judged by its Content-Length (httpclient.c). */
	SSL_CTX_set_options(g_ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
	/* Each is optional; a file that is not there adds nothing. */
	SSL_CTX_set_default_verify_paths(g_ctx);
	SSL_CTX_load_verify_locations(g_ctx, CONTAINER_CA_BUNDLE, NULL);
	if (trust_file_path(path, sizeof(path), "") == 0)
		SSL_CTX_load_verify_locations(g_ctx, path, NULL);
	ERR_clear_error();
	return g_ctx;
}

static void explain(SSL *ssl, const char *host, char *err, size_t err_size)
{
	long v = SSL_get_verify_result(ssl);
	unsigned long e = ERR_peek_error();

	if (v == X509_V_ERR_HOSTNAME_MISMATCH || v == X509_V_ERR_IP_ADDRESS_MISMATCH) {
		snprintf(err, err_size, "the certificate it presents is not for \"%s\"; use the name the "
		                        "box is known by",
		         host);
	} else if (v == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY ||
	           v == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT ||
	           v == X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN ||
	           v == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT ||
	           v == X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE) {
		snprintf(err, err_size, "its certificate comes from a CA this machine does not trust; "
		                        "download the box's root CA certificate (dashboard, System > PKI) "
		                        "and run: cixctl trust add FILE");
	} else if (v != X509_V_OK) {
		snprintf(err, err_size, "its certificate is refused: %s", X509_verify_cert_error_string(v));
	} else if (ERR_GET_REASON(e) == SSL_R_WRONG_VERSION_NUMBER ||
	           ERR_GET_REASON(e) == SSL_R_HTTP_REQUEST) {
		snprintf(err, err_size, "that port does not speak TLS; leave --port out to use the "
		                        "encrypted one");
	} else {
		snprintf(err, err_size, "TLS failed: %s; if you gave --port, leave it out: that one may not be the encrypted port",
		         e != 0 ? ERR_reason_error_string(e) : "the connection was closed");
	}
}

static void *tls_open(int fd, const char *host, char *err, size_t err_size)
{
	struct in_addr a4;
	struct in6_addr a6;
	struct timeval was = { 0, 0 }, bound = { 10, 0 };
	socklen_t was_len = sizeof(was);
	SSL_CTX *ctx = ctx_get();
	SSL *ssl;
	int ok, r;

	ERR_clear_error();
	ssl = ctx != NULL ? SSL_new(ctx) : NULL;
	if (ssl == NULL) {
		snprintf(err, err_size, "TLS could not be started");
		return NULL;
	}
	if (inet_pton(AF_INET, host, &a4) == 1 || inet_pton(AF_INET6, host, &a6) == 1)
		ok = X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host) == 1;
	else
		ok = SSL_set1_host(ssl, host) == 1 && SSL_set_tlsext_host_name(ssl, host) == 1;
	if (!ok || SSL_set_fd(ssl, fd) != 1) {
		snprintf(err, err_size, "\"%s\" cannot be checked against a certificate", host);
		SSL_free(ssl);
		return NULL;
	}
	/* A port that does not speak TLS may say nothing at all, so the
	 * handshake alone has a bound, whatever the request's is. */
	getsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &was, &was_len);
	if (was.tv_sec == 0 && was.tv_usec == 0)
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof(bound));
	do {
		errno = 0;
		r = SSL_connect(ssl);
	} while (r != 1 && errno == EINTR && SSL_get_error(ssl, r) == SSL_ERROR_WANT_READ);
	if (r != 1) {
		if (errno == EAGAIN)
			snprintf(err, err_size, "no TLS answer from it; if you gave --port, leave it out: "
			                        "that one may not be the encrypted port");
		else
			explain(ssl, host, err, err_size);
		SSL_free(ssl);
		return NULL;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &was, sizeof(was));
	return ssl;
}

static ssize_t tls_read_once(void *t, void *buf, size_t n)
{
	int r;

	ERR_clear_error();
	errno = 0;
	r = SSL_read((SSL *)t, buf, n > INT_MAX ? INT_MAX : (int)n);
	if (r > 0)
		return r;
	switch (SSL_get_error((SSL *)t, r)) {
	case SSL_ERROR_ZERO_RETURN:
		return 0;
	case SSL_ERROR_WANT_READ:
	case SSL_ERROR_WANT_WRITE:
		/* A timed-out receive (SO_RCVTIMEO) and a record without data
		 * look alike here, and only the first leaves EAGAIN. */
		if (errno != EAGAIN)
			errno = EINTR;
		return -1;
	default:
		if (errno == 0 || errno == EINTR || errno == EAGAIN)
			errno = EIO;
		return -1;
	}
}

static int tls_write_all(void *t, const void *buf, size_t n)
{
	const char *p = buf;

	while (n > 0) {
		int r;

		ERR_clear_error();
		errno = 0;
		r = SSL_write((SSL *)t, p, n > INT_MAX ? INT_MAX : (int)n);
		if (r > 0) {
			p += r;
			n -= (size_t)r;
			continue;
		}
		r = SSL_get_error((SSL *)t, r);
		if ((r != SSL_ERROR_WANT_READ && r != SSL_ERROR_WANT_WRITE) || errno == EAGAIN)
			return -1;
	}
	return 0;
}

static int tls_pending(void *t)
{
	return SSL_pending((SSL *)t) > 0;
}

static void tls_close(void *t)
{
	SSL_shutdown((SSL *)t);
	SSL_free((SSL *)t);
}

const struct cix_transport *cix_tls_transport(void)
{
	static const struct cix_transport tls = {
		tls_open, tls_read_once, tls_write_all, tls_pending, tls_close
	};

	return &tls;
}

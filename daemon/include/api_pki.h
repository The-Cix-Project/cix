#ifndef API_PKI_H
#define API_PKI_H

#include <stddef.h>

/*
 * api_pki -- REST handlers for the certificate authority tier: the
 * root CA, the intermediate that signs day-to-day certificates, the
 * certificates themselves, and the reset that rebuilds the lot
 * (ADR-0046/0047).
 *
 * reissue_host_pki_cert() lives here rather than in main.c because
 * three of its four callers are these handlers: creating a CA, creating
 * an intermediate and resetting the tier all invalidate the daemon's
 * own certificate. The fourth caller is a site-configuration change,
 * which is why it is exported rather than static.
 */

/*
 * Reissues the daemon's own certificate. Exported because a site
 * configuration change invalidates it too, and that handler stays in
 * main.c -- one reissue path rather than two that agree until they do
 * not.
 */
void reissue_host_pki_cert(void);

/* Reissues it only when it does not carry the host's present name and
 * address, and returns 1 when it did. */
int host_pki_cert_sync(void);

/* main.c: the address the API is served on, "0.0.0.0" for every one. */
const char *control_plane_address(void);

void handle_pki_ca_create(int fd, const char *body, size_t body_len);
void handle_pki_ca_get(int fd);
void handle_pki_cert_create(int fd, const char *body, size_t body_len);
void handle_pki_cert_delete(int fd, const char *name);
void handle_pki_cert_get_one(int fd, const char *name);
void handle_pki_cert_list(int fd);
void handle_pki_intermediate_create(int fd, const char *body, size_t body_len);
void handle_pki_intermediate_get(int fd);
void handle_pki_reset(int fd, const char *body, size_t body_len);
void handle_pki_ca_reissue(int fd); /* ADR-0395 */

/* #415/ADR-0281: the whole store off the box and back, passphrase-encrypted. */
void handle_pki_export(int fd, const char *body, size_t body_len);
void handle_pki_import(int fd, const char *body, size_t body_len);

#endif /* API_PKI_H */

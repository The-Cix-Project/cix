#ifndef API_LDAP_H
#define API_LDAP_H

#include <stddef.h>

/*
 * api_ldap -- REST handlers for the directory: server containers, the
 * client configuration every container authenticates through, and the
 * users and groups themselves (issue #66).
 *
 * The server registration is deliberately here and not with the users:
 * it is "which container provides this service", the same shape as
 * DNS/NTP/syslog server registration, while a user is identity data
 * this platform owns. ldap.c owns both; this is where they meet HTTP.
 */

void handle_ldap_config_get(int fd);
void handle_ldap_config_put(int fd, const char *body, size_t body_len);
void handle_ldap_group_create(int fd, const char *body, size_t body_len);
void handle_ldap_group_delete(int fd, const char *name);
void handle_ldap_group_get_one(int fd, const char *name);
void handle_ldap_group_list(int fd);
void handle_ldap_group_update(int fd, const char *name, const char *body, size_t body_len);
void handle_ldap_server_create(int fd, const char *body, size_t body_len);
void handle_ldap_server_delete(int fd, const char *name);
void handle_ldap_server_list(int fd);
void handle_ldap_user_create(int fd, const char *body, size_t body_len);
void handle_ldap_user_delete(int fd, const char *name);
void handle_ldap_user_get_one(int fd, const char *name);

/* ADR-0317 section 8 (#543): one user's app passwords. The /whoami
 * forms call these with the session's own user. */
void handle_ldap_app_passwords_list(int fd, const char *user);
void handle_ldap_app_password_create(int fd, const char *user, const char *body, size_t body_len);
void handle_ldap_app_password_delete(int fd, const char *user, const char *app);
void handle_ldap_user_list(int fd);
void handle_ldap_user_update(int fd, const char *name, const char *body, size_t body_len);

/*
 * ADR-0420 (#782): the full PUT body for a PATCH, the merge patch laid
 * over the stored user or group. 0 on success, else the HTTP status to
 * answer (400 or 404) with err written. w holds an object either way.
 */
struct json_writer;
int ldap_user_patch_body(const char *name, const char *patch, size_t patch_len,
                         struct json_writer *w, char *err, size_t errsz);
int ldap_group_patch_body(const char *name, const char *patch, size_t patch_len,
                          struct json_writer *w, char *err, size_t errsz);

#endif /* API_LDAP_H */

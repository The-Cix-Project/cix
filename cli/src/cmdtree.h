/*
 * The CLI command tree (#151).
 *
 * One table describing what commands, subcommands and flags exist, so
 * completion can reach the end of a command instead of stopping at the
 * first word.
 *
 * Why a table rather than reading the parser: dispatch_command() is a
 * hand-written strcmp() chain and each cmd_* function parses its own
 * flags inline, so the surface exists only as control flow. Completion
 * needs it as data.
 *
 * The obvious risk is that this becomes a second model that drifts from
 * the parser -- and a completion offering a flag the parser rejects is
 * worse than no completion at all. test_clitree.c is what makes that a
 * build failure rather than a surprise: it re-derives the command set
 * from cli/src/main.c itself and refuses to agree to disagree.
 *
 * Generated once by structural extraction from main.c (the dispatcher
 * chain, the per-command strcmp() routing, and the "--flag=" literals in
 * each function), then committed as data. Every subcommand named in any
 * usage banner in main.c was covered by that extraction, which is how it
 * was checked rather than assumed.
 */
#ifndef CIX_CLI_CMDTREE_H
#define CIX_CLI_CMDTREE_H

struct cli_node {
	const char *name;
	const char *const *flags; /* NULL-terminated, or NULL for none */
	const struct cli_node *subs; /* name==NULL terminated, or NULL */
};

static const char *const n_login_flags[] = {
	"--password=",
	"--username=",
	NULL
};

static const char *const n_schedule_set_flags[] = {
	"--action=",
	"--catch-up",
	"--daily-at=",
	"--disabled",
	"--every-days=",
	"--every-hours=",
	"--every-minutes=",
	"--every-seconds=",
	"--params=",
	"--weekly-at=",
	"--weekly-on=",
	"--window-minutes=",
	NULL
};

static const struct cli_node n_schedule_subs[] = {
	{ "actions", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "run", NULL, NULL },
	{ "set", n_schedule_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pipeline_flags[] = {
	"--all",
	NULL
};

static const char *const n_pipeline_runs_flags[] = {
	"--name=",
	"--image=",
	"--limit=",
	NULL
};

static const char *const n_pipeline_config_flags[] = {
	"--run-retention=",
	"--gate-publish=",
	"--gate-roll=",
	"--gate-deploy=",
	NULL
};

static const struct cli_node n_pipeline_subs[] = {
	{ "approvals", NULL, NULL },
	{ "approve", NULL, NULL },
	{ "revoke", NULL, NULL },
	{ "config", n_pipeline_config_flags, NULL },
	{ "runs", n_pipeline_runs_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_logout_flags[] = {
	"--host=",
	NULL
};

static const char *const n_update_flags[] = {
	"--image-sha256=",
	"--image-url=",
	"--image=",
	"--kernel=",
	NULL
};

static const struct cli_node n_boot_next_subs[] = {
	{ "a", NULL, NULL },
	{ "b", NULL, NULL },
	{ "clear", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_boot_manager_flags[] = {
	"--path=",
	"--url=",
	"--sha256=",
	NULL
};

/* Shared by every family whose bare form shows its state. */
static const struct cli_node n_show_only_subs[] = {
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_backup_flags[] = {
	"--output=",
	NULL
};

static const char *const n_restore_flags[] = {
	"--input=",
	NULL
};

static const char *const n_site_set_flags[] = {
	"--domain-suffix=",
	"--instance-name=",
	"--site-name=",
	NULL
};

static const struct cli_node n_site_subs[] = {
	{ "set", n_site_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_daemon_config_set_flags[] = {
	"--disable-http",
	"--disable-https",
	"--enable-http",
	"--enable-https",
	"--https-port=",
	"--port=",
	NULL
};

static const struct cli_node n_daemon_config_subs[] = {
	{ "set", n_daemon_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0287: management-address set takes a positional address, not
 * flags -- the network is derived from it. */
static const struct cli_node n_management_address_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ "reset", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_backup_config_set_flags[] = {
	"--clear-disk",
	"--disable",
	"--disk=",
	"--enable",
	"--interval-hours=",
	NULL
};

static const struct cli_node n_backup_config_subs[] = {
	{ "set", n_backup_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ "snapshot-now", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0418: `backup` downloads a bundle; `backup config` is its family. */
static const struct cli_node n_backup_subs[] = {
	{ "config", NULL, n_backup_config_subs },
	{ NULL, NULL, NULL },
};

static const char *const n_rolling_config_set_flags[] = {
	"--jitter-window-seconds=",
	"--rollback-window-seconds=",
	NULL
};

static const struct cli_node n_rolling_config_subs[] = {
	{ "set", n_rolling_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_build_config_set_flags[] = {
	"--cpu-max=",
	"--max-concurrent-jobs=",
	"--memory-max-ceiling=",
	"--memory-max=",
	NULL
};

static const struct cli_node n_pkg_build_config_subs[] = {
	{ "set", n_pkg_build_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_tls_throttle_set_flags[] = {
	"--block-seconds=",
	"--disabled",
	"--enabled",
	"--log-interval-seconds=",
	"--threshold=",
	"--window-seconds=",
	NULL
};

static const struct cli_node n_tls_throttle_subs[] = {
	{ "set", n_tls_throttle_set_flags, NULL },
	{ "show", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_control_plane_reservation_flags[] = {
	"--cpu-percent=",
	"--disabled",
	"--enabled",
	"--memory-bytes=",
	NULL
};

static const struct cli_node n_control_plane_reservation_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kernel_policy_flags[] = {
	"--channel=",
	NULL
};

static const struct cli_node n_kernel_policy_subs[] = {
	{ "refresh", NULL, NULL },
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_esp_flags[] = {
	"--default=",
	"--timeout=",
	NULL
};

static const struct cli_node n_esp_subs[] = {
	{ "rm-entry", NULL, NULL },
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_boot_console_flags[] = {
	"--console=",
	"--extra=",
	NULL
};

static const struct cli_node n_boot_console_subs[] = {
	{ "set", n_boot_console_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0418: the boot family under one word. */
static const struct cli_node n_boot_subs[] = {
	{ "console", NULL, n_boot_console_subs },
	{ "manager", n_boot_manager_flags, n_show_only_subs },
	{ "next", NULL, n_boot_next_subs },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_hostauth_config_set_flags[] = {
	"--admin-group=",
	"--idle-timeout-seconds=",
	"--ldap-base-dn=",
	"--ldap-disable",
	"--ldap-enable",
	"--ldap-port=",
	"--ldap-server=",
	"--ldap-tls",
	"--no-ldap-tls",
	"--app-password-identity-writer=",
	"--no-app-password-identity-writers",
	"--owner-user=",
	"--no-owner-users",
	"--owner-only=",
	"--no-owner-only",
	"--protected-group=",
	"--no-protected-groups",
	NULL
};

static const struct cli_node n_hostauth_config_subs[] = {
	{ "set", n_hostauth_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_hostauth_sessions_subs[] = {
	{ "ls", NULL, NULL },
	{ "revoke", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_hostauth_permissions_subs[] = {
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set", NULL, NULL },
	{ "vocabulary", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0418: the host-auth family under one word. */
static const struct cli_node n_hostauth_subs[] = {
	{ "config", NULL, n_hostauth_config_subs },
	{ "permission", NULL, n_hostauth_permissions_subs },
	{ "session", NULL, n_hostauth_sessions_subs },
	{ NULL, NULL, NULL },
};

/* ADR-0317 (#544): app passwords -- the same three verbs for your own
 * (`app-password`) and for anyone's (`ldap user app-password`). */
static const struct cli_node n_app_password_subs[] = {
	{ "add", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_iso_build_flags[] = {
	"--disk=",
	"--gateway=",
	"--interface=",
	"--ip=",
	"--prefix=",
	"--wait",
	NULL
};

static const char *const n_iso_publish_flags[] = {
	"--wait",
	NULL
};

static const struct cli_node n_iso_subs[] = {
	{ "build", n_iso_build_flags, NULL },
	{ "publish", n_iso_publish_flags, NULL },
	{ "published", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_routes_add_flags[] = {
	"--default",
	"--dest=",
	"--gateway=",
	"--prefix=",
	NULL
};

static const char *const n_routes_rm_flags[] = {
	"--default",
	"--dest=",
	"--prefix=",
	NULL
};

static const char *const n_events_flags[] = {
	"--follow",
	"--subscribe=",
	NULL
};

static const struct cli_node n_events_subs[] = {
	{ "verify", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_assembly_subs[] = {
	{ "start", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_routes_subs[] = {
	{ "add", n_routes_add_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", n_routes_rm_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_storage_add_partition_flags[] = {
	"--name=",
	"--size-mib=",
	NULL
};

static const char *const n_storage_format_flags[] = {
	"--fs-type=",
	NULL
};

static const char *const n_storage_quota_flags[] = {
	"--mode=",
	NULL
};

static const char *const n_storage_grow_partition_flags[] = {
	"--size-mib=",
	NULL
};

static const char *const n_storage_logs_migrate_flags[] = {
	"--disk=",
	NULL
};

/* ADR-0418: `migrate status` beside `migrate`, one family. */
static const struct cli_node n_storage_migrate_subs[] = {
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0364: no migrate status; the outcome is on the placement. */
static const struct cli_node n_storage_data_subs[] = {
	{ "dir", NULL, NULL },
	{ "migrate", n_storage_logs_migrate_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_storage_logs_subs[] = {
	{ "migrate", n_storage_logs_migrate_flags, n_storage_migrate_subs },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_storage_rebuildable_migrate_flags[] = {
	"--disk=",
	NULL
};

static const struct cli_node n_storage_rebuildable_subs[] = {
	{ "migrate", n_storage_rebuildable_migrate_flags, n_storage_migrate_subs },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_storage_role_create_flags[] = {
	"--disk=",
	"--role=",
	NULL
};

static const struct cli_node n_storage_role_subs[] = {
	{ "create", n_storage_role_create_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0418: a disk's partitions are one family. */
static const struct cli_node n_storage_partition_subs[] = {
	{ "add", n_storage_add_partition_flags, NULL },
	{ "grow", n_storage_grow_partition_flags, NULL },
	{ "rm", NULL, NULL },
	{ "table", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_storage_format_subs[] = {
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

/*
 * One `storage` command. The disk/partition subcommands and the
 * placement ones (where the log store and rebuildable data live) were
 * two top-level commands until the disks->storage rename collided
 * them; their subcommand names do not overlap, so they are one list
 * rather than an artificial `storage placement ...` level. A family
 * is one word under it (ADR-0418): `role`, `partition`.
 */
static const struct cli_node n_storage_subs[] = {
	{ "format", n_storage_format_flags, n_storage_format_subs },
	{ "free-space", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "partition", NULL, n_storage_partition_subs },
	{ "quota", n_storage_quota_flags, NULL },
	{ "role", NULL, n_storage_role_subs },
	{ "logs", NULL, n_storage_logs_subs },
	{ "rebuildable", NULL, n_storage_rebuildable_subs },
	{ "data", NULL, n_storage_data_subs },
	{ "unmount", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_logs_config_flags[] = {
	"--max-bytes=",
	"--min-level=",
	NULL
};

static const char *const n_logs_flags[] = {
	"--container=",
	"--level=",
	"--regex=",
	"--since=",
	"--source=",
	"--tail=",
	NULL
};

static const struct cli_node n_logs_subs[] = {
	{ "config", n_logs_config_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_dhcp_flags[] = {
	"--dns=",
	"--hostname=",
	"--ip=",
	"--lease-seconds=",
	"--mac=",
	"--network=",
	"--range=",
	"--relay=",
	"--router=",
	"--server=",
	"--service=",
	NULL
};

static const struct cli_node n_dhcp_subs[] = {
	{ "disable", NULL, NULL },
	{ "enable", NULL, NULL },
	{ "leases", NULL, NULL },
	{ "relay", NULL, NULL },
	{ "remove", NULL, NULL },
	{ "server", NULL, NULL },
	{ "show", NULL, NULL },
	{ "static", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_zswap_flags[] = {
	"--compressor=",
	"--disable",
	"--enable",
	"--max-pool-percent=",
	NULL
};

static const struct cli_node n_zswap_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_wireless_flags[] = {
	"--clear",
	"--country=",
	NULL
};

static const struct cli_node n_wireless_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0368 */
static const struct cli_node n_mcp_subs[] = {
	{ "off", NULL, NULL },
	{ "on", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pager_subs[] = {
	{ "off", NULL, NULL },
	{ "on", NULL, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_swap_enable_flags[] = {
	"--disk=",
	"--size-mb=",
	NULL
};

static const struct cli_node n_swap_subs[] = {
	{ "disable", NULL, NULL },
	{ "enable", n_swap_enable_flags, NULL },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_server_health_subs[] = {
	{ "drain", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "undrain", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_factory_reset_flags[] = {
	"--confirm=",
	NULL
};

static const char *const n_volume_backups_flags[] = {
	"--disable",
	"--enable",
	"--retain=",
	"--while-running=",
	NULL
};

static const char *const n_volume_flags[] = {
	"--adopt",
	"--disk=",
	"--gid=",
	"--name=",
	"--nocow",
	"--owner-gid=",
	"--owner-uid=",
	"--recursive",
	"--root",
	"--uid=",
	NULL
};

static const struct cli_node n_volume_subs[] = {
	{ "backup", NULL, NULL },
	{ "backups", n_volume_backups_flags, NULL },
	{ "create", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "migrate", NULL, NULL },
	{ "owner", NULL, NULL },
	{ "quota", NULL, NULL },
	{ "restore", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "show", NULL, NULL },
	{ "usage", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kmsg_flags[] = {
	"--tail=",
	NULL
};

static const struct cli_node n_process_subs[] = {
	{ "kill", NULL, NULL },
	{ "ls", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_resolv_set_flags[] = {
	"--nameserver=",
	NULL
};

static const struct cli_node n_resolv_subs[] = {
	{ "set", n_resolv_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_console_flags[] = {
	"--console=",
	NULL
};

static const char *const n_release_key_set_flags[] = {
	"--key=",
	NULL
};

static const struct cli_node n_release_key_subs[] = {
	{ "clear", NULL, NULL },
	{ "set", n_release_key_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_signing_keys_set_flags[] = {
	"--cert=",
	"--key=",
	NULL
};

static const struct cli_node n_signing_keys_subs[] = {
	{ "clear", NULL, NULL },
	{ "set", n_signing_keys_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_sysctl_set_flags[] = {
	"--no-persist",
	"--value=",
	NULL
};

static const struct cli_node n_sysctl_subs[] = {
	{ "get", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set", n_sysctl_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kmod_load_flags[] = {
	"--option=",
	NULL
};


static const char *const n_trust_anchors_add_flags[] = {
	"--file=",
	NULL
};

static const struct cli_node n_trust_anchors_subs[] = {
	{ "add", n_trust_anchors_add_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kmod_config_set_flags[] = {
	"--autoload",
	"--no-autoload",
	"--option=",
	NULL
};

static const struct cli_node n_kmod_config_subs[] = {
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set", n_kmod_config_set_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kmod_policy_set_flags[] = {
	"--allowlist=",
	"--autoload=",
	"--blacklist=",
	NULL
};

static const struct cli_node n_kmod_policy_subs[] = {
	{ "set", n_kmod_policy_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_modeswitch_policy_set_flags[] = {
	"--mode=",
	NULL
};

static const struct cli_node n_modeswitch_policy_subs[] = {
	{ "set", n_modeswitch_policy_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_kmod_scan_subs[] = {
	{ "run", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_kmod_build_flags[] = {
	"--keep-on-failure",
	"--symbol=",
	"--upgrade",
	"--version=",
	"--wait",
	NULL
};

/* ADR-0418: the kernel-module family under one word. */
static const struct cli_node n_kmod_family_subs[] = {
	{ "build", n_kmod_build_flags, NULL },
	{ "config", NULL, n_kmod_config_subs },
	{ "load", n_kmod_load_flags, NULL },
	{ "ls", NULL, NULL },
	{ "policy", NULL, n_kmod_policy_subs },
	{ "scan", NULL, n_kmod_scan_subs },
	{ "show", NULL, NULL },
	{ "unload", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_ntp_config_set_flags[] = {
	"--server=",
	NULL
};

static const struct cli_node n_ntp_config_subs[] = {
	{ "set", n_ntp_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_ntp_server_register_flags[] = {
	"--container=",
	NULL
};

static const struct cli_node n_ntp_server_subs[] = {
	{ "ls", NULL, NULL },
	{ "register", n_ntp_server_register_flags, NULL },
	{ "unregister", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_ntp_subs[] = {
	{ "config", NULL, n_ntp_config_subs },
	{ "server", NULL, n_ntp_server_subs },
	{ "status", NULL, NULL },
	{ "sync", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_syslog_target_register_flags[] = {
	"--container=",
	NULL
};

static const struct cli_node n_syslog_target_subs[] = {
	{ "ls", NULL, NULL },
	{ "register", n_syslog_target_register_flags, NULL },
	{ "unregister", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_syslog_subs[] = {
	{ "target", NULL, n_syslog_target_subs },
	{ NULL, NULL, NULL },
};

static const char *const n_time_set_flags[] = {
	"--unixtime=",
	NULL
};

static const struct cli_node n_time_subs[] = {
	{ "set", n_time_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_deployment_apply_flags[] = {
	"--secret=",
	NULL
};

static const char *const n_container_console_flags[] = {
	"--console=",
	NULL
};

static const struct cli_node n_container_device_subs[] = {
	{ "attach", NULL, NULL },
	{ "detach", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_container_edit_flags[] = {
	"--json=",
	NULL
};

static const char *const n_container_files_get_flags[] = {
	"--output=",
	"--path=",
	NULL
};

static const char *const n_container_files_put_flags[] = {
	"--file=",
	"--mode=",
	"--path=",
	NULL
};

static const struct cli_node n_container_files_subs[] = {
	{ "get", n_container_files_get_flags, NULL },
	{ "put", n_container_files_put_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_container_network_attach_flags[] = {
	"--ifname=",
	"--ip=",
	"--network=",
	NULL
};

static const struct cli_node n_container_network_subs[] = {
	{ "attach", n_container_network_attach_flags, NULL },
	{ "detach", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_deployment_add_flags[] = {
	"--file=",
	"--name=",
	NULL
};

static const char *const n_deployment_commit_flags[] = {
	"--file=",
	"--source=",
	"--version=",
	"--wait",
	NULL
};

/* #371: was n_deployment_subs, promoted to a top-level noun. */
static const struct cli_node n_deployment_subs[] = {
	{ "add", n_deployment_add_flags, NULL },
	{ "apply", n_deployment_apply_flags, NULL },
	{ "commit", n_deployment_commit_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_container_run_flags[] = {
	"--after=",
	"--cap-add=",
	"--capture-output",
	"--console=",
	"--cpu-max=",
	"--cpuset=",
	"--depends-on=",
	"--device=",
	"--disk-quota=",
	"--dns-register",
	"--dns-server=",
	"--env=",
	"--file-owner=",
	"--file=",
	"--follow-rolling",
	"--follow-rolling-jitter-seconds=",
	"--image=",
	"--interface=",
	"--ip-forward",
	"--ksm",
	"--ldap-allow-group=",
	"--ldap-deny-group=",
	"--ldap-login-home=",
	"--ldap-login-shell=",
	"--ldap-client",
	"--ldap-group=",
	"--ldap-provision",
	"--ldap-secret-dir=",
	"--ldap-uid=",
	"--ldap-user=",
	"--memory-max=",
	"--memory-swap-max=",
	"--name=",
	"--network=",
	"--on-exit=",
	"--oneshot=",
	"--optional-device=",
	"--pids-max=",
	"--pki-cert-dir=",
	"--pki-cert=",
	"--pki-days=",
	"--pki-issue",
	"--ready=",
	"--reserve-devices",
	"--restart-delay=",
	"--restart=",
	"--rootfs=",
	"--route=",
	"--service=",
	"--sysctl=",
	"--userns",
	"--volume=",
	NULL
};

static const struct cli_node n_container_service_subs[] = {
	{ "restart", NULL, NULL },
	{ "start", NULL, NULL },
	{ "stop", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_container_volume_attach_flags[] = {
	"--path=",
	"--read-only",
	"--volume=",
	NULL
};

static const struct cli_node n_container_volume_subs[] = {
	{ "attach", n_container_volume_attach_flags, NULL },
	{ "detach", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_container_sysctl_flags[] = {
	"--unset=",
	NULL
};

static const char *const n_container_ls_flags[] = {
	"--all",
	"--tree",
	NULL
};

static const struct cli_node n_container_rootfs_subs[] = {
	{ "changes", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_container_subs[] = {
	{ "console", n_container_console_flags, NULL },
	{ "device", NULL, n_container_device_subs },
	{ "drift", NULL, NULL },
	{ "edit", n_container_edit_flags, NULL },
	{ "files", NULL, n_container_files_subs },
	{ "inspect", NULL, NULL },
	{ "ls", n_container_ls_flags, NULL },
	{ "network", NULL, n_container_network_subs },
	{ "pause", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "rootfs", NULL, n_container_rootfs_subs },
	{ "run", n_container_run_flags, NULL },
	{ "service", NULL, n_container_service_subs },
	{ "start", NULL, NULL },
	{ "stats", NULL, NULL },
	{ "stop", NULL, NULL },
	{ "sysctl", n_container_sysctl_flags, NULL },
	{ "unpause", NULL, NULL },
	{ "volume", NULL, n_container_volume_subs },
	{ NULL, NULL, NULL },
};

static const char *const n_network_attach_interface_flags[] = {
	"--interface=",
	"--vlan=",
	NULL
};

static const char *const n_network_create_flags[] = {
	"--address=",
	"--alloc-end=",
	"--alloc-start=",
	"--name=",
	"--prefix=",
	"--subnet=",
	NULL
};

static const char *const n_network_detach_interface_flags[] = {
	"--interface=",
	NULL
};

static const char *const n_network_set_pool_flags[] = {
	"--alloc-end=",
	"--alloc-start=",
	NULL
};

static const struct cli_node n_network_subs[] = {
	{ "attach-interface", n_network_attach_interface_flags, NULL },
	{ "create", n_network_create_flags, NULL },
	{ "detach-interface", n_network_detach_interface_flags, NULL },
	{ "flap-interface", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "ports", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set-pool", n_network_set_pool_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_image_create_flags[] = {
	"--name=",
	NULL
};

static const char *const n_image_gc_flags[] = {
	"--dry-run",
	"--measure",
	NULL
};

static const char *const n_image_manifest_rm_flags[] = {
	"--image=",
	"--package=",
	NULL
};

static const char *const n_image_manifest_set_flags[] = {
	"--image=",
	"--mode=",
	"--package=",
	"--version=",
	NULL
};

static const char *const n_image_manifest_show_flags[] = {
	"--image=",
	"--version=",
	NULL
};

static const struct cli_node n_image_manifest_subs[] = {
	{ "rm", n_image_manifest_rm_flags, NULL },
	{ "set", n_image_manifest_set_flags, NULL },
	{ "show", n_image_manifest_show_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_image_recipe_add_flags[] = {
	"--file=",
	"--name=",
	NULL
};

static const struct cli_node n_image_recipe_subs[] = {
	{ "add", n_image_recipe_add_flags, NULL },
	{ "export", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_image_apply_recipe_flags[] = {
	"--allow-downgrade",
	NULL
};

static const char *const n_image_policy_flags[] = {
	"--apply=",
	"--downgrade=",
	"--keep=",
	"--recipe=",
	NULL
};

static const struct cli_node n_image_subs[] = {
	{ "apply-recipe", n_image_apply_recipe_flags, NULL },
	{ "create", n_image_create_flags, NULL },
	{ "gc", n_image_gc_flags, NULL },
	{ "ls", NULL, NULL },
	{ "manifest", NULL, n_image_manifest_subs },
	{ "materialize", NULL, NULL },
	{ "policy", n_image_policy_flags, NULL },
	{ "recipe", NULL, n_image_recipe_subs },
	{ "rm", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_device_subs[] = {
	{ "ls", NULL, NULL },
	{ "modeswitch", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_devicemap_create_flags[] = {
	"--kind=",
	"--name=",
	"--selector=",
	NULL
};

static const struct cli_node n_devicemap_subs[] = {
	{ "create", n_devicemap_create_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_dns_forwarders_flags[] = {
	"--forwarder=",
	NULL
};

static const struct cli_node n_dns_forwarders_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_dns_provision_flags[] = {
	"--no-resolver",
	"--replica=",
	NULL
};

static const char *const n_dns_record_create_flags[] = {
	"--ip=",
	"--name=",
	"--ptr=",
	NULL
};

static const char *const n_dns_record_update_flags[] = {
	"--ip=",
	"--name=",
	"--ptr=",
	NULL
};

static const struct cli_node n_dns_record_subs[] = {
	{ "create", n_dns_record_create_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "update", n_dns_record_update_flags, NULL },
	{ NULL, NULL, NULL },
};

/* #760 */
static const char *const n_dns_cname_create_flags[] = {
	"--name=",
	"--target=",
	NULL
};

static const struct cli_node n_dns_cname_subs[] = {
	{ "create", n_dns_cname_create_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_dns_server_register_flags[] = {
	"--container=",
	"--hosts-path=",
	NULL
};

static const struct cli_node n_dns_server_subs[] = {
	{ "ls", NULL, NULL },
	{ "register", n_dns_server_register_flags, NULL },
	{ "unregister", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_dns_subs[] = {
	{ "cname", NULL, n_dns_cname_subs },
	{ "forwarders", n_dns_forwarders_flags, n_dns_forwarders_subs },
	{ "provision", n_dns_provision_flags, NULL },
	{ "record", NULL, n_dns_record_subs },
	{ "server", NULL, n_dns_server_subs },
	{ NULL, NULL, NULL },
};

static const char *const n_ldap_config_set_flags[] = {
	"--base-dn=",
	"--bind-dn=",
	"--bind-password=",
	"--client-tls",
	"--client-uri=",
	"--no-client-tls",
	"--no-server-plaintext",
	"--no-server-tls",
	"--restart-servers",
	"--server-plaintext",
	"--server-plaintext-port=",
	"--server-tls",
	"--server-tls-port=",
	"--start-gid=",
	"--start-uid=",
	"--login-allow-group=",
	"--login-deny-group=",
	"--no-login-allow-groups",
	"--no-login-deny-groups",
	"--login-shell=",
	"--login-home=",
	NULL
};

static const struct cli_node n_ldap_config_subs[] = {
	{ "set", n_ldap_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_ldap_group_add_flags[] = {
	"--gidnumber=",
	"--name=",
	NULL
};

static const char *const n_ldap_group_update_flags[] = {
	"--gidnumber=",
	"--name=",
	"--new-name=",
	NULL
};

static const struct cli_node n_ldap_group_subs[] = {
	{ "add", n_ldap_group_add_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "update", n_ldap_group_update_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_ldap_server_register_flags[] = {
	"--config-path=",
	"--container=",
	NULL
};

static const struct cli_node n_ldap_server_subs[] = {
	{ "ls", NULL, NULL },
	{ "register", n_ldap_server_register_flags, NULL },
	{ "unregister", NULL, NULL },
	{ NULL, NULL, NULL },
};

/*
 * add and update share these: both hand their arguments to
 * build_ldap_user_body(), so the parser genuinely accepts the same set
 * on each. Attributing them was what the reverse check made possible --
 * the flags live in the shared helper, not in either cmd_ function.
 */
static const char *const n_ldap_user_body_flags[] = {
	"--can-search",
	"--disabled",
	"--givenname=",
	"--homedirectory=",
	"--loginshell=",
	"--mail=",
	"--name=",
	"--new-name=",
	"--password=",
	"--primarygroup=",
	"--secondary-groups=",
	"--sn=",
	"--ssh-key=",
	"--uidnumber=",
	NULL
};

static const struct cli_node n_ldap_user_subs[] = {
	{ "add", n_ldap_user_body_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "update", n_ldap_user_body_flags, NULL },
	{ "app-password", NULL, n_app_password_subs },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_ldap_subs[] = {
	{ "config", NULL, n_ldap_config_subs },
	{ "group", NULL, n_ldap_group_subs },
	{ "server", NULL, n_ldap_server_subs },
	{ "user", NULL, n_ldap_user_subs },
	{ NULL, NULL, NULL },
};

static const char *const n_pki_ca_bootstrap_flags[] = {
	"--common-name=",
	"--days=",
	NULL
};

static const struct cli_node n_pki_ca_subs[] = {
	{ "bootstrap", n_pki_ca_bootstrap_flags, NULL },
	{ "reissue", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pki_cert_create_flags[] = {
	"--days=",
	"--name=",
	"--sans=",
	NULL
};

static const struct cli_node n_pki_cert_subs[] = {
	{ "create", n_pki_cert_create_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pki_intermediate_bootstrap_flags[] = {
	"--common-name=",
	"--days=",
	NULL
};

static const struct cli_node n_pki_intermediate_subs[] = {
	{ "bootstrap", n_pki_intermediate_bootstrap_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pki_reset_flags[] = {
	"--intermediate-common-name=",
	"--intermediate-days=",
	"--leaf-days=",
	"--root-common-name=",
	"--root-days=",
	NULL
};

static const char *const n_pki_export_flags[] = {
	"--out=",
	"--passphrase-file=",
	NULL
};

static const char *const n_pki_import_flags[] = {
	"--in=",
	"--passphrase-file=",
	NULL
};

static const struct cli_node n_pki_subs[] = {
	{ "ca", NULL, n_pki_ca_subs },
	{ "cert", NULL, n_pki_cert_subs },
	{ "export", n_pki_export_flags, NULL },
	{ "import", n_pki_import_flags, NULL },
	{ "intermediate", NULL, n_pki_intermediate_subs },
	{ "reset", n_pki_reset_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_repository_set_flags[] = {
	"--clear-token",
	"--push=",
	"--token=",
	"--url=",
	NULL
};

static const struct cli_node n_pkg_repository_subs[] = {
	{ "add", n_pkg_repository_set_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set", n_pkg_repository_set_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_artifact_export_flags[] = {
	"--out=",
	NULL
};

static const char *const n_pkg_build_log_flags[] = {
	"--image=",
	"--name=",
	NULL
};

static const char *const n_pkg_build_logs_flags[] = {
	"--file=",
	"--last",
	NULL
};

static const struct cli_node n_pkg_buildenv_subs[] = {
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_cache_config_set_flags[] = {
	"--max-bytes=",
	"--source-max-bytes=",
	NULL
};

static const struct cli_node n_pkg_cache_config_subs[] = {
	{ "set", n_pkg_cache_config_set_flags, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* ADR-0418: the artifact cache and the build logs, one word each. */
static const struct cli_node n_pkg_cache_subs[] = {
	{ "clear", NULL, NULL },
	{ "config", NULL, n_pkg_cache_config_subs },
	{ "status", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pkg_build_subs[] = {
	{ "log", n_pkg_build_log_flags, NULL },
	{ "logs", n_pkg_build_logs_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_cancel_flags[] = {
	"--image=",
	"--name=",
	NULL
};

static const char *const n_pkg_hostbuild_flags[] = {
	"--deploy",
	"--keep-on-failure",
	"--upgrade",
	"--version=",
	"--wait",
	NULL
};

static const char *const n_pkg_install_flags[] = {
	"--image=",
	"--keep-on-failure",
	"--name=",
	"--upgrade",
	"--version=",
	NULL
};

static const char *const n_pkg_policy_flags[] = {
	"--policy=",
	"--version=",
	NULL
};

static const char *const n_pkg_source_policy_flags[] = {
	"--channel=",
	"--depth=",
	"--pinned=",
	NULL
};

static const struct cli_node n_pkg_source_policy_subs[] = {
	{ "clear", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "set", NULL, NULL },
	{ "set-default", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pkg_policy_subs[] = {
	{ "clear", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "set", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_recipe_add_flags[] = {
	"--file=",
	"--name=",
	"--source=",
	NULL
};

static const char *const n_pkg_recipe_commit_flags[] = {
	"--file=",
	"--name=",
	"--source=",
	"--wait",
	NULL
};

static const char *const n_pkg_recipe_rm_flags[] = {
	"--version=",
	NULL
};

static const char *const n_pkg_recipe_revise_flags[] = {
	"--name=",
	"--sha256=",
	"--source=",
	"--url=",
	"--verification=",
	"--version=",
	"--wait",
	NULL
};

static const char *const n_pkg_recipe_show_flags[] = {
	"--version=",
	NULL
};

static const struct cli_node n_pkg_queue_subs[] = {
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pkg_bad_versions_subs[] = {
	{ "clear", NULL, NULL },
	{ "ls", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_upstream_keys_add_flags[] = {
	"--file=",
	"--fingerprint=",
	NULL
};

static const struct cli_node n_pkg_upstream_keys_subs[] = {
	{ "add", n_pkg_upstream_keys_add_flags, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pkg_trusted_origins_subs[] = {
	{ "add", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "rm", NULL, NULL },
	{ "set", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_pkg_recipe_subs[] = {
	{ "add", n_pkg_recipe_add_flags, NULL },
	{ "commit", n_pkg_recipe_commit_flags, NULL },
	{ "revise", n_pkg_recipe_revise_flags, NULL },
	{ "rm", n_pkg_recipe_rm_flags, NULL },
	{ "show", n_pkg_recipe_show_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_source_set_flags[] = {
	"--catalogue-key=",
	"--clear-catalogue-key",
	"--clear-token",
	"--kind=",
	"--ref=",
	"--token=",
	"--trust-keys=",
	"--url=",
	"--write=",
	NULL
};

static const char *const n_pkg_source_own_flags[] = {
	"--clear",
	NULL
};

static const struct cli_node n_pkg_source_subs[] = {
	{ "add", n_pkg_source_set_flags, NULL },
	{ "catalogue", NULL, NULL },
	{ "ls", NULL, NULL },
	{ "own", n_pkg_source_own_flags, NULL },
	{ "policy", n_pkg_source_policy_flags, n_pkg_source_policy_subs },
	{ "rm", NULL, NULL },
	{ "set", n_pkg_source_set_flags, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_pkg_resume_flags[] = {
	"--image=",
	"--keep-on-failure",
	"--name=",
	"--version=",
	NULL
};

static const char *const n_pkg_sync_flags[] = {
	"--refetch=",
	"--wait",
	NULL
};

static const struct cli_node n_pkg_subs[] = {
	{ "artifact-export", n_pkg_artifact_export_flags, NULL },
	{ "artifact-publish", NULL, NULL },
	{ "build", NULL, n_pkg_build_subs },
	{ "buildenv", NULL, n_pkg_buildenv_subs },
	{ "cache", NULL, n_pkg_cache_subs },
	{ "cancel", n_pkg_cancel_flags, NULL },
	{ "drift", NULL, NULL },
	{ "verify", NULL, NULL },
	{ "hostbuild", n_pkg_hostbuild_flags, NULL },
	{ "install", n_pkg_install_flags, NULL },
	{ "ls", NULL, NULL },
	{ "policy", n_pkg_policy_flags, n_pkg_policy_subs },
	{ "upstreams", NULL, NULL },
	{ "bad-versions", NULL, n_pkg_bad_versions_subs },
	{ "trusted-origins", NULL, n_pkg_trusted_origins_subs },
	{ "upstream-keys", NULL, n_pkg_upstream_keys_subs },
	{ "queue", NULL, n_pkg_queue_subs },
	{ "rebuilds", NULL, NULL },
	{ "recipe", NULL, n_pkg_recipe_subs },
	{ "recipes", NULL, NULL },
	{ "repository", NULL, n_pkg_repository_subs },
	{ "source", NULL, n_pkg_source_subs },
	{ "resume", n_pkg_resume_flags, NULL },
	{ "rm", NULL, NULL },
	{ "sync", n_pkg_sync_flags, NULL },
	{ "sync-status", NULL, NULL },
	{ "update-all", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const struct cli_node n_show_subs[] = {
	{ "running-config", NULL, NULL },
	{ NULL, NULL, NULL },
};

static const char *const n_config_flags[] = {
	"--file=",
	"--section=",
	NULL,
};

static const struct cli_node n_config_subs[] = {
	{ "diff", n_config_flags, NULL },
	{ "apply", n_config_flags, NULL },
	{ NULL, NULL, NULL },
};


static const char *const n_ksm_flags[] = {
	"--disable",
	"--enable",
	"--pages-to-scan=",
	"--sleep-millisecs=",
	NULL
};

static const struct cli_node n_ksm_subs[] = {
	{ "set", NULL, NULL },
	{ "show", NULL, NULL },
	{ NULL, NULL, NULL },
};

/* The top-level commands, in dispatcher order. */
static const struct cli_node CLI_TREE[] = {
	{ "health", NULL, NULL },
	{ "help", NULL, NULL },
	{ "pager", NULL, n_pager_subs },
	{ "login", n_login_flags, NULL },
	{ "logout", n_logout_flags, NULL },
	{ "boot", NULL, n_boot_subs },
	{ "shutdown", NULL, NULL },
	{ "reboot", NULL, NULL },
	{ "update", n_update_flags, NULL },
	{ "backup", n_backup_flags, n_backup_subs },
	{ "restore", n_restore_flags, NULL },
	{ "site", NULL, n_site_subs },
	{ "daemon-config", NULL, n_daemon_config_subs },
	{ "management-address", NULL, n_management_address_subs },
	{ "rolling-config", NULL, n_rolling_config_subs },
	{ "pkg-build-config", NULL, n_pkg_build_config_subs },
	{ "tls-throttle", NULL, n_tls_throttle_subs },
	{ "control-plane-reservation", n_control_plane_reservation_flags, n_control_plane_reservation_subs },
	{ "kernel-policy", n_kernel_policy_flags, n_kernel_policy_subs },
	{ "esp", n_esp_flags, n_esp_subs },
	{ "stalls", NULL, NULL },
	{ "events", n_events_flags, n_events_subs },
	{ "assembly", NULL, n_assembly_subs },
	{ "hostauth", NULL, n_hostauth_subs },
	{ "app-password", NULL, n_app_password_subs },
	{ "iso", NULL, n_iso_subs },
	{ "routes", NULL, n_routes_subs },
	{ "storage", NULL, n_storage_subs },
	{ "logs", n_logs_flags, n_logs_subs },
	{ "dhcp", n_dhcp_flags, n_dhcp_subs },
	{ "ksm", n_ksm_flags, n_ksm_subs },
	{ "zswap", n_zswap_flags, n_zswap_subs },
	{ "wireless", n_wireless_flags, n_wireless_subs },
	{ "mcp", NULL, n_mcp_subs },
	{ "swap", NULL, n_swap_subs },
	{ "host-stats", NULL, NULL },
	{ "server-health", NULL, n_server_health_subs },
	{ "factory-reset", n_factory_reset_flags, NULL },
	{ "software", NULL, NULL },
	{ "volume", n_volume_flags, n_volume_subs },
	{ "kmsg", n_kmsg_flags, NULL },
	{ "process", NULL, n_process_subs },
	{ "ping", NULL, NULL },
	{ "resolv", NULL, n_resolv_subs },
	{ "console", n_console_flags, NULL },
	{ "release-key", NULL, n_release_key_subs },
	{ "catalogue-key", NULL, n_release_key_subs },
	{ "signing-keys", NULL, n_signing_keys_subs },
	{ "trust-anchors", NULL, n_trust_anchors_subs },
	{ "sysctl", NULL, n_sysctl_subs },
	{ "kmod", NULL, n_kmod_family_subs },
	{ "modeswitch-policy", NULL, n_modeswitch_policy_subs },
	{ "ntp", NULL, n_ntp_subs },
	{ "syslog", NULL, n_syslog_subs },
	{ "time", NULL, n_time_subs },
	{ "container", NULL, n_container_subs },
	{ "deployment", NULL, n_deployment_subs },
	{ "network", NULL, n_network_subs },
	{ "image", NULL, n_image_subs },
	{ "device", NULL, n_device_subs },
	{ "devicemap", NULL, n_devicemap_subs },
	{ "dns", NULL, n_dns_subs },
	{ "ldap", NULL, n_ldap_subs },
	{ "pki", NULL, n_pki_subs },
	{ "pipeline", n_pipeline_flags, n_pipeline_subs },
	{ "schedule", NULL, n_schedule_subs },
	{ "pkg", NULL, n_pkg_subs },
	{ "show", NULL, n_show_subs },
	{ "config", NULL, n_config_subs },
	{ NULL, NULL, NULL },
};

#endif /* CIX_CLI_CMDTREE_H */

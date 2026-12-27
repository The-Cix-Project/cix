/*
 * Phase 12 part 1 end-to-end test: proves the device-passthrough
 * resource (GET /v1/devices, the "devices" field on POST/GET
 * /v1/containers -- daemon/src/device.c + the container_dev_* wiring
 * in daemon/src/main.c) over real HTTP. The kernel-level enforcement
 * mechanism itself (the BPF_CGROUP_DEVICE program actually denying an
 * ungranted device) is already proven directly against container_
 * create() by test_devices.c; this test proves the REST/registry/CLI
 * wiring around it -- JSON parsing, id resolution, validation, and
 * response shape -- not the kernel mechanism a second time.
 *
 * device_enumerate() walks the real host's /sys/bus/usb and
 * /sys/bus/pci trees, so what's actually discoverable varies by
 * machine -- this test adapts rather than hardcoding a specific piece
 * of hardware: the always-deterministic parts (GET wiring shape,
 * unknown-id rejection) are always asserted; the "grant a real device
 * to a container" scenario only runs if this host actually has at
 * least one assignable device, and is skipped (not failed) otherwise.
 *
 * Also covers Phase 15 (ADR-0048): persistent device name mappings
 * (daemon/src/devicemap.c) -- exact and vendor_model resolution, a
 * container referencing a mapping name instead of a raw id, and the
 * "mapping exists but currently resolves to nothing" case correctly
 * failing rather than silently retrying as a literal raw id. Same
 * hardware-dependent guard as the rest of this file.
 *
 * Also covers ADR-0142's raw disk passthrough under ADR-0344's state:
 * a non-OS, unmounted, role-less disk is listed under GET /v1/devices
 * as "disk:<name>" with state "free"; assigning a role makes it "host"
 * with reason "storage-role" -- still listed, because a disk the host
 * uses is a fact an operator needs -- and a grant of it is then refused
 * with 400; removing the role makes it "free" again.
 */
#include "httpclient.h"
#include "json.h"
#include "rtnetlink.h"
#include "test_image_fixture.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7626
#define PORT_ARG "--port=7626"

static char g_data_dir[PATH_MAX];
static char g_image_root[PATH_MAX];

static int wait_for_daemon(const struct cix_client *c, int max_attempts)
{
	int i;
	struct cix_response r;

	for (i = 0; i < max_attempts; i++) {
		if (cix_client_request(c, "GET", "/v1/health", NULL, &r) == 0) {
			cix_response_free(&r);
			return 0;
		}
		usleep(100000);
	}
	return -1;
}

static const char *json_str_field(const struct json_value *obj, const char *key)
{
	return json_as_string(json_object_get(obj, key));
}

static int str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

/*
 * ADR-0344: one record's state and reason from GET /v1/devices. Returns
 * 1 when the record is listed with exactly that state and reason, 0
 * when it is listed with another (printed, so a failure says what it
 * was), -1 when it is not listed or the request failed.
 */
static int device_state_is(const struct cix_client *c, const char *id, const char *state,
                           const char *reason)
{
	struct cix_response r;
	const struct json_value *devices;
	int answer = -1;
	size_t i;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", "/v1/devices", NULL, &r) != 0 || r.status != 200) {
		cix_response_free(&r);
		return -1;
	}
	devices = json_object_get(r.json, "devices");
	for (i = 0; devices != NULL && devices->type == JSON_ARRAY && i < devices->u.array.count;
	     i++) {
		const struct json_value *d = devices->u.array.items[i];

		if (!str_eq(json_str_field(d, "id"), id))
			continue;
		answer = str_eq(json_str_field(d, "state"), state) &&
		         str_eq(json_str_field(d, "reason"), reason);
		if (!answer)
			fprintf(stderr, "  %s is %s/%s, expected %s/%s\n", id,
			        json_str_field(d, "state") ? json_str_field(d, "state") : "?",
			        json_str_field(d, "reason") ? json_str_field(d, "reason") : "?", state,
			        reason);
		break;
	}
	cix_response_free(&r);
	return answer;
}

static pid_t start_daemon(void)
{
	pid_t pid;
	char *dargv[4];
	static char data_dir_arg[PATH_MAX + 11];

	snprintf(data_dir_arg, sizeof(data_dir_arg), "--data-dir=%s", g_data_dir);
	dargv[0] = "build/cixd";
	dargv[1] = PORT_ARG;
	dargv[2] = data_dir_arg;
	dargv[3] = NULL;

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return -1;
	}
	if (pid == 0) {
		execve("build/cixd", dargv, environ);
		perror("execve build/cixd");
		_exit(127);
	}
	return pid;
}

static int stop_daemon(pid_t pid)
{
	int status;

	kill(pid, SIGTERM);
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

int main(void)
{
	pid_t daemon_pid;
	struct cix_client client;
	int ok = 1;
	struct cix_response r;
	char first_assignable_id[128];
	char first_assignable_vendor[16] = "";
	char first_assignable_product[16] = "";
	/* ADR-0345: what names that device -- exact on a usb:/pci: location,
	 * wwid on a disk that has one, nothing otherwise. */
	char first_assignable_kind[16] = "";
	char first_assignable_selector[256] = "";
	int have_assignable = 0;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/devicestest/v1/rootfs", g_data_dir);
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/devicestest", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	if (test_image_fixture_build(g_image_root, "build/daemon_child", "daemon_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	daemon_pid = start_daemon();
	if (daemon_pid < 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	cix_client_init(&client, "127.0.0.1", TEST_PORT);
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never accepted connections\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		return 1;
	}

	/* ADR-0435: /dev/kvm is one record, listed exactly while the host has
	 * it, and free for anyone. */
	{
		int have_kvm = access("/sys/class/misc/kvm/dev", F_OK) == 0;
		int listed = device_state_is(&client, "misc:kvm", "free", "");

		if (listed != (have_kvm ? 1 : -1)) {
			fprintf(stderr, "FAIL: ADR-0435: misc:kvm %s, and the host %s /dev/kvm\n",
			        listed == 1 ? "is listed free" : listed == 0 ? "is listed otherwise" : "is not listed",
			        have_kvm ? "has" : "has no");
			ok = 0;
		}
	}

	/* 1. GET /v1/devices: well-formed regardless of what hardware this
	 * host actually has -- a "devices" array field must be present,
	 * and every entry (if any) must carry the documented fields. Also
	 * remembers the first assignable id found, if any, for scenario 3. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/devices", NULL, &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET /v1/devices, status=%d\n", r.status);
		ok = 0;
	} else {
		const struct json_value *devices = json_object_get(r.json, "devices");

		if (devices == NULL || devices->type != JSON_ARRAY) {
			fprintf(stderr, "FAIL: GET /v1/devices missing a \"devices\" array\n");
			ok = 0;
		} else {
			size_t i;

			for (i = 0; i < devices->u.array.count; i++) {
				const struct json_value *d = devices->u.array.items[i];
				const char *id = json_str_field(d, "id");
				const char *bus = json_str_field(d, "bus");
				const char *state = json_str_field(d, "state");
				const char *dev_path = json_str_field(d, "dev_path");

				if (id == NULL || bus == NULL || dev_path == NULL ||
				    json_object_get(d, "type") == NULL ||
				    json_object_get(d, "major") == NULL ||
				    json_object_get(d, "minor") == NULL || state == NULL ||
				    json_object_get(d, "reason") == NULL ||
				    json_object_get(d, "parent") == NULL ||
				    json_object_get(d, "held_by") == NULL ||
				    json_object_get(d, "reserved_by") == NULL ||
				    json_str_field(d, "serial") == NULL || json_str_field(d, "wwid") == NULL ||
				    json_str_field(d, "fs_uuid") == NULL ||
				    json_str_field(d, "mac") == NULL ||
				    json_object_get(d, "mac_permanent") == NULL ||
				    json_object_get(d, "mac_permanent")->type != JSON_BOOL) {
					fprintf(stderr, "FAIL: device entry %zu missing a documented field\n",
					        i);
					ok = 0;
					continue;
				}
				/* ADR-0345: the selector facts belong to their own bus. A
				 * MAC on a disk would be a mapping waiting to match the
				 * wrong thing. */
				if ((!str_eq(bus, "net") && json_str_field(d, "mac")[0] != '\0') ||
				    (!str_eq(bus, "disk") && json_str_field(d, "wwid")[0] != '\0') ||
				    (!str_eq(bus, "disk") && json_str_field(d, "fs_uuid")[0] != '\0') ||
				    (!str_eq(bus, "usb") && json_str_field(d, "serial")[0] != '\0')) {
					fprintf(stderr, "FAIL: device %s carries a selector fact of another bus\n",
					        id);
					ok = 0;
				}
				/* A grantable node: free, and a /dev node rather than an
				 * interface, which this file's grants do not exercise. */
				if (!have_assignable && str_eq(state, "free") && dev_path[0] != '\0' &&
				    !str_eq(bus, "misc")) { /* shared by design: nothing to be exclusive about */
					const char *vendor_id = json_str_field(d, "vendor_id");
					const char *product_id = json_str_field(d, "product_id");

					snprintf(first_assignable_id, sizeof(first_assignable_id), "%s", id);
					if (vendor_id != NULL)
						snprintf(first_assignable_vendor, sizeof(first_assignable_vendor),
						         "%s", vendor_id);
					if (product_id != NULL)
						snprintf(first_assignable_product, sizeof(first_assignable_product),
						         "%s", product_id);
					if (str_eq(bus, "usb") || str_eq(bus, "pci")) {
						snprintf(first_assignable_kind, sizeof(first_assignable_kind), "exact");
						snprintf(first_assignable_selector, sizeof(first_assignable_selector),
						         "%s", id);
					} else if (str_eq(bus, "disk") && json_str_field(d, "wwid")[0] != '\0') {
						snprintf(first_assignable_kind, sizeof(first_assignable_kind), "wwid");
						snprintf(first_assignable_selector, sizeof(first_assignable_selector),
						         "%s", json_str_field(d, "wwid"));
					}
					have_assignable = 1;
				}
				/* Phase 14 part 1 (ADR-0028): any "gpu" bus entry must be
				 * an individual member node -- "gpu:<idx>:<node>" -- never
				 * the bare logical "gpu:<idx>" id itself (that id only
				 * ever exists as device_find_group()'s own expansion
				 * target, not a listed discovery entry). This sandbox has
				 * no GPU driver bound to anything (confirmed directly:
				 * /sys/class/drm is empty here), so this branch is not
				 * expected to run -- checked anyway so it's correct
				 * wherever it does. */
				if (str_eq(bus, "gpu")) {
					const char *dev_path = json_str_field(d, "dev_path");
					int colons = 0;
					const char *p;

					for (p = id; *p != '\0'; p++) {
						if (*p == ':')
							colons++;
					}
					/* gpu:kfd is the one that is not a card's (ADR-0344). */
					if (!str_eq(id, "gpu:kfd") &&
					    (colons != 2 || dev_path == NULL ||
					     strncmp(dev_path, "/dev/dri/", 9) != 0)) {
						fprintf(stderr,
						        "FAIL: gpu device entry %zu malformed (id=%s "
						        "dev_path=%s)\n",
						        i, id, dev_path != NULL ? dev_path : "(null)");
						ok = 0;
					}
				}
			}
		}
	}
	cix_response_free(&r);

	/* 2. an unknown device id is always rejected, regardless of what
	 * real hardware this host has -- fully deterministic. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"devbad\",\"image\":\"devicestest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"0\",\"0\"]}],"
	                       "\"devices\":[\"usb:0000:0000:nonexistent\"]}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: unknown device id expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 2b. Phase 14 part 1 (ADR-0028): a bare "gpu:99" logical id, with no such
	 * GPU on this host (no host has a hundred), is a deterministic
	 * exercise of device_find_group()'s own empty-expansion fallback
	 * path (no exact match, no "gpu:99:*" prefix matches either) --
	 * fully provable here regardless of hardware, unlike the positive
	 * "grouped id expands into real grants" path (see ADR-0028's own
	 * Consequences for why that part isn't testable in this sandbox). */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"devgpubad\",\"image\":\"devicestest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"0\",\"0\"]}],"
	                       "\"devices\":[\"gpu:99\"]}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: devices:[\"gpu:99\"] with no such GPU expected 400, got "
		                "%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 3. grant a real, currently-assignable device -- only if this
	 * host has one. The create response and a follow-up GET must both
	 * echo {id, dev_path}; deleting the container must succeed. */
	if (have_assignable) {
		char body[256];

		snprintf(body, sizeof(body),
		         "{\"name\":\"devgood\",\"image\":\"devicestest\","
		         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"30\",\"0\"]}],\"devices\":[\"%s\"]}",
		         first_assignable_id);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers", body, &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST devgood with a real device grant, status=%d\n",
			        r.status);
			ok = 0;
		} else {
			const struct json_value *devices = json_object_get(r.json, "devices");
			int found = 0;
			size_t i;

			if (devices != NULL && devices->type == JSON_ARRAY) {
				for (i = 0; i < devices->u.array.count; i++) {
					if (str_eq(json_str_field(devices->u.array.items[i], "id"),
					           first_assignable_id))
						found = 1;
				}
			}
			if (!found) {
				fprintf(stderr,
				        "FAIL: create response did not echo the granted device id\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/devgood", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: GET devgood, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *devices = json_object_get(r.json, "devices");

			if (devices == NULL || devices->type != JSON_ARRAY || devices->u.array.count != 1) {
				fprintf(stderr, "FAIL: GET devgood devices field wrong shape\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/devgood", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE devgood, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	} else {
		printf("(no assignable device discovered on this host -- scenario 3 skipped)\n");
	}

	/*
	 * 3b. Phase 15 (ADR-0048): persistent device name mappings -- real
	 * proof, only if this host has an assignable device (same guard as
	 * scenario 3 above, same reasoning: this is genuinely
	 * hardware-dependent, not something to fake).
	 */
	if (have_assignable && first_assignable_kind[0] == '\0')
		printf("SKIP: the free device %s has nothing that names it (ADR-0345)\n",
		       first_assignable_id);
	if (have_assignable && first_assignable_kind[0] != '\0') {
		char body[512];

		/* a mapping by what names the device resolves to its real id,
		 * "state": "present" */
		snprintf(body, sizeof(body), "{\"name\":\"mapexact\",\"kind\":\"%s\",\"selector\":\"%s\"}",
		         first_assignable_kind, first_assignable_selector);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/devicemaps", body, &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST /v1/devicemaps (%s), status=%d\n", first_assignable_kind,
			        r.status);
			ok = 0;
		} else if (!str_eq(json_str_field(r.json, "state"), "present")) {
			fprintf(stderr, "FAIL: %s mapping should resolve state=present\n",
			        first_assignable_kind);
			ok = 0;
		}
		cix_response_free(&r);

		/* ADR-0345: exact names a location, so a kernel name is refused
		 * and the refusal says what names that bus instead. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/devicemaps",
		                       "{\"name\":\"mapdisk\",\"kind\":\"exact\",\"selector\":\"disk:sda\"}",
		                       &r) != 0 ||
		    r.status != 400 || r.body == NULL || strstr(r.body, "wwid or fs_uuid") == NULL) {
			fprintf(stderr, "FAIL: exact on disk:sda should be a 400 naming wwid, status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* a container referencing the MAPPING NAME (not the raw id)
		 * resolves to the same real device -- the actual point of this
		 * whole mechanism. */
		snprintf(body, sizeof(body),
		         "{\"name\":\"devmapgood\",\"image\":\"devicestest\","
		         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"0\",\"0\"]}],\"devices\":[\"mapexact\"]}");
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers", body, &r) != 0 || r.status != 201) {
			fprintf(stderr, "FAIL: POST devmapgood via mapping name, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *devices = json_object_get(r.json, "devices");
			int found = 0;
			size_t i;

			if (devices != NULL && devices->type == JSON_ARRAY) {
				for (i = 0; i < devices->u.array.count; i++) {
					if (str_eq(json_str_field(devices->u.array.items[i], "id"),
					           first_assignable_id))
						found = 1;
				}
			}
			if (!found) {
				fprintf(stderr,
				        "FAIL: container created via mapping name did not resolve to "
				        "the real device id\n");
				ok = 0;
			}
		}
		cix_response_free(&r);
		cix_client_request(&client, "DELETE", "/v1/containers/devmapgood", NULL, &r);
		cix_response_free(&r);

		/* vendor_model mapping, if this device's own vendor/product ids
		 * were captured (usb/pci entries always have them; a net/gpu
		 * entry might not) -- resolves to at least the same real id. */
		if (first_assignable_vendor[0] != '\0' && first_assignable_product[0] != '\0') {
			snprintf(body, sizeof(body),
			         "{\"name\":\"mapmodel\",\"kind\":\"vendor_model\",\"selector\":\"%s:%s\"}",
			         first_assignable_vendor, first_assignable_product);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/devicemaps", body, &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: POST /v1/devicemaps (vendor_model), status=%d\n",
				        r.status);
				ok = 0;
			} else {
				const struct json_value *resolved = json_object_get(r.json, "resolved_ids");
				int found = 0;
				size_t i;

				if (resolved != NULL && resolved->type == JSON_ARRAY) {
					for (i = 0; i < resolved->u.array.count; i++) {
						if (str_eq(json_as_string(resolved->u.array.items[i]),
						           first_assignable_id))
							found = 1;
					}
				}
				if (!found) {
					fprintf(stderr,
					        "FAIL: vendor_model mapping did not resolve the real "
					        "device id among resolved_ids\n");
					ok = 0;
				}
			}
			cix_response_free(&r);
			cix_client_request(&client, "DELETE", "/v1/devicemaps/mapmodel", NULL, &r);
			cix_response_free(&r);
		}

		/* GET /v1/devicemaps lists what was created (mapexact still
		 * present at this point -- mapmodel already cleaned up above). */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/devicemaps", NULL, &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: GET /v1/devicemaps, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *maps = json_object_get(r.json, "devicemaps");
			int found = 0;
			size_t i;

			if (maps != NULL && maps->type == JSON_ARRAY) {
				for (i = 0; i < maps->u.array.count; i++) {
					if (str_eq(json_str_field(maps->u.array.items[i], "name"), "mapexact"))
						found = 1;
				}
			}
			if (!found) {
				fprintf(stderr, "FAIL: mapexact missing from GET /v1/devicemaps\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		/* a mapping that exists but currently resolves to nothing is a
		 * real 400 at container-creation time -- NOT silently retried
		 * as a literal raw device id (see main.c's own
		 * devicemap_resolve()-then-device_find_group() fallback logic). */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/devicemaps",
		                       "{\"name\":\"mapabsent\",\"kind\":\"exact\","
		                       "\"selector\":\"usb:ffff:ffff:doesnotexist\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST /v1/devicemaps (deliberately absent), status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"devmapabsent\",\"image\":\"devicestest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"0\",\"0\"]}],"
		                       "\"devices\":[\"mapabsent\"]}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr,
			        "FAIL: container via a mapping that resolves to nothing should be "
			        "400, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* duplicate name -> 409; delete -> 204; delete again -> 404. */
		snprintf(body, sizeof(body), "{\"name\":\"mapexact\",\"kind\":\"%s\",\"selector\":\"%s\"}",
		         first_assignable_kind, first_assignable_selector);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/devicemaps", body, &r) != 0 || r.status != 409) {
			fprintf(stderr, "FAIL: duplicate devicemap name expected 409, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		cix_client_request(&client, "DELETE", "/v1/devicemaps/mapabsent", NULL, &r);
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/devicemaps/mapexact", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE mapexact expected 204, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/devicemaps/mapexact", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr, "FAIL: DELETE mapexact (already gone) expected 404, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
	} else {
		printf("(no assignable device discovered on this host -- scenario 3b skipped)\n");
	}

	/*
	 * 4/5. Phase 12 part 7's "net" bus discovery must never list a
	 * kernel-created software interface (bridges, veths, cix's own
	 * managed networks) -- only real, physically-backed hardware. A
	 * real veth pair (genuinely kernel-backed, not a mock) proves this
	 * at the REST layer, not just device.c's own unit-level
	 * /virtual/net/ exclusion: GET /v1/devices must never report it
	 * under bus:"net", and POST /v1/containers must 400 if asked to
	 * grant it as an interface anyway -- the same validation path a
	 * genuinely unknown name would hit. This dev sandbox has no real,
	 * physically-backed NIC visible in its own root netns at all
	 * (ADR-0022) -- the positive "grant a real interface, see it
	 * work" path is not provable here, unlike the device scenario
	 * above; this is the honest boundary of what's testable without
	 * real hardware, not a gap silently smoothed over.
	 */
	{
		int fd = rtnl_open();
		const char *veth_a = "cix-ddtest-a";
		const char *veth_b = "cix-ddtest-b";

		if (fd < 0) {
			fprintf(stderr, "FAIL: rtnl_open for veth scenario\n");
			ok = 0;
		} else {
			rtnl_link_delete(fd, veth_a); /* leftover from a prior aborted run, if any */
			if (rtnl_veth_create(fd, veth_a, veth_b) != 0) {
				fprintf(stderr, "FAIL: could not create test veth pair\n");
				ok = 0;
			} else {
				char net_id[64];

				snprintf(net_id, sizeof(net_id), "net:%s", veth_b);

				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET", "/v1/devices", NULL, &r) != 0 ||
				    r.status != 200) {
					fprintf(stderr, "FAIL: GET /v1/devices (veth scenario), status=%d\n",
					        r.status);
					ok = 0;
				} else {
					const struct json_value *devices = json_object_get(r.json, "devices");
					size_t i;

					if (devices != NULL && devices->type == JSON_ARRAY) {
						for (i = 0; i < devices->u.array.count; i++) {
							if (str_eq(json_str_field(devices->u.array.items[i], "id"),
							           net_id)) {
								fprintf(stderr,
								        "FAIL: GET /v1/devices listed a virtual "
								        "veth (%s) under bus:net\n",
								        net_id);
								ok = 0;
							}
						}
					}
				}
				cix_response_free(&r);

				{
					char body[300];

					snprintf(body, sizeof(body),
					         "{\"name\":\"devveth\",\"image\":\"devicestest\","
					         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"0\",\"0\"]}],"
					         "\"interfaces\":[\"%s\"]}",
					         veth_b);

					memset(&r, 0, sizeof(r));
					if (cix_client_request(&client, "POST", "/v1/containers", body, &r) !=
					        0 ||
					    r.status != 400) {
						fprintf(stderr,
						        "FAIL: interfaces:[virtual veth] expected 400, got "
						        "%d\n",
						        r.status);
						ok = 0;
					}
					cix_response_free(&r);
				}

				rtnl_link_delete(fd, veth_a);
			}
			rtnl_close(fd);
		}
	}

	/*
	 * 6. ADR-0142 raw disk passthrough, under ADR-0344's state. The disk
	 * is the first one GET /v1/devices itself calls "free" -- whether a
	 * disk is free depends on everything below it (a mounted partition
	 * makes its disk the host's), so asking the list is the only choice
	 * that cannot disagree with it. A host with no free disk skips.
	 */
	{
		char disk_id[96] = "";
		size_t i;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/devices", NULL, &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: GET /v1/devices (disk scenario), status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *devices = json_object_get(r.json, "devices");

			for (i = 0; devices != NULL && devices->type == JSON_ARRAY &&
			            i < devices->u.array.count && disk_id[0] == '\0';
			     i++) {
				const struct json_value *d = devices->u.array.items[i];

				if (str_eq(json_str_field(d, "bus"), "disk") &&
				    str_eq(json_str_field(d, "state"), "free"))
					snprintf(disk_id, sizeof(disk_id), "%s", json_str_field(d, "id"));
			}
		}
		cix_response_free(&r);

		if (disk_id[0] == '\0') {
			printf("(no free disk on this host -- scenario 6 skipped)\n");
		} else {
			const char *disk_name = disk_id + 5; /* "disk:" */
			char role_body[128];
			char role_path[96];
			char grant_body[512];

			/* 6a. a role makes it the host's: still listed, with the reason. */
			snprintf(role_body, sizeof(role_body), "{\"disk_name\":\"%s\",\"role\":\"backup\"}",
			         disk_name);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/storage/roles", role_body, &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: POST /v1/storage/roles %s, status=%d\n", disk_name,
				        r.status);
				ok = 0;
			}
			cix_response_free(&r);
			if (device_state_is(&client, disk_id, "host", "storage-role") != 1) {
				fprintf(stderr, "FAIL: %s is not host/storage-role after a role was assigned\n",
				        disk_id);
				ok = 0;
			}

			/* 6b. and a grant of it is refused with 400 -- the #620 hole.
			 * A 201 would mean a container holds a roled disk, so it is
			 * deleted at once rather than left for the next step. */
			snprintf(grant_body, sizeof(grant_body),
			         "{\"name\":\"diskgrant\",\"image\":\"devicestest\","
			         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
			         "\"cmd\":[\"/bin/daemon_child\",\"30\",\"0\"]}],\"devices\":[\"%s\"]}",
			         disk_id);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers", grant_body, &r) != 0 ||
			    r.status != 400) {
				fprintf(stderr, "FAIL: granting roled %s answered %d, expected 400\n", disk_id,
				        r.status);
				ok = 0;
				if (r.status == 201) {
					struct cix_response dr;

					memset(&dr, 0, sizeof(dr));
					cix_client_request(&client, "DELETE", "/v1/containers/diskgrant", NULL, &dr);
					cix_response_free(&dr);
				}
			}
			cix_response_free(&r);

			/* 6c. removing the role makes it free again. */
			snprintf(role_path, sizeof(role_path), "/v1/storage/roles/%s", disk_name);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "DELETE", role_path, NULL, &r) != 0 ||
			    r.status != 204) {
				fprintf(stderr, "FAIL: DELETE %s, status=%d\n", role_path, r.status);
				ok = 0;
			}
			cix_response_free(&r);
			if (device_state_is(&client, disk_id, "free", "") != 1) {
				fprintf(stderr, "FAIL: %s is not free again after its role was removed\n",
				        disk_id);
				ok = 0;
			}
		}
	}

	if (stop_daemon(daemon_pid) != 0) {
		fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM\n");
		ok = 0;
	}

	test_data_dir_cleanup(g_data_dir);
	printf(ok ? "DAEMON DEVICES RESULT: PASS\n" : "DAEMON DEVICES RESULT: FAIL\n");
	return ok ? 0 : 1;
}

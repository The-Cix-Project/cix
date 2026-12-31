/*
 * ADR-0179 (issue #29): unit test for the subordinate-ID allocator.
 * Links subid.c + its ldap.c dependency directly (no daemon
 * subprocess -- this is pure in-process allocator logic) against a
 * throwaway state file, and asserts the four properties the ADR names:
 * per-key idempotence, distinct non-overlapping ranges, the 100000
 * floor, and persistence across a reload.
 */
#include "subid.h"
#include "ldap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* subid.c calls exactly one ldap.c symbol (the collision check). Stub
 * it so this unit test links against subid.c alone, without dragging
 * in ldap.c's own hostauth/registry dependency chain -- the collision
 * logic itself is exercised via subid_overlaps_uidnumber() below, and
 * the ADR's floor makes the ldap-direction check a belt-and-suspenders
 * guard, verified in test_ldap's own user-create path instead. */
int ldap_user_uidnumber_in_range(long long lo, long long hi)
{
	(void)lo;
	(void)hi;
	return 0;
}

static int ok = 1;

#define CHECK(cond, msg)                                                                          \
	do {                                                                                       \
		if (!(cond)) {                                                                      \
			fprintf(stderr, "FAIL: %s\n", msg);                                        \
			ok = 0;                                                                     \
		}                                                                                  \
	} while (0)

/* The keys a caller still uses: every one, except those from `gone_from`
 * to `gone_to` of the "fill-N" keys. */
static int gone_from = -1, gone_to = -1;

static int in_use(const char *key)
{
	int n;

	return sscanf(key, "fill-%d", &n) != 1 || n < gone_from || n > gone_to;
}

int main(void)
{
	char tmpl[] = "/tmp/cix_subid_test_XXXXXX";
	int fd = mkstemp(tmpl);
	long long a, a2, b, c;

	if (fd < 0) {
		perror("mkstemp");
		return 1;
	}
	close(fd);
	unlink(tmpl); /* subid_init tolerates a missing file (fresh table) */

	CHECK(subid_init(tmpl) == 0, "subid_init on a fresh path");

	/* First allocation lands exactly on the floor. */
	CHECK(subid_lookup_or_assign("op-1000", in_use, &a) == 0, "assign op-1000");
	CHECK(a == SUBID_FLOOR, "first range starts at the 100000 floor");

	/* Idempotent per key. */
	CHECK(subid_lookup_or_assign("op-1000", in_use, &a2) == 0, "re-lookup op-1000");
	CHECK(a2 == a, "same key returns the same base");

	/* A distinct key gets a distinct, non-overlapping range. */
	CHECK(subid_lookup_or_assign("op-2000", in_use, &b) == 0, "assign op-2000");
	CHECK(b == a + SUBID_RANGE_LEN, "second key one full width past the first");
	CHECK(b >= a + SUBID_RANGE_LEN && a + SUBID_RANGE_LEN <= b,
	      "ranges do not overlap");

	/* A third, keyed on a container name (host-auth-off path). */
	CHECK(subid_lookup_or_assign("container:jump", in_use, &c) == 0, "assign by container name");
	CHECK(c == b + SUBID_RANGE_LEN, "third distinct range");

	/* overlaps check reports membership correctly. */
	CHECK(subid_overlaps_uidnumber(a) == 1, "floor base is inside a range");
	CHECK(subid_overlaps_uidnumber(a + SUBID_RANGE_LEN - 1) == 1, "range top is inside");
	CHECK(subid_overlaps_uidnumber(SUBID_FLOOR - 1) == 0, "just below the floor is outside");
	CHECK(subid_overlaps_uidnumber(5001) == 0, "a conventional LDAP uid is outside");

	/* Persistence across a reload: a fresh init of the same file must
	 * return the identical bases, and a new key must continue past
	 * them (not restart at the floor). */
	CHECK(subid_init(tmpl) == 0, "re-init reloads the persisted table");
	{
		long long a_reload, d;

		CHECK(subid_lookup_or_assign("op-1000", in_use, &a_reload) == 0, "re-lookup after reload");
		CHECK(a_reload == a, "persisted base survives a reload");
		CHECK(subid_lookup_or_assign("op-3000", in_use, &d) == 0, "assign a new key after reload");
		CHECK(d == c + SUBID_RANGE_LEN, "new range continues past the reloaded ones");
	}

	/*
	 * A full table (measured on a site host, 2026-12-31: 512 names ever
	 * used, 53 containers, and every new name refused). With every key
	 * in use a new one is refused; a key no longer used gives its range
	 * to the next new one, oldest first, and no key in use is touched.
	 */
	{
		char key[32];
		long long base, f0 = 0, f3 = 0, f4 = 0, n1, n2, again;
		int i;

		for (i = 0; i < SUBID_MAX - 4; i++) {
			snprintf(key, sizeof(key), "fill-%d", i);
			CHECK(subid_lookup_or_assign(key, in_use, &base) == 0, "fill the table");
			if (i == 0)
				f0 = base;
			if (i == 3)
				f3 = base;
			if (i == 4)
				f4 = base;
		}
		CHECK(subid_lookup_or_assign("new-1", in_use, &n1) != 0,
		      "a full table with every key in use refuses a new key");
		gone_from = 3;
		gone_to = 4;
		CHECK(subid_lookup_or_assign("new-1", in_use, &n1) == 0 && n1 == f3,
		      "a new key takes the oldest unused range");
		CHECK(subid_lookup_or_assign("new-2", in_use, &n2) == 0 && n2 == f4,
		      "the next new key takes the next unused range");
		CHECK(subid_lookup_or_assign("new-3", in_use, &base) != 0,
		      "and with none left it is refused again");
		CHECK(subid_init(tmpl) == 0, "reload the full table");
		CHECK(subid_lookup_or_assign("new-1", in_use, &again) == 0 && again == n1,
		      "a range that changed hands survives a reload");
		CHECK(subid_lookup_or_assign("fill-0", in_use, &again) == 0 && again == f0,
		      "a key in use keeps its range");
		CHECK(subid_lookup_or_assign("op-1000", in_use, &again) == 0 && again == a,
		      "the first key keeps its range");
	}

	unlink(tmpl);
	printf("SUBID RESULT: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

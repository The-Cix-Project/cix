/*
 * test_scrub -- the btrfs scrub's decisions and state (ADR-0424), with
 * no daemon and no block device.
 *
 * Proved here: which mode a request gets (an adopted volume's filesystem
 * is never repaired), what a scrub call's end means given what cixd
 * asked for (a pause cixd sent reads paused; any other cancel reads
 * cancelled; a device that left reads interrupted), that a call's part
 * folds into the totals and moves the start forward, that the state file
 * round-trips, and what the storage record shows while a scrub runs.
 *
 * In SELFTESTS: it reads nothing and runs nothing.
 */
#include "scrub.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		g_failures++;
	}
}

static void test_mode(void)
{
	check(scrub_mode_verdict(0, 0, 0) == SCRUB_MODE_REPAIR, "a plain request repairs");
	check(scrub_mode_verdict(1, 1, 0) == SCRUB_MODE_READONLY, "readonly true is read-only");
	check(scrub_mode_verdict(1, 0, 0) == SCRUB_MODE_REPAIR, "readonly false repairs");
	check(scrub_mode_verdict(0, 0, 1) == SCRUB_MODE_READONLY,
	      "an adopted volume's filesystem defaults to read-only");
	check(scrub_mode_verdict(1, 1, 1) == SCRUB_MODE_READONLY,
	      "an adopted volume's filesystem, read-only asked, is read-only");
	check(scrub_mode_verdict(1, 0, 1) == SCRUB_MODE_REFUSE,
	      "a repair of an adopted volume's filesystem is refused");
}

static void test_end_state(void)
{
	check(scrub_end_state(SCRUB_STATE_RUNNING, 0, 0, 1) == SCRUB_STATE_FINISHED, "0 is finished");
	check(scrub_end_state(SCRUB_STATE_PAUSING, 0, 0, 1) == SCRUB_STATE_FINISHED,
	      "a call that finished before its pause landed is finished");
	check(scrub_end_state(SCRUB_STATE_PAUSING, -1, ECANCELED, 1) == SCRUB_STATE_PAUSED,
	      "a pause cixd sent is paused");
	check(scrub_end_state(SCRUB_STATE_CANCELLING, -1, ECANCELED, 1) == SCRUB_STATE_CANCELLED,
	      "an operator's cancel is cancelled");
	check(scrub_end_state(SCRUB_STATE_RUNNING, -1, ECANCELED, 1) == SCRUB_STATE_CANCELLED,
	      "a cancel cixd did not send is cancelled, never paused");
	check(scrub_end_state(SCRUB_STATE_RUNNING, -1, EIO, 0) == SCRUB_STATE_INTERRUPTED,
	      "an error with the device gone is interrupted");
	check(scrub_end_state(SCRUB_STATE_RUNNING, -1, EIO, 1) == SCRUB_STATE_FAILED,
	      "an error with the device present is failed");
}

static void test_states(void)
{
	enum scrub_state s;
	int i;

	for (i = SCRUB_STATE_RUNNING; i <= SCRUB_STATE_FAILED; i++) {
		check(scrub_state_parse(scrub_state_name((enum scrub_state)i), &s) == 0 && (int)s == i,
		      "every state name parses back to its state");
	}
	check(scrub_state_parse("bogus", &s) != 0, "an unknown state name is refused");
	check(scrub_state_in_call(SCRUB_STATE_RUNNING) && scrub_state_in_call(SCRUB_STATE_PAUSING) &&
	          scrub_state_in_call(SCRUB_STATE_CANCELLING),
	      "running, pausing and cancelling are in a call");
	check(!scrub_state_in_call(SCRUB_STATE_PAUSED) && !scrub_state_in_call(SCRUB_STATE_FINISHED),
	      "paused and finished are not in a call");
}

static void test_fold(void)
{
	struct scrub_entry *e;

	scrub_reset();
	e = scrub_claim("uuid-a", 1);
	check(e != NULL, "an entry is claimed");
	if (e == NULL)
		return;
	check(scrub_claim("uuid-a", 1) == e, "the same filesystem and device claim the same entry");
	check(scrub_claim("", 1) == NULL && scrub_claim("uuid-a", 0) == NULL,
	      "no UUID or no device id claims nothing");
	e->start_position = 100;
	e->live_position = 500;
	e->done.csum_errors = 2;
	e->done.data_bytes = 1000;
	e->live.csum_errors = 3;
	e->live.data_bytes = 400;
	scrub_fold_live(e);
	check(e->start_position == 500 && e->live_position == 500,
	      "a fold moves the start to the call's position");
	check(e->done.csum_errors == 5 && e->done.data_bytes == 1400,
	      "a fold adds the call's counts to the totals");
	check(e->live.csum_errors == 0 && e->live.data_bytes == 0, "a fold clears the call's counts");
	e->live_position = 50; /* behind the start: never moves it back */
	scrub_fold_live(e);
	check(e->start_position == 500, "a fold never moves the start back");
}

static void test_round_trip(void)
{
	struct scrub_entry *e;
	char *text;
	size_t len = 0;

	scrub_reset();
	e = scrub_claim("uuid-b", 2);
	if (e == NULL) {
		check(0, "an entry is claimed for the round trip");
		return;
	}
	snprintf(e->device, sizeof(e->device), "sda");
	e->state = SCRUB_STATE_PAUSED;
	e->readonly = 1;
	e->started_at = 1797000000;
	e->start_position = 4096;
	e->live_position = 4096;
	e->done.uncorrectable_errors = 7;
	snprintf(e->reason, sizeof(e->reason), "a \"quoted\" reason");
	e->worker_live = 1;
	text = scrub_state_json(&len);
	check(text != NULL && len > 0, "the state serialises");
	if (text == NULL)
		return;
	scrub_reset();
	check(scrub_state_load(text, len) == 0, "the state loads");
	free(text);
	e = scrub_find("uuid-b", 2);
	check(e != NULL, "the entry comes back by filesystem and device");
	if (e == NULL)
		return;
	check(strcmp(e->device, "sda") == 0 && e->state == SCRUB_STATE_PAUSED && e->readonly &&
	          e->started_at == 1797000000 && e->start_position == 4096 &&
	          e->done.uncorrectable_errors == 7 && strcmp(e->reason, "a \"quoted\" reason") == 0,
	      "every persisted field comes back");
	check(!e->worker_live, "a worker is never persisted as live");
	check(scrub_state_load("{", 1) != 0, "a broken state file is refused");
}

static void test_record(void)
{
	struct discovered_disk d;
	struct scrub_entry *e;
	struct json_writer w;
	struct json_value *v;

	memset(&d, 0, sizeof(d));
	snprintf(d.fs_uuid, sizeof(d.fs_uuid), "uuid-c");
	d.btrfs_devid = 1;
	scrub_reset();
	jw_init(&w);
	scrub_write_json(&w, &d);
	check(w.len == 4 && memcmp(w.buf, "null", 4) == 0, "a device never scrubbed writes null");
	jw_free(&w);

	e = scrub_claim("uuid-c", 1);
	if (e == NULL) {
		check(0, "an entry is claimed for the record");
		return;
	}
	e->state = SCRUB_STATE_RUNNING;
	e->worker_live = 1;
	e->start_position = 1000;
	e->live_position = 1000;
	e->done.csum_errors = 1;
	e->call_started_at = 1797000000;
	d.probed_at = 1797000030; /* probed after the call began */
	d.scrub_live = 1;
	d.scrub_position = 3000;
	d.scrub_counts.csum_errors = 2;
	jw_init(&w);
	scrub_write_json(&w, &d);
	v = json_parse(w.buf, w.len);
	check(v != NULL && v->type == JSON_OBJECT, "a running scrub writes an object");
	if (v != NULL) {
		check(json_as_number(json_object_get(v, "position_bytes")) == 3000,
		      "a running scrub shows the snapshot's position");
		check(json_as_number(json_object_get(v, "csum_errors")) == 3,
		      "a running scrub's counts are its totals plus the running call's");
		check(json_object_get(v, "finished_at") != NULL &&
		          json_object_get(v, "finished_at")->type == JSON_NULL,
		      "a running scrub has no finished_at");
		json_free(v);
	}
	jw_free(&w);

	/* A resumed call starts where the last ended, so a snapshot taken
	 * before it began can pass a position check; it must not count. */
	d.probed_at = 1797000000;
	check(!scrub_snapshot_is_current(e, &d), "a snapshot no newer than the call is not its");
	jw_init(&w);
	scrub_write_json(&w, &d);
	v = json_parse(w.buf, w.len);
	if (v != NULL) {
		check(json_as_number(json_object_get(v, "csum_errors")) == 1 &&
		          json_as_number(json_object_get(v, "position_bytes")) == 1000,
		      "a stale snapshot adds nothing to a running scrub");
		json_free(v);
	}
	jw_free(&w);
}

int main(void)
{
	test_mode();
	test_end_state();
	test_states();
	test_fold();
	test_round_trip();
	test_record();
	if (g_failures != 0) {
		fprintf(stderr, "test_scrub: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_scrub: PASS\n");
	return 0;
}

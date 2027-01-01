#ifndef CIX_PRESSURE_JSON_H
#define CIX_PRESSURE_JSON_H

#include "container.h"
#include "json.h"

/* Host and container CPU, memory and I/O stats share this wire format. */
static inline void write_pressure_line(struct json_writer *w, const char *key,
                                       double avg10, double avg60, double avg300, long long total)
{
	jw_key(w, key);
	jw_obj_open(w);
	jw_key(w, "avg10");
	jw_num(w, avg10);
	jw_key(w, "avg60");
	jw_num(w, avg60);
	jw_key(w, "avg300");
	jw_num(w, avg300);
	jw_key(w, "total_usec");
	jw_int(w, total);
	jw_obj_close(w);
}

static inline void write_pressure_field(struct json_writer *w, const struct cgroup_pressure *p)
{
	if (!p->known)
		return;
	jw_key(w, "pressure");
	jw_obj_open(w);
	write_pressure_line(w, "some", p->some_avg10, p->some_avg60, p->some_avg300, p->some_total);
	if (p->full_known)
		write_pressure_line(w, "full", p->full_avg10, p->full_avg60, p->full_avg300, p->full_total);
	jw_obj_close(w);
}

#endif

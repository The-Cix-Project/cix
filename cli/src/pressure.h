#ifndef CIX_CLI_PRESSURE_H
#define CIX_CLI_PRESSURE_H

#include "json.h"
#include <stdio.h>

/* The stats API omits unavailable PSI readings. A measured zero still
 * gets the same precision as any other sample. */
static inline void fprint_pressure_line(FILE *stream, const char *label, const struct json_value *pressure)
{
	const struct json_value *some = json_object_get(pressure, "some");
	const struct json_value *full = json_object_get(pressure, "full");

	fprintf(stream, "%s.pressure", label);
	if (!some) {
		fprintf(stream, " not measured\n");
		return;
	}
	fprintf(stream, " some.avg10=%.2f some.avg60=%.2f some.avg300=%.2f",
	        json_as_number(json_object_get(some, "avg10")),
	        json_as_number(json_object_get(some, "avg60")),
	        json_as_number(json_object_get(some, "avg300")));
	if (full)
		fprintf(stream, " full.avg10=%.2f full.avg60=%.2f full.avg300=%.2f",
		        json_as_number(json_object_get(full, "avg10")),
		        json_as_number(json_object_get(full, "avg60")),
		        json_as_number(json_object_get(full, "avg300")));
	fputc('\n', stream);
}

#endif

/*
 * ADR-0422 stage 2: the command families cixctl runs from the generated
 * rows (build/generated/cli_ops.h) instead of by hand.
 *
 * A family moves whole, by its first word: its commands, flags, usage
 * and completion are then the contract's, through one executor
 * (cli/src/opexec.h). This list is the one predicate dispatch, help and
 * completion all ask, and test_clitree holds it against the hand tree:
 * a family is in exactly one of the two. It shrinks to nothing as the
 * families move, and then it goes (decision 9).
 */
#ifndef CIX_CLI_GENFAMILIES_H
#define CIX_CLI_GENFAMILIES_H

#include <string.h>

static const char *const CLI_GENERATED_FAMILIES[] = {
	"control-plane-reservation",
	"daemon-config",
	"kernel-policy",
	"ksm",
	"management-address",
	"mcp",
	"modeswitch",
	"ntp",
	"pkg-build-config",
	"process",
	"resolv",
	"rolling-config",
	"syslog",
	"time",
	"tls-throttle",
	"wireless",
	"zswap",
	NULL
};

static int cli_family_is_generated(const char *word)
{
	int i;

	for (i = 0; word != NULL && CLI_GENERATED_FAMILIES[i] != NULL; i++)
		if (strcmp(CLI_GENERATED_FAMILIES[i], word) == 0)
			return 1;
	return 0;
}

#endif /* CIX_CLI_GENFAMILIES_H */

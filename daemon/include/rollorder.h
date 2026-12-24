#ifndef ROLLORDER_H
#define ROLLORDER_H

#include <string.h>

/*
 * ADR-0433: whether member a of a roll group takes an image roll before
 * member b. Every group has an order, so one is always the canary:
 *
 * - a member that declares roll_order comes before one that does not;
 * - of two that declare it, the lower value first;
 * - otherwise by name.
 *
 * An order of -1 is one not declared. Two members have different names, so
 * exactly one of the two comes first.
 */
static inline int rollorder_before(int order_a, const char *name_a, int order_b,
                                   const char *name_b)
{
	if ((order_a < 0) != (order_b < 0))
		return order_a >= 0;
	if (order_a != order_b)
		return order_a < order_b;
	return strcmp(name_a, name_b) < 0;
}

#endif /* ROLLORDER_H */

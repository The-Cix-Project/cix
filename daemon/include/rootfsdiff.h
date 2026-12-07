#ifndef CIX_ROOTFSDIFF_H
#define CIX_ROOTFSDIFF_H

#include "json.h"

#include <stddef.h>

/*
 * ADR-0421: what a container has written outside its volumes -- every
 * path where its rootfs differs from the image version it was seeded
 * from.
 *
 * It walks two whole trees, unbounded, so it runs only in a helper child
 * (rootfs_changes_work() in main.c); test_blocking_waits counts its call
 * sites.
 *
 * `staged` is the sorted list of paths cixd wrote into the rootfs at the
 * container's last create (absolute inside the container); a path in it
 * is reported with staged: true. NULL with nstaged 0 is fine.
 *
 * Writes the entries of the `changes` array -- the caller opens and
 * closes it -- in tree order, each directory's entries sorted by name.
 * Returns how many it wrote, or -1 when either root cannot be read.
 */
long rootfsdiff_write_json(struct json_writer *w, const char *rootfs, const char *image_rootfs,
                           const char *const *staged, size_t nstaged);

#endif

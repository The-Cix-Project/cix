#ifndef CIX_FSFLAGS_H
#define CIX_FSFLAGS_H

/*
 * btrfs's no-copy-on-write inode flag, set in one place (ADR-0405).
 * The host swap file and a volume created with "nocow": true both
 * need it, so there is one implementation of btrfs's rules for it.
 */
enum fsflags_nocow {
	/* The flag is on the inode, read back after setting it. */
	FSFLAGS_NOCOW_SET = 0,
	/* The filesystem has no such flag (ext4, tmpfs): nothing to set. */
	FSFLAGS_NOCOW_UNSUPPORTED,
	/* An inherited compression flag could not be cleared first. */
	FSFLAGS_NOCOW_COMPRESSION,
	/* Setting it failed, or it did not take (the inode had data). */
	FSFLAGS_NOCOW_FAILED,
};

/*
 * Sets FS_NOCOW_FL on fd, an open, EMPTY file or directory (a file
 * created in a directory carrying it inherits it). errno is set on
 * every answer but SET, to the call that decided it, or 0 when the
 * flag was accepted and is not on the inode afterwards.
 */
enum fsflags_nocow fsflags_set_nocow(int fd);

#endif

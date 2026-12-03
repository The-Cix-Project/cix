#include "fsflags.h"

#include <errno.h>
#include <sys/ioctl.h>

#include "linux_compat.h"

/*
 * btrfs's rules for FS_NOCOW_FL, read from `btrfs_ioctl_setflags()`
 * (fs/btrfs/ioctl.c) when the host swap file needed it (#472), and
 * kept here since a volume needs it too (ADR-0405):
 *
 *   The inode must be EMPTY. FS_NOCOW_FL sets NODATACOW *and*
 *   NODATASUM, but only when `i_size == 0`; on a file with extents it
 *   is silently ignored. So the flag is read back rather than trusted.
 *   A file created in a directory carrying it inherits it.
 *
 *   A compression flag blocks it. Setting NOCOW is refused with EINVAL
 *   when the inode already carries FS_COMPR_FL or FS_NOCOMP_FL (which
 *   it can inherit from its directory), and clearing them in the same
 *   call does not help -- the check is against the OLD flags. So they
 *   are cleared first, in their own call.
 *
 * A filesystem with no such flag answers the GETFLAGS with an error
 * (tmpfs before it grew flags) or refuses the SETFLAGS with EOPNOTSUPP
 * or ENOTTY (ext4 has no NOCOW): UNSUPPORTED, which a caller decides
 * about. Every other refusal is FAILED.
 */
enum fsflags_nocow fsflags_set_nocow(int fd)
{
	long flags = 0;

	if (ioctl(fd, CIX_FS_IOC_GETFLAGS, &flags) != 0)
		return FSFLAGS_NOCOW_UNSUPPORTED;
	if ((flags & CIX_FS_NOCOW_FL) != 0)
		return FSFLAGS_NOCOW_SET;
	if ((flags & (CIX_FS_COMPR_FL | CIX_FS_NOCOMP_FL)) != 0) {
		long cleared = flags & ~(CIX_FS_COMPR_FL | CIX_FS_NOCOMP_FL);

		if (ioctl(fd, CIX_FS_IOC_SETFLAGS, &cleared) != 0)
			return FSFLAGS_NOCOW_COMPRESSION;
		flags = cleared;
	}
	flags |= CIX_FS_NOCOW_FL;
	if (ioctl(fd, CIX_FS_IOC_SETFLAGS, &flags) != 0) {
		if (errno == EOPNOTSUPP || errno == ENOTTY)
			return FSFLAGS_NOCOW_UNSUPPORTED;
		return FSFLAGS_NOCOW_FAILED;
	}
	flags = 0;
	if (ioctl(fd, CIX_FS_IOC_GETFLAGS, &flags) != 0)
		return FSFLAGS_NOCOW_FAILED;
	if ((flags & CIX_FS_NOCOW_FL) == 0) {
		errno = 0;
		return FSFLAGS_NOCOW_FAILED;
	}
	return FSFLAGS_NOCOW_SET;
}

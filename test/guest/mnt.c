/* mount(8) and pivot_root(8) for the guest: no package in it ships them. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>
int main(int c, char **v)
{
	/* mnt SOURCE TARGET TYPE [DATA]; TYPE "bind" binds. */
	if (c == 3 && strcmp(v[2], "pivot") == 0) {
		if (chdir(v[1]) != 0 || syscall(SYS_pivot_root, ".", ".") != 0 ||
			umount2(".", MNT_DETACH) != 0) {
			perror("pivot");
			return 1;
		}
		return 0;
	}
	if (c < 4)
		return 2;
	if (mount(v[1], v[2], strcmp(v[3], "bind") == 0 ? NULL : v[3],
			  strcmp(v[3], "bind") == 0 ? MS_BIND : 0, c > 4 ? v[4] : NULL) != 0) {
		perror(v[2]);
		return 1;
	}
	return 0;
}

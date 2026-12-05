#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/vfs.h>
#include <unistd.h>

/* Verify the dynamic DRM device through the same /sys/dev/char alias,
 * uevent existence and descriptor filesystem-type check as sd-device. */
int main(int argc, char **argv)
{
    const char *path = argc == 2 ? argv[1] : "/sys/dev/char/226:0";
    struct statfs by_fd, by_path;
    int fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        perror("sysfs device O_PATH");
        return 1;
    }
    if (faccessat(fd, "uevent", F_OK, 0) < 0) {
        perror("sysfs device relative faccessat");
        return 1;
    }
    if (fstatfs(fd, &by_fd) < 0) {
        perror("sysfs device fstatfs");
        return 1;
    }
    if (statfs(path, &by_path) < 0) {
        perror("sysfs device statfs");
        return 1;
    }
    close(fd);
    if ((unsigned long)by_fd.f_type != 0x62656572UL ||
        by_path.f_type != by_fd.f_type || by_fd.f_bsize <= 0 ||
        by_path.f_bsize != by_fd.f_bsize || by_fd.f_namelen != 255 ||
        memcmp(&by_fd.f_fsid, &by_path.f_fsid, sizeof(by_fd.f_fsid))) {
        fprintf(stderr, "sysfs identity mismatch: fstatfs=0x%lx statfs=0x%lx\n",
                (unsigned long)by_fd.f_type, (unsigned long)by_path.f_type);
        return 1;
    }
    puts("ALPINE_SYSFS_PINNED_DRM_DEVICE_ABI_PASS");
    return 0;
}

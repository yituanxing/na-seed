/*
 * Fail-closed cgroup v2 core ABI probe. Run as root in an isolated guest.
 * The original systemd image must still be booted separately for acceptance.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CGROOT "/sys/fs/cgroup"
#define CGROUP2_MAGIC 0x63677270UL
static char group_path[PATH_MAX];
static bool owned_mount, owned_group;
static pid_t worker = -1, owner;

static void cleanup(void)
{
    if (getpid() != owner) return;
    if (worker > 0) {
        kill(worker, SIGKILL);
        while (waitpid(worker, NULL, 0) < 0 && errno == EINTR) {}
    }
    if (owned_group && rmdir(group_path) < 0)
        perror("cleanup cgroup");
    if (owned_mount && umount(CGROOT) < 0)
        perror("cleanup cgroup2 mount");
}

static void fail(const char *step)
{
    fprintf(stderr, "NASEED_CGROUP2_CORE_FAIL step=%s errno=%d (%s)\n",
            step, errno, strerror(errno));
    exit(2);
}

static void require(bool ok, const char *step)
{
    if (!ok) {
        errno = EPROTO;
        fail(step);
    }
}

static void make_path(char *out, size_t size, const char *base, const char *name)
{
    int n = snprintf(out, size, "%s/%s", base, name);
    require(n >= 0 && (size_t)n < size, "path-too-long");
}

static void read_text(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) fail(path);
    size_t used = 0;
    for (;;) {
        if (used >= size - 1) {
            errno = EOVERFLOW;
            fail(path);
        }
        ssize_t n = read(fd, buf + used, size - 1 - used);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            fail(path);
        }
        used += (size_t)n;
    }
    buf[used] = '\0';
    if (close(fd) < 0) fail("close-read");
}

static bool has_line(char *text, const char *expected)
{
    size_t n = strlen(expected);
    for (char *p = text; *p;) {
        char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, expected, n)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

static void membership(pid_t pid, const char *relative)
{
    char path[128], expected[PATH_MAX], buf[PATH_MAX];
    int n = snprintf(path, sizeof(path), "/proc/%ld/cgroup", (long)pid);
    require(n >= 0 && (size_t)n < sizeof(path), "proc-path");
    n = snprintf(expected, sizeof(expected), "0::%s", relative);
    require(n >= 0 && (size_t)n < sizeof(expected), "membership-line");
    read_text(path, buf, sizeof(buf));
    require(has_line(buf, expected), "proc-cgroup-membership");
}

static void sync_byte(int fd, bool send)
{
    char c = 'x';
    ssize_t n = send ? write(fd, &c, 1) : read(fd, &c, 1);
    if (n != 1) {
        if (n == 0) errno = EPIPE;
        fail(send ? "pipe-write" : "pipe-read");
    }
}

int main(void)
{
    struct statfs fs;
    char leaf[128], relative[160], node[PATH_MAX], buf[PATH_MAX], pid[64];
    int proceed[2], ready[2], status;
    pid_t self = getpid();
    owner = self;
    require(geteuid() == 0, "root-required-in-disposable-guest");
    if (atexit(cleanup) != 0) fail("register-cleanup");
    /* A missing target is an actual sysfs compatibility failure, not an excuse
       to mkdir a fake directory or treat the root directory as cgroupfs. */
    if (statfs(CGROOT, &fs) < 0) fail("sysfs-cgroup-mountpoint");
    if ((unsigned long)fs.f_type != CGROUP2_MAGIC) {
        if (mount("cgroup2", CGROOT, "cgroup2", MS_NOSUID|MS_NOEXEC|MS_NODEV, NULL) < 0)
            fail("legacy-cgroup2-mount");
        owned_mount = true;
        if (statfs(CGROOT, &fs) < 0) fail("mounted-cgroup2-statfs");
    }
    require((unsigned long)fs.f_type == CGROUP2_MAGIC, "cgroup2-statfs-magic");
    make_path(node, sizeof(node), CGROOT, "cgroup.controllers");
    read_text(node, buf, sizeof(buf)); /* empty is valid: no fake controllers */
    snprintf(leaf, sizeof(leaf), "naseed-cgprobe-%ld", (long)self);
    snprintf(relative, sizeof(relative), "/%s", leaf);
    make_path(group_path, sizeof(group_path), CGROOT, leaf);
    if (mkdir(group_path, 0755) < 0) fail("create-real-child-cgroup");
    owned_group = true;
    if (pipe(proceed) || pipe(ready)) fail("create-sync-pipes");
    worker = fork();
    if (worker < 0) fail("fork-before-cgroup-move");
    if (worker == 0) {
        close(proceed[1]);
        close(ready[0]);
        sync_byte(proceed[0], false);
        membership(getpid(), relative);
        pid_t child = fork();
        if (child < 0) _exit(20);
        if (child == 0) {
            membership(getpid(), relative);
            _exit(0);
        }
        int child_status;
        if (waitpid(child, &child_status, 0) != child ||
            !WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0)
            _exit(21);
        sync_byte(ready[1], true);
        sync_byte(proceed[0], false);
        _exit(0);
    }
    close(proceed[0]);
    close(ready[1]);
    make_path(node, sizeof(node), group_path, "cgroup.procs");
    snprintf(pid, sizeof(pid), "%ld", (long)worker);
    int fd = open(node, O_WRONLY | O_CLOEXEC);
    if (fd < 0) fail("open-writable-cgroup-procs");
    if (write(fd, pid, strlen(pid)) != (ssize_t)strlen(pid)) fail("move-live-process");
    if (close(fd) < 0) fail("close-cgroup-procs");
    read_text(node, buf, sizeof(buf));
    require(has_line(buf, pid), "cgroup-procs-enumerates-moved-process");
    sync_byte(proceed[1], true);
    sync_byte(ready[0], false);
    make_path(node, sizeof(node), group_path, "cgroup.events");
    read_text(node, buf, sizeof(buf));
    require(has_line(buf, "populated 1"), "live-cgroup-populated");
    errno = 0;
    require(rmdir(group_path) == -1 && errno == EBUSY,
            "live-cgroup-cannot-be-deleted");
    sync_byte(proceed[1], true);
    if (waitpid(worker, &status, 0) != worker) fail("wait-moved-process");
    worker = -1;
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork-inheritance-child");
    read_text(node, buf, sizeof(buf));
    require(has_line(buf, "populated 0"), "dead-cgroup-unpopulated");
    if (rmdir(group_path) < 0) fail("remove-empty-cgroup");
    owned_group = false;
    if (owned_mount) {
        if (umount(CGROOT) < 0) fail("legacy-cgroup2-unmount");
        owned_mount = false;
    }
    puts("NASEED_CGROUP2_CORE_ABI_PASS");
    return 0;
}

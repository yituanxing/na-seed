/* An isolated Linux mount namespace contract for service generators.
 * Run with a dedicated, writable scratch directory inside the test guest.
 * Usage: mount-namespace-generator-contract /path/to/test-scratch
 * Exit 77 means the caller lacks the privilege to run the contract. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static char base[PATH_MAX], tmp[PATH_MAX], src[PATH_MAX], bind[PATH_MAX];
static char child_file[PATH_MAX], src_file[PATH_MAX], bind_file[PATH_MAX];

static int subpath(char out[PATH_MAX], const char *dir, const char *name)
{
    int n = snprintf(out, PATH_MAX, "%s/%s", dir, name);
    return n > 0 && n < PATH_MAX ? 0 : -1;
}

static int touch(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    return close(fd);
}

static int open_then_close(const char *path, int flags)
{
    int fd = open(path, flags | O_CLOEXEC);
    return fd < 0 ? -1 : close(fd);
}

static int absent(const char *path)
{
    struct stat st;
    return lstat(path, &st) < 0 && errno == ENOENT;
}

static ssize_t xread(int fd, char *c)
{
    ssize_t n;
    do {
        n = read(fd, c, 1);
    } while (n < 0 && errno == EINTR);
    return n;
}

static ssize_t xwrite(int fd, char c)
{
    ssize_t n;
    do {
        n = write(fd, &c, 1);
    } while (n < 0 && errno == EINTR);
    return n;
}

static int wait_exit(pid_t pid)
{
    int status;
    pid_t reaped;
    do {
        reaped = waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    return reaped == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int child(int ready, int finish)
{
    int result = 1, tmp_live = 0, bind_live = 0;
    char c;

    /* This child has already received a NEWNS. Alter only its propagation
     * topology before adding any mount; no writes or mount events can then
     * propagate back up to the original namespace. Match systemd's policy. */
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) < 0) {
        perror("child: isolate recursive mount propagation");
        return 1;
    }
    if (mount("tmpfs", tmp, "tmpfs", MS_NODEV | MS_NOSUID, "mode=0700") < 0) {
        perror("child: mount test tmpfs");
        return 1;
    }
    tmp_live = 1;
    if (touch(child_file) < 0) {
        perror("child: create private file");
        goto done;
    }
    if (mount(src, bind, NULL, MS_BIND, NULL) < 0) {
        perror("child: bind test directories");
        goto done;
    }
    bind_live = 1;
    if (mount(NULL, bind, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) < 0) {
        perror("child: make only the test bind read-only");
        goto done;
    }
    if (open_then_close(bind_file, O_RDONLY) < 0) {
        perror("child: bind read access");
        goto done;
    }
    if (open_then_close(bind_file, O_WRONLY) == 0 || errno != EROFS) {
        fputs("FAIL: read-only bind did not reject writes with EROFS\n", stderr);
        goto done;
    }
    if (open_then_close(src_file, O_WRONLY) < 0) {
        perror("child: bind remount unexpectedly changed source");
        goto done;
    }
    pid_t grandchild = fork();
    if (grandchild < 0) {
        perror("child: nested fork");
        goto done;
    }
    if (!grandchild)
        _exit(open_then_close(child_file, O_RDONLY) == 0 &&
              open_then_close(bind_file, O_RDONLY) == 0 ? 0 : 1);
    if (wait_exit(grandchild) != 0) {
        fputs("FAIL: normal fork did not inherit the private mount view\n", stderr);
        goto done;
    }
    if (xwrite(ready, 'R') != 1 || xread(finish, &c) != 1 || c != 'D') {
        fputs("FAIL: parent did not verify concurrent isolation\n", stderr);
        goto done;
    }
    result = 0;
done:
    if (bind_live && umount2(bind, 0) < 0) {
        perror("child: unmount read-only bind");
        result = 1;
    }
    if (tmp_live && umount2(tmp, 0) < 0) {
        perror("child: unmount tmpfs");
        result = 1;
    }
    return result;
}

int main(int argc, char **argv)
{
    int rc = 1, p2c[2], c2p[2];
    char parent[PATH_MAX], c;
    pid_t pid;

    if (argc != 2 || !realpath(argv[1], parent) ||
        !strcmp(parent, "/") || !strcmp(parent, "/tmp") ||
        subpath(base, parent, "naseed-mount-contract.XXXXXX") < 0) {
        fputs("Specify a dedicated, writable test-guest scratch directory.\n", stderr);
        return 2;
    }
    if (!mkdtemp(base)) {
        perror("create dedicated fixture");
        return 1;
    }
    if (subpath(tmp, base, "tmp") || subpath(src, base, "src") ||
        subpath(bind, base, "bind") || subpath(child_file, tmp, "child-only") ||
        subpath(src_file, src, "payload") || subpath(bind_file, bind, "payload") ||
        mkdir(tmp, 0700) || mkdir(src, 0700) || mkdir(bind, 0700) ||
        touch(src_file)) {
        perror("build test fixture");
        goto done;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || pipe(p2c) || pipe(c2p)) {
        perror("create test pipes");
        goto done;
    }
    /* With all other arguments zero the Linux legacy clone register-order
     * difference does not matter on x86-64, AArch64 or RISC-V64. */
    pid = (pid_t)syscall(SYS_clone, (unsigned long)(CLONE_NEWNS | SIGCHLD),
                         0UL, 0UL, 0UL, 0UL);
    if (pid < 0) {
        if (errno == EPERM || errno == EACCES) {
            fputs("SKIP: clone(CLONE_NEWNS) is not permitted on this runner\n", stderr);
            rc = 77;
        } else {
            perror("clone(CLONE_NEWNS | SIGCHLD)");
        }
        goto done;
    }
    if (!pid) {
        close(c2p[0]);
        close(p2c[1]);
        _exit(child(c2p[1], p2c[0]));
    }
    close(c2p[1]);
    close(p2c[0]);
    int concurrent_ok = xread(c2p[0], &c) == 1 && c == 'R' &&
                        absent(child_file) && absent(bind_file) &&
                        open_then_close(src_file, O_WRONLY) == 0;
    if (!concurrent_ok)
        fputs("FAIL: child mounts visible in parent or child did not become ready\n", stderr);
    if (concurrent_ok && xwrite(p2c[1], 'D') != 1)
        concurrent_ok = 0;
    close(p2c[1]);
    close(c2p[0]);
    if (wait_exit(pid) == 0 && concurrent_ok &&
        absent(child_file) && absent(bind_file))
        rc = 0;
done:
    if (src_file[0] && unlink(src_file) < 0 && errno != ENOENT)
        rc = 1;
    if (bind[0] && rmdir(bind) < 0 && errno != ENOENT)
        rc = 1;
    if (src[0] && rmdir(src) < 0 && errno != ENOENT)
        rc = 1;
    if (tmp[0] && rmdir(tmp) < 0 && errno != ENOENT)
        rc = 1;
    if (rmdir(base) < 0)
        rc = 1;
    if (!rc)
        puts("NASEED_MOUNT_NAMESPACE_GENERATOR_CONTRACT_PASS");
    return rc;
}

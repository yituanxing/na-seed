#include "cgroup2.h"
#include "cgroup_task.h"
#include "dac.h"
#include "lookup.h"
#include "vfs.h"
#include "../errno.h"
#include "../lib/string.h"

/* This controller-independent implementation supports the initial namespace
 * only. Calls share the VFS/task control-plane serialization. */
static struct nas_cgroup_tree tree;
static bool initialized, mounted;

static void ensure_initialized(void)
{
    if (initialized) return;
    nas_cgroup_init(&tree);
    initialized = true;
}

enum kind {
    DIR, PROCS, EVENTS, CONTROLLERS, SUBTREE_CONTROL, TYPE, KIND_COUNT
};
static const char *const controls[KIND_COUNT] = {
    [PROCS] = "cgroup.procs", [EVENTS] = "cgroup.events",
    [CONTROLLERS] = "cgroup.controllers",
    [SUBTREE_CONTROL] = "cgroup.subtree_control", [TYPE] = "cgroup.type"
};
_Static_assert(KIND_COUNT <= 16, "cgroup2 inode kind field");

static struct nas_cgroup_node *group(uint64_t id)
{
    if (!id) return NULL;
    for (unsigned i = 0; i < NAS_CGROUP_MAX; i++)
        if (tree.nodes[i].id == id) return &tree.nodes[i];
    return NULL;
}

static unsigned kind_of(const struct nas_fs_node *node)
{
    return (unsigned)(node->ino & 15U);
}

static struct nas_cgroup_node *decode(const struct nas_fs_node *node)
{
    if (!node || kind_of(node) >= KIND_COUNT) return NULL;
    struct nas_cgroup_node *g = group(node->ino >> 4);
    return g && node->inode == g ? g : NULL;
}

static int fill(struct nas_cgroup_node *g, unsigned kind, struct nas_fs_node *out)
{
    if (!g || !out || kind >= KIND_COUNT || g->id > (UINT64_MAX >> 4))
        return -ESTALE;
    *out = (struct nas_fs_node){
        .inode = g, .ino = (g->id << 4) | kind, .is_dir = kind == DIR,
        .nlink = !g->linked ? 0U : kind == DIR ? 2U : 1U,
        .mode = kind == DIR ? 0040755U : kind == PROCS ? 0100644U : 0100444U,
    };
    return 0;
}

static int root(const struct nas_vfs_mount *mount, struct nas_fs_node *out)
{
    (void)mount;
    return fill(group(NAS_CGROUP_ROOT), DIR, out);
}

static int child(const struct nas_fs_node *parent, const char *name,
                 struct nas_fs_node *out)
{
    struct nas_cgroup_node *g = decode(parent);
    if (!g) return -ESTALE;
    if (kind_of(parent) != DIR) return -ENOTDIR;
    if (!g->linked) return -ENOENT;
    if (!name) return -EINVAL;
    for (unsigned k = PROCS; k < KIND_COUNT; k++)
        if (!strcmp(name, controls[k])) return fill(g, k, out);
    uint64_t id;
    int rc = nas_cgroup_lookup(&tree, g->id, name, &id);
    return rc ? rc : fill(group(id), DIR, out);
}

static int validate(const struct nas_fs_node *node)
{
    return decode(node) ? 0 : -ESTALE;
}

static int attr(const struct nas_fs_node *node, struct nas_fs_node *out)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g || !out) return -ESTALE;
    *out = *node;
    out->nlink = !g->linked ? 0U : kind_of(node) == DIR ? 2U : 1U;
    return 0;
}

static int pin(const struct nas_fs_node *node)
{
    struct nas_cgroup_node *g = decode(node);
    return g ? nas_cgroup_pin(&tree, g->id) : -ESTALE;
}

static void unpin(const struct nas_fs_node *node)
{
    struct nas_cgroup_node *g = decode(node);
    if (g) (void)nas_cgroup_unpin(&tree, g->id);
}

static int statfs(const struct nas_fs_node *node, struct nas_vfs_statfs *out)
{
    if (!decode(node)) return -ESTALE;
    if (!out) return -EINVAL;
    *out = (struct nas_vfs_statfs){
        .magic = 0x63677270U, .block_size = 4096, .fragment_size = 4096,
        .name_max = NAS_CGROUP_NAME_MAX,
    };
    return 0;
}

static bool entry(struct nas_cgroup_node *g, uint64_t idx,
                  struct nas_vfs_dirent *out)
{
    const char *name;
    unsigned k = DIR;
    if (idx == 0) name = ".";
    else if (idx == 1) {
        name = "..";
        g = group(g->parent ? g->parent : NAS_CGROUP_ROOT);
        if (!g) return false;
    } else if (idx < 2U + KIND_COUNT - 1U) {
        k = (unsigned)idx - 1U;
        name = controls[k];
    } else {
        idx -= 2U + KIND_COUNT - 1U;
        unsigned i = 0;
        for (; i < NAS_CGROUP_MAX; i++) {
            if (!tree.nodes[i].linked || tree.nodes[i].parent != g->id)
                continue;
            if (idx == 0) break;
            idx--;
        }
        if (i == NAS_CGROUP_MAX) return false;
        g = &tree.nodes[i];
        name = g->name;
    }
    size_t n = strlen(name);
    *out = (struct nas_vfs_dirent){
        .ino = (g->id << 4) | k, .dtype = k == DIR ? 4U : 8U,
        .name_len = (uint8_t)n,
    };
    memcpy(out->name, name, n + 1U);
    return true;
}

static int read_dir(const struct nas_fs_node *node, uint64_t start,
                    struct nas_vfs_dirent *out, unsigned maximum)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (kind_of(node) != DIR) return -ENOTDIR;
    if (!g->linked) return -ENODEV;
    if (!out || !maximum) return -EINVAL;
    /* Bound before adding a per-entry index, even for maliciously large seek. */
    if (start >= NAS_CGROUP_MAX + KIND_COUNT + 1U) return 0;
    unsigned n = 0;
    while (n < maximum && entry(g, start + n, &out[n])) n++;
    return (int)n;
}

/* Offset applies to the concatenated logical lines, not to the group ID. */
static size_t emit(uint64_t *skip, uint8_t *dst, uint64_t cap,
                   const char *text, size_t len)
{
    if (*skip >= len) {
        *skip -= len;
        return 0;
    }
    size_t off = (size_t)*skip;
    *skip = 0;
    len -= off;
    if (len > cap) len = (size_t)cap;
    if (len) memcpy(dst, text + off, len);
    return len;
}

static int64_t read_at(const struct nas_fs_node *node, uint64_t off,
                       uint8_t *dst, uint64_t len)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (!g->linked) return -ENODEV;
    if (!len) return 0;
    if (!dst) return -EINVAL;
    switch (kind_of(node)) {
    case DIR:
        return -EISDIR;
    case PROCS: {
        uint64_t total = 0;
        uint32_t last = 0;
        while (total < len) {
            uint32_t tgid;
            int rc = nas_cgroup_task_next_process(&tree, g->id, last, &tgid);
            if (rc < 0) return rc;
            if (!rc) break;
            last = tgid;
            char text[12];
            unsigned i = sizeof(text);
            text[--i] = '\n';
            do {
                text[--i] = (char)('0' + tgid % 10U);
                tgid /= 10U;
            } while (tgid);
            total += emit(&off, dst + total, len - total, text + i,
                          sizeof(text) - i);
        }
        return (int64_t)total;
    }
    case EVENTS: {
        bool populated;
        int rc = nas_cgroup_task_populated(&tree, g->id, true, &populated);
        if (rc) return rc;
        const char *line = populated ? "populated 1\n" : "populated 0\n";
        return (int64_t)emit(&off, dst, len, line, 12U);
    }
    case CONTROLLERS:
    case SUBTREE_CONTROL:
        return 0; /* This mount has no active controllers. */
    case TYPE:
        return (int64_t)emit(&off, dst, len, "domain\n", 7U);
    }
    return -EINVAL;
}

static bool space(uint8_t c)
{
    return c == ' ' || (c >= 9 && c <= 13);
}

static int64_t write_at(const struct nas_fs_node *node, uint64_t off,
                        const uint8_t *src, uint64_t len)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (!g->linked) return -ENODEV;
    if (kind_of(node) != PROCS) return -EACCES;
    /* Recheck the current caller; an open FD is not a delegation. */
    if (nas_dac_nonroot()) return -EPERM;
    (void)off; /* Each kernfs write is a complete command, not a file update. */
    if (!len) return 0;
    if (!src || len > 32U) return -EINVAL;
    uint64_t i = 0;
    while (i < len && space(src[i])) i++;
    const uint64_t start = i;
    uint32_t tgid = 0;
    for (; i < len && src[i] >= '0' && src[i] <= '9'; i++) {
        const uint32_t digit = src[i] - '0';
        if (tgid > (UINT32_MAX - digit) / 10U) return -ERANGE;
        tgid = tgid * 10U + digit;
    }
    if (i == start) return -EINVAL;
    while (i < len && space(src[i])) i++;
    if (i != len) return -EINVAL;
    int rc = nas_cgroup_task_move(&tree, tgid, g->id);
    return rc ? rc : (int64_t)len;
}

static int resize(const struct nas_fs_node *node, uint64_t size)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (!g->linked) return -ENODEV;
    if (kind_of(node) != PROCS || nas_dac_nonroot()) return -EACCES;
    /* O_TRUNC is permitted; no bytes of membership data are truncated. */
    return size ? -EOPNOTSUPP : 0;
}

static int mkdir_node(const struct nas_fs_node *node, const char *name,
                      uint64_t mode)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (!g->linked) return -ENOENT;
    if (kind_of(node) != DIR) return -ENOTDIR;
    if (nas_dac_nonroot()) return -EPERM;
    /* NaSeed's first slice has no delegation or writable directory modes. */
    if ((mode & 0777U) != 0755U) return -EOPNOTSUPP;
    if (tree.next_id > (UINT64_MAX >> 4)) return -ENOSPC;
    uint64_t id;
    return nas_cgroup_mkdir(&tree, g->id, name, &id);
}

static int unlink_node(const struct nas_fs_node *node, const char *name,
                       uint64_t flags)
{
    struct nas_cgroup_node *g = decode(node);
    if (!g) return -ESTALE;
    if (!g->linked) return -ENOENT;
    if (kind_of(node) != DIR) return -ENOTDIR;
    if (flags != 0x200U || nas_dac_nonroot()) return -EPERM;
    uint64_t id;
    int rc = nas_cgroup_lookup(&tree, g->id, name, &id);
    return rc ? rc : nas_cgroup_task_rmdir(&tree, id);
}

static const struct nas_vfs_type cgroup2_type = {
    .name = "cgroup2", .linux_fstype = "cgroup2", .exec_source_label = "cgroup2",
    .root = root, .lookup_child = child, .getattr = attr,
    .validate_inode = validate, .first_inode_pin = pin, .last_inode_unpin = unpin,
    .statfs = statfs, .read_dir = read_dir, .read_at = read_at,
    .write_at = write_at, .resize = resize, .mkdir = mkdir_node, .unlink = unlink_node,
};

static const struct nas_vfs_mount cgroup2_mount = {
    .mountpoint = "/sys/fs/cgroup", .type = &cgroup2_type, .source_label = "cgroup2",
};

int nas_vfs_mount_cgroup2(void)
{
    if (mounted) return -EBUSY;
    ensure_initialized();
    int rc = nas_vfs_register_mount(&cgroup2_mount);
    if (!rc) mounted = true;
    return rc;
}

int nas_vfs_umount_cgroup2(void)
{
    if (!mounted) return -EINVAL;
    int rc = nas_vfs_unregister_mount(&cgroup2_mount);
    if (!rc) mounted = false;
    return rc;
}

int nas_cgroup2_task_path(const struct nas_task *task, char *out, size_t size)
{
    ensure_initialized();
    return nas_cgroup_task_path(&tree, task, out, size);
}

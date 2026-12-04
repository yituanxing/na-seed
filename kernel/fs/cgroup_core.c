#include "cgroup_core.h"
#include "../errno.h"
#include "../lib/string.h"

static int group_index(const struct nas_cgroup_tree *tree, uint64_t id)
{
    if (id == 0) return -ENOENT;
    for (unsigned i = 0; i < NAS_CGROUP_MAX; ++i)
        if (tree->nodes[i].id == id) return (int)i;
    return -ENOENT;
}

static int linked_group(const struct nas_cgroup_tree *tree, uint64_t id)
{
    int i = group_index(tree, id);
    return i >= 0 && tree->nodes[i].linked ? i : -ENOENT;
}

void nas_cgroup_init(struct nas_cgroup_tree *tree)
{
    memset(tree, 0, sizeof(*tree));
    tree->next_id = NAS_CGROUP_ROOT + 1U;
    tree->nodes[0].id = NAS_CGROUP_ROOT;
    tree->nodes[0].linked = true;
}

int nas_cgroup_lookup(const struct nas_cgroup_tree *tree, uint64_t parent,
                      const char *name, uint64_t *id)
{
    if (linked_group(tree, parent) < 0) return -ENOENT;
    for (unsigned i = 1; i < NAS_CGROUP_MAX; ++i) {
        const struct nas_cgroup_node *n = &tree->nodes[i];
        if (n->linked && n->parent == parent && !strcmp(name, n->name)) {
            *id = n->id;
            return 0;
        }
    }
    return -ENOENT;
}

int nas_cgroup_mkdir(struct nas_cgroup_tree *tree, uint64_t parent,
                     const char *name, uint64_t *id)
{
    size_t len = 0;
    while (len <= NAS_CGROUP_NAME_MAX && name[len]) {
        if (name[len] == '/') return -EINVAL;
        ++len;
    }
    if (len > NAS_CGROUP_NAME_MAX) return -ENAMETOOLONG;
    if (!len || !strcmp(name, ".") || !strcmp(name, "..")) return -EINVAL;
    static const char *const reserved[] = {
        "cgroup.controllers", "cgroup.events", "cgroup.procs",
        "cgroup.subtree_control", "cgroup.threads", "cgroup.type",
    };
    for (size_t i = 0; i < sizeof(reserved)/sizeof(reserved[0]); ++i)
        if (!strcmp(name, reserved[i])) return -EEXIST;
    if (linked_group(tree, parent) < 0) return -ENOENT;
    uint64_t old;
    if (!nas_cgroup_lookup(tree, parent, name, &old)) return -EEXIST;
    if (tree->next_id == UINT64_MAX) return -ENOSPC;
    for (unsigned i = 1; i < NAS_CGROUP_MAX; ++i) {
        struct nas_cgroup_node *n = &tree->nodes[i];
        if (n->id != 0) continue;
        n->id = tree->next_id++;
        n->parent = parent;
        n->linked = true;
        memcpy(n->name, name, len + 1U);
        *id = n->id;
        return 0;
    }
    return -ENOSPC;
}

int nas_cgroup_rmdir(struct nas_cgroup_tree *tree, uint64_t id)
{
    int i = linked_group(tree, id);
    if (i < 0) return i;
    if (id == NAS_CGROUP_ROOT) return -EBUSY;
    for (unsigned k = 1; k < NAS_CGROUP_MAX; ++k)
        if (tree->nodes[k].linked && tree->nodes[k].parent == id) return -EBUSY;
    struct nas_cgroup_node *n = &tree->nodes[i];
    n->linked = false;
    if (!n->pins) memset(n, 0, sizeof(*n));
    return 0;
}

int nas_cgroup_pin(struct nas_cgroup_tree *tree, uint64_t id)
{
    int i = linked_group(tree, id);
    if (i < 0) return i;
    struct nas_cgroup_node *n = &tree->nodes[i];
    if (n->pins == (unsigned)-1) return -EOVERFLOW;
    ++n->pins;
    return 0;
}

int nas_cgroup_unpin(struct nas_cgroup_tree *tree, uint64_t id)
{
    int i = group_index(tree, id);
    if (i < 0) return i;
    struct nas_cgroup_node *n = &tree->nodes[i];
    if (!n->pins) return -EINVAL;
    --n->pins;
    if (!n->linked && !n->pins) memset(n, 0, sizeof(*n));
    return 0;
}

int nas_cgroup_path(const struct nas_cgroup_tree *tree, uint64_t id,
                    char *out, size_t capacity)
{
    if (capacity < 2) return -ENAMETOOLONG;
    size_t at = capacity - 1U;
    out[at] = '\0';
    uint64_t current = id;
    for (unsigned i = 0; i < NAS_CGROUP_MAX; ++i) {
        int node = linked_group(tree, current);
        if (node < 0) return node;
        if (current == NAS_CGROUP_ROOT) {
            if (current == id) out[--at] = '/';
            memmove(out, out + at, capacity - at);
            return 0;
        }
        const struct nas_cgroup_node *n = &tree->nodes[node];
        size_t len = strlen(n->name);
        if (at <= len) return -ENAMETOOLONG;
        at -= len;
        memcpy(out + at, n->name, len);
        out[--at] = '/';
        current = n->parent;
    }
    return -ELOOP;
}

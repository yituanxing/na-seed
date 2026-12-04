#ifndef NASEED_CGROUP_CORE_H
#define NASEED_CGROUP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Group names/identities/lifetime only. Task is the sole membership owner.
 * Callers serialize, check authorization, and check live membership before
 * removing a group through this primitive. */
#define NAS_CGROUP_ROOT UINT64_C(1)
#define NAS_CGROUP_MAX 128U
#define NAS_CGROUP_NAME_MAX 255U
struct nas_cgroup_node {
    uint64_t id, parent;
    unsigned pins;
    bool linked;
    char name[NAS_CGROUP_NAME_MAX + 1U];
};
struct nas_cgroup_tree {
    uint64_t next_id;
    struct nas_cgroup_node nodes[NAS_CGROUP_MAX];
};

void nas_cgroup_init(struct nas_cgroup_tree *tree);
int nas_cgroup_lookup(const struct nas_cgroup_tree *tree, uint64_t parent,
                      const char *name, uint64_t *id);
int nas_cgroup_mkdir(struct nas_cgroup_tree *tree, uint64_t parent,
                     const char *name, uint64_t *id);
int nas_cgroup_rmdir(struct nas_cgroup_tree *tree, uint64_t id);
int nas_cgroup_pin(struct nas_cgroup_tree *tree, uint64_t id);
int nas_cgroup_unpin(struct nas_cgroup_tree *tree, uint64_t id);
int nas_cgroup_path(const struct nas_cgroup_tree *tree, uint64_t id,
                    char *out, size_t capacity);

#endif

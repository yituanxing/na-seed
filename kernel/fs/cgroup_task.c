#include "cgroup_task.h"
#include "../errno.h"
#include "../task.h"

/* The caller serializes Task/VFS lifetimes and checks authorization. */
static bool live(const struct nas_task *t)
{
    return t && t->tgid && t->state != NAS_TASK_FREE &&
           t->state != NAS_TASK_ZOMBIE;
}
static uint64_t group_of(const struct nas_task *t)
{
    return t->cgroup_id ? t->cgroup_id : NAS_CGROUP_ROOT;
}
static bool contains(const struct nas_cgroup_tree *tree, uint64_t ancestor,
                     uint64_t group)
{
    for (unsigned depth = 0; depth < NAS_CGROUP_MAX && group; ++depth) {
        const struct nas_cgroup_node *node = NULL;
        for (unsigned i = 0; i < NAS_CGROUP_MAX; ++i)
            if (tree->nodes[i].id == group && tree->nodes[i].linked) {
                node = &tree->nodes[i];
                break;
            }
        if (!node) return false;
        if (ancestor == group) return true;
        group = node->parent;
    }
    return false;
}

int nas_cgroup_task_move(const struct nas_cgroup_tree *tree, uint32_t tid,
                         uint64_t group)
{
    if (!contains(tree, group, group)) return -ENOENT;
    const struct nas_task *target = tid ? nas_task_by_pid(tid) : nas_current_task;
    if (!target || !target->tgid) return -ESRCH;
    bool moved = false;
    for (unsigned i = 0; i < NAS_TASK_LIMIT; ++i) {
        struct nas_task *t = nas_task_at(i);
        if (!live(t) || t->tgid != target->tgid) continue;
        t->cgroup_id = group == NAS_CGROUP_ROOT ? 0 : group;
        moved = true;
    }
    return moved ? 0 : -ESRCH;
}

int nas_cgroup_task_next_process(const struct nas_cgroup_tree *tree,
                                uint64_t group, uint32_t after, uint32_t *tgid)
{
    if (!contains(tree, group, group)) return -ENOENT;
    uint32_t next = 0;
    for (unsigned i = 0; i < NAS_TASK_LIMIT; ++i) {
        const struct nas_task *t = nas_task_at(i);
        if (!live(t) || group_of(t) != group || t->tgid <= after ||
            t->tgid > UINT32_MAX) continue;
        if (!next || t->tgid < next) next = (uint32_t)t->tgid;
    }
    *tgid = next;
    return next ? 1 : 0;
}

int nas_cgroup_task_populated(const struct nas_cgroup_tree *tree,
                             uint64_t group, bool descendants, bool *result)
{
    if (!contains(tree, group, group)) return -ENOENT;
    *result = false;
    for (unsigned i = 0; i < NAS_TASK_LIMIT; ++i) {
        const struct nas_task *t = nas_task_at(i);
        if (!live(t)) continue;
        uint64_t member = group_of(t);
        if (member == group || (descendants && contains(tree, group, member))) {
            *result = true;
            break;
        }
    }
    return 0;
}

int nas_cgroup_task_rmdir(struct nas_cgroup_tree *tree, uint64_t group)
{
    bool busy;
    int rc = nas_cgroup_task_populated(tree, group, false, &busy);
    if (rc) return rc;
    return busy ? -EBUSY : nas_cgroup_rmdir(tree, group);
}

int nas_cgroup_task_path(const struct nas_cgroup_tree *tree,
                         const struct nas_task *task, char *out, size_t capacity)
{
    if (live(task)) return nas_cgroup_path(tree, group_of(task), out, capacity);
    if (task && task->pid == task->tgid && task->tgid &&
        task->state == NAS_TASK_ZOMBIE) {
        for (unsigned i = 0; i < NAS_TASK_LIMIT; ++i) {
            const struct nas_task *peer = nas_task_at(i);
            if (live(peer) && peer->tgid == task->tgid)
                return nas_cgroup_path(tree, group_of(peer), out, capacity);
        }
    }
    return -ESRCH;
}

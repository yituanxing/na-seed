#ifndef NASEED_CGROUP_TASK_H
#define NASEED_CGROUP_TASK_H
#include "cgroup_core.h"
struct nas_task;
int nas_cgroup_task_move(const struct nas_cgroup_tree *, uint32_t, uint64_t);
int nas_cgroup_task_next_process(const struct nas_cgroup_tree *, uint64_t,
                                 uint32_t, uint32_t *);
int nas_cgroup_task_populated(const struct nas_cgroup_tree *, uint64_t, bool,
                              bool *);
int nas_cgroup_task_rmdir(struct nas_cgroup_tree *, uint64_t);
int nas_cgroup_task_path(const struct nas_cgroup_tree *, const struct nas_task *,
                         char *, size_t);
#endif

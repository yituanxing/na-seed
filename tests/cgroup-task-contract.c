#include "../kernel/fs/cgroup_task.h"
#include "../kernel/errno.h"
#include "../kernel/task.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct nas_task slots[4];
struct nas_task *nas_current_task;

struct nas_task *nas_task_at(unsigned i)
{
    return i < sizeof(slots)/sizeof(slots[0]) ? &slots[i] : NULL;
}

struct nas_task *nas_task_by_pid(uint64_t pid)
{
    for (unsigned i = 0; i < sizeof(slots)/sizeof(slots[0]); ++i)
        if (slots[i].pid == pid && slots[i].state != NAS_TASK_FREE)
            return &slots[i];
    return NULL;
}

int main(void)
{
    static struct nas_cgroup_tree tree;
    uint64_t parent, leaf;
    uint32_t seen;
    char path[64];
    bool populated;
    nas_cgroup_init(&tree);
    assert(!nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "system.slice", &parent));
    assert(!nas_cgroup_mkdir(&tree, parent, "test.service", &leaf));
    slots[0] = (struct nas_task){.pid=42,.tgid=42,.state=NAS_TASK_RUNNING};
    slots[1] = (struct nas_task){.pid=43,.tgid=42,.state=NAS_TASK_RUNNING};
    nas_current_task = &slots[0];
    assert(!nas_cgroup_task_path(&tree, nas_current_task, path, sizeof(path)));
    assert(!strcmp(path, "/"));
    assert(nas_cgroup_task_move(&tree, 43, 9999) == -ENOENT);
    assert(!nas_cgroup_task_move(&tree, 43, leaf));
    assert(slots[0].cgroup_id == leaf && slots[1].cgroup_id == leaf);
    assert(nas_cgroup_task_next_process(&tree,leaf,0,&seen) == 1 && seen == 42);
    assert(nas_cgroup_task_next_process(&tree,leaf,42,&seen) == 0);
    assert(!nas_cgroup_task_populated(&tree,parent,false,&populated) && !populated);
    assert(!nas_cgroup_task_populated(&tree,parent,true,&populated) && populated);
    assert(nas_cgroup_task_rmdir(&tree,leaf) == -EBUSY);
    slots[0].state = NAS_TASK_ZOMBIE;
    assert(!nas_cgroup_task_path(&tree,&slots[0],path,sizeof(path)));
    assert(!strcmp(path,"/system.slice/test.service"));
    slots[2] = slots[1]; /* model the production Task copy on fork */
    slots[2].pid = slots[2].tgid = 48;
    assert(nas_cgroup_task_next_process(&tree,leaf,42,&seen) == 1 && seen == 48);
    assert(!nas_cgroup_task_move(&tree,42,NAS_CGROUP_ROOT));
    assert(!slots[1].cgroup_id && slots[2].cgroup_id == leaf);
    slots[1].state = NAS_TASK_ZOMBIE;
    assert(nas_cgroup_task_path(&tree,&slots[0],path,sizeof(path)) == -ESRCH);
    assert(nas_cgroup_task_rmdir(&tree,leaf) == -EBUSY);
    slots[2].state = NAS_TASK_ZOMBIE;
    assert(!nas_cgroup_task_rmdir(&tree,leaf));
    assert(!nas_cgroup_task_rmdir(&tree,parent));
    puts("CGROUP_TASK_CONTRACT_PASS");
    return 0;
}

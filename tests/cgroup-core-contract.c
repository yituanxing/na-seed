#include "../kernel/fs/cgroup_core.h"
#include "../kernel/errno.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct nas_cgroup_tree tree;

static void lifecycle(void)
{
    uint64_t first, leaf, second, result;
    char path[80], tiny[2];
    nas_cgroup_init(&tree);
    assert(!nas_cgroup_path(&tree, NAS_CGROUP_ROOT, path, sizeof(path)));
    assert(!strcmp(path, "/"));
    assert(nas_cgroup_rmdir(&tree, NAS_CGROUP_ROOT) == -EBUSY);
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "/", &first) == -EINVAL);
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "..", &first) == -EINVAL);
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "cgroup.procs", &first) == -EEXIST);
    assert(nas_cgroup_mkdir(&tree, 99, "absent-parent", &first) == -ENOENT);
    assert(!nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "system.slice", &first));
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "system.slice", &result) == -EEXIST);
    assert(!nas_cgroup_lookup(&tree, NAS_CGROUP_ROOT, "system.slice", &result));
    assert(result == first);
    assert(!nas_cgroup_mkdir(&tree, first, "demo.service", &leaf));
    assert(!nas_cgroup_path(&tree, leaf, path, sizeof(path)));
    assert(!strcmp(path, "/system.slice/demo.service"));
    assert(nas_cgroup_path(&tree, leaf, tiny, sizeof(tiny)) == -ENAMETOOLONG);
    assert(nas_cgroup_rmdir(&tree, first) == -EBUSY);

    assert(!nas_cgroup_pin(&tree, leaf));
    assert(!nas_cgroup_pin(&tree, leaf));
    assert(!nas_cgroup_rmdir(&tree, leaf));
    assert(nas_cgroup_pin(&tree, leaf) == -ENOENT);
    assert(nas_cgroup_lookup(&tree, first, "demo.service", &result) == -ENOENT);
    assert(!nas_cgroup_mkdir(&tree, first, "demo.service", &second));
    assert(second != leaf);
    assert(!nas_cgroup_unpin(&tree, leaf));
    assert(!nas_cgroup_unpin(&tree, leaf));
    assert(nas_cgroup_unpin(&tree, leaf) == -ENOENT);
    assert(nas_cgroup_rmdir(&tree, leaf) == -ENOENT);
    assert(!nas_cgroup_rmdir(&tree, second));
    assert(!nas_cgroup_rmdir(&tree, first));
}

static void capacity(void)
{
    nas_cgroup_init(&tree);
    uint64_t ids[NAS_CGROUP_MAX], id;
    char name[32];
    for (unsigned i = 1; i < NAS_CGROUP_MAX; ++i) {
        snprintf(name, sizeof(name), "group%u", i);
        assert(!nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, name, &ids[i]));
    }
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "more", &id) == -ENOSPC);
    assert(!nas_cgroup_pin(&tree, ids[1]));
    assert(!nas_cgroup_rmdir(&tree, ids[1]));
    assert(nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "more", &id) == -ENOSPC);
    assert(!nas_cgroup_unpin(&tree, ids[1]));
    assert(!nas_cgroup_mkdir(&tree, NAS_CGROUP_ROOT, "more", &id));
    assert(id > ids[NAS_CGROUP_MAX - 1]);
}

int main(void)
{
    lifecycle();
    capacity();
    puts("NASEED_CGROUP_CORE_CONTRACT_PASS");
    return 0;
}

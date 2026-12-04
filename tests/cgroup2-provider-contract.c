#include "../kernel/fs/cgroup2.h"
#include "../kernel/fs/lookup.h"
#include "../kernel/errno.h"
#include "../kernel/task.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct nas_task test_task = {.pid=7,.tgid=7,.state=NAS_TASK_RUNNING};
struct nas_task *nas_current_task = &test_task;
static const struct nas_vfs_mount *mount;
static int reject_unmount;

struct nas_task *nas_task_at(unsigned i) { return i ? NULL : &test_task; }
struct nas_task *nas_task_by_pid(uint64_t pid) { return pid == 7 ? &test_task : NULL; }
int nas_vfs_register_mount(const struct nas_vfs_mount *m)
{
    assert(!mount && !m->allow_missing_mountpoint && !m->read_only);
    assert(!strcmp(m->mountpoint,"/sys/fs/cgroup"));
    mount=m;
    return 0;
}
int nas_vfs_unregister_mount(const struct nas_vfs_mount *m)
{
    assert(mount==m);
    if (reject_unmount) return -EBUSY;
    mount=NULL;
    return 0;
}

int main(void)
{
    assert(!nas_vfs_mount_cgroup2());
    assert(nas_vfs_mount_cgroup2() == -EBUSY);
    const struct nas_vfs_type *type=mount->type;
    struct nas_fs_node root, scope, proc, events, invalid, old;
    assert(!type->root(mount,&root));
    struct nas_vfs_statfs info;
    assert(!type->statfs(&root,&info) && info.magic==0x63677270U);
    assert(!type->mkdir(&root,"init.scope",0755U));
    assert(!type->lookup_child(&root,"init.scope",&scope));
    struct nas_vfs_dirent dirents[16];
    int num=type->read_dir(&root,0,dirents,16);
    assert(num==8 && !strcmp(dirents[7].name,"init.scope"));
    assert(dirents[7].ino==scope.ino);
    assert(!type->lookup_child(&scope,"cgroup.procs",&proc));
    assert(!type->first_inode_pin(&proc));
    assert(!type->lookup_child(&scope,"cgroup.events",&events));
    assert(!type->resize(&proc,0));
    assert(type->resize(&proc,1)==-EOPNOTSUPP);
    assert(type->write_at(&proc,0,(const uint8_t *)"4294967296",10)==-ERANGE);
    test_task.credentials.euid=1000;
    assert(type->write_at(&proc,0,(const uint8_t *)"0",1)==-EPERM);
    test_task.credentials.euid=0;
    assert(type->write_at(&proc,0,(const uint8_t *)"0\n",2)==2);
    char path[64];
    assert(!nas_cgroup2_task_path(&test_task,path,sizeof(path)));
    assert(!strcmp(path,"/init.scope"));
    uint8_t buf[20]={0};
    assert(type->read_at(&proc,0,buf,sizeof(buf))==2 && !memcmp(buf,"7\n",2));
    assert(type->read_at(&proc,1,buf,1)==1 && buf[0]=='\n');
    assert(type->read_at(&events,10,buf,2)==2 && !memcmp(buf,"1\n",2));
    assert(type->unlink(&root,"init.scope",0x200)==-EBUSY);
    assert(!type->lookup_child(&root,"cgroup.procs",&invalid));
    assert(type->write_at(&invalid,1,(const uint8_t *)"7",1)==1);
    assert(type->read_at(&events,10,buf,2)==2 && !memcmp(buf,"0\n",2));
    assert(!type->unlink(&root,"init.scope",0x200));
    old=proc;
    assert(!type->getattr(&old,&invalid) && invalid.nlink==0);
    assert(type->read_at(&old,0,buf,1)==-ENODEV);
    assert(!type->mkdir(&root,"init.scope",0755));
    assert(!type->lookup_child(&root,"init.scope",&invalid) && invalid.ino!=scope.ino);
    type->last_inode_unpin(&old);
    assert(type->validate_inode(&old)==-ESTALE);
    reject_unmount=1;
    assert(nas_vfs_umount_cgroup2()==-EBUSY && mount);
    reject_unmount=0;
    assert(!nas_vfs_umount_cgroup2() && !mount);
    assert(!nas_vfs_mount_cgroup2());
    assert(!type->root(mount,&root) && !type->lookup_child(&root,"init.scope",&invalid));
    assert(!nas_vfs_umount_cgroup2());
    puts("CGROUP2_PROVIDER_CONTRACT_PASS");
    return 0;
}

/* Check the real shutdown dispatcher, VFS lease graph and cgroup2
 * provider with an otherwise minimal external-root hierarchy. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/vfs.c"
#include "../kernel/fs/lookup.c"
/* The boot-only registrations require unrelated hardware providers.
 * All runtime mount and unmount paths still use the real VFS. */
#define nas_vfs_register_default_mounts unused_register_default_mounts
#define nas_vfs_register_pseudo_mounts unused_register_pseudo_mounts
#include "../kernel/fs/vfs_providers.c"
#undef nas_vfs_register_pseudo_mounts
#undef nas_vfs_register_default_mounts

void nas_vfs_register_default_mounts(void) {assert(0);}
int nas_vfs_register_pseudo_mounts(void) {assert(0);return -EIO;}

struct nas_task *nas_current_task;
static unsigned devpts_attempts, registrations_erased;
static int devpts_result=-EINVAL;
struct nas_task *nas_task_at(unsigned i) {(void)i;return NULL;}
struct nas_task *nas_task_by_pid(uint64_t id) {(void)id;return NULL;}
void *nas_heap_alloc(size_t size) {return malloc(size);}
void *nas_heap_calloc(size_t n,size_t size) {return calloc(n,size);}
bool nas_heap_free(void *p) {free(p);return true;}
void nas_inotify_erase_mount(const void *mount,uint64_t id) {
    assert(mount && id);
    ++registrations_erased;
}
int nas_vfs_umount_devpts(void) {++devpts_attempts;return devpts_result;}

static int fixture_root(const struct nas_vfs_mount *mount,
                        struct nas_fs_node *out) {
    assert(mount && out);
    *out=(struct nas_fs_node){.ino=1,.is_dir=true,.mode=0040755};
    return 0;
}
static int fixture_child(const struct nas_fs_node *node,const char *name,
                         struct nas_fs_node *out) {
    if(node->ino==1 && !strcmp(name,"sys"))
        *out=(struct nas_fs_node){.ino=2};
    else if(node->ino==1 && !strcmp(name,"fs"))
        *out=(struct nas_fs_node){.ino=3};
    else if(node->ino==3 && !strcmp(name,"cgroup"))
        *out=(struct nas_fs_node){.ino=4};
    else
        return -ENOENT;
    out->is_dir=true;
    out->mode=0040755;
    return 0;
}
static const struct nas_vfs_type fixture_type={
    .name="fixture",.root=fixture_root,.lookup_child=fixture_child
};
static const struct nas_vfs_mount root_token={.type=&fixture_type,.mountpoint="/"};

static struct nas_vfs_mount *attach_sysfs_fixture(void) {
    struct nas_vfs_mount *sys=&external_pseudos[3];
    *sys=(struct nas_vfs_mount){.type=&fixture_type,.mountpoint="/sys"};
    assert(nas_vfs_register_mount(sys)==0);
    external_pseudos_mounted=true;
    return sys;
}
int main(void) {
    defaults_ready=true;
    assert(nas_vfs_register_mount(&root_token)==0);
    struct nas_vfs_mount *sys=attach_sysfs_fixture();
    assert(nas_vfs_mount_cgroup2()==0);
    struct nas_vfs_path live={0};
    assert(nas_fs_lookup_path_in_view(NULL,NULL,NULL,"/sys/fs/cgroup",true,&live)==0);
    struct nas_fs_node node;
    assert(nas_vfs_path_node(&live,&node)==0);
    struct nas_vfs_statfs stat;
    assert(nas_vfs_statfs(&node,&stat)==0 && stat.magic==0x63677270U);
    assert(nas_vfs_unregister_mount(sys)==-EBUSY);
    assert(nas_vfs_shutdown_external_root_pseudos()==-EBUSY);
    assert(!registrations_erased && !devpts_attempts && external_pseudos_mounted);
    assert(nas_vfs_path_put(&live)==0);
    /* No live guest Path remains. The child itself still owns the three
     * real sysfs Dentries: root, parent fs, and covered cgroup. */
    const struct mount_slot *sys_slot=NULL;
    for(unsigned i=0;i<mount_slots;i++)
        if(mount_slot_at(i)->used && mount_slot_at(i)->registration==sys)
            sys_slot=mount_slot_at(i);
    assert(sys_slot && sys_slot->open_refs==3 && sys_slot->child_refs==1 &&
           !sys_slot->view_refs);
    assert(nas_vfs_unregister_mount(sys)==-EBUSY);
    assert(nas_vfs_shutdown_external_root_pseudos()==0);
    assert(registrations_erased==2 && devpts_attempts==1 && !external_pseudos_mounted);
    assert(nas_vfs_umount_cgroup2()==-EINVAL);

    /* No cgroup2 mount is valid. A true failure on the other child still
     * must abort before detaching sysfs, preserving its real registration. */
    sys=attach_sysfs_fixture();
    devpts_result=-EBUSY;
    assert(nas_vfs_shutdown_external_root_pseudos()==-EBUSY);
    assert(registrations_erased==2 && devpts_attempts==2 && external_pseudos_mounted);
    devpts_result=-EINVAL;
    assert(nas_vfs_shutdown_external_root_pseudos()==0);
    assert(registrations_erased==3 && devpts_attempts==3 && !external_pseudos_mounted);
    assert(nas_vfs_unregister_mount(sys)==-ENOENT);
    assert(nas_vfs_unregister_mount(&root_token)==0);
    puts("EXTERNAL_PSEUDO_CGROUP2_SHUTDOWN_CONTRACT_PASS");
}

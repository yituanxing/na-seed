/* Link the actual common Task registry against small resource fixtures. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/task.c"

struct nas_vfs_mount_view { unsigned refs; };
static struct nas_vfs_mount_view a={1},b={1};
static unsigned gets,puts_view,phase,pins[4];
static struct nas_fs_context fs;
static struct nas_sighand sighand;
static struct nas_signal_group group;
static struct nas_files files;

int nas_vfs_mount_view_get(struct nas_vfs_mount_view *v) {
    assert(v==&a || v==&b);
    if(v->refs==UINT32_MAX)return -EMFILE;
    assert(v->refs);
    ++gets;
    ++v->refs;
    return 0;
}
void nas_vfs_mount_view_put(struct nas_vfs_mount_view *v) {
    assert((v==&a || v==&b) && v->refs);
    ++puts_view;
    --v->refs;
}
struct nas_fs_context *nas_fs_context_copy(const struct nas_fs_context *source) {
    (void)source;
    if(phase==1)return NULL;
    ++pins[0]; return &fs;
}
struct nas_sighand *nas_sighand_copy(const struct nas_sighand *source) {
    (void)source;
    if(phase==2)return NULL;
    ++pins[1]; return &sighand;
}
struct nas_signal_group *nas_signal_group_new(void) {
    if(phase==3)return NULL;
    ++pins[2]; return &group;
}
struct nas_files *nas_files_copy(const struct nas_files *source) {
    (void)source;
    if(phase==4)return NULL;
    ++pins[3]; return &files;
}
void nas_fs_context_put(struct nas_fs_context *p) {assert(p==&fs && pins[0]);--pins[0];}
void nas_sighand_put(struct nas_sighand *p) {assert(p==&sighand && pins[1]);--pins[1];}
void nas_signal_group_put(struct nas_signal_group *p) {assert(p==&group && pins[2]);--pins[2];}
void nas_files_put(struct nas_files *p) {assert(p==&files && pins[3]);--pins[3];}
void nas_mm_put(struct nas_mm *p) {(void)p;assert(0);}
void nas_print(const char *s) {(void)s;}
void nas_dec(uint64_t n) {(void)n;}

static void check_empty_resources(void) {
    for(unsigned i=0;i<4;i++)assert(!pins[i]);
}
int main(void) {
    struct nas_task *parent=&task_table[0];
    *parent=(struct nas_task){.state=NAS_TASK_RUNNING,.pid=1,.tgid=1};
    nas_current_task=parent;
    assert(nas_task_replace_mount_view(NULL,&a)==-EINVAL);
    assert(nas_task_replace_mount_view(&task_table[1],&a)==-EINVAL);

    struct nas_task *child=nas_task_fork_slot();
    assert(child && !child->mount_view && !gets);
    nas_task_release(child);
    assert(child->state==NAS_TASK_FREE && !puts_view);
    check_empty_resources();

    assert(nas_task_replace_mount_view(parent,&a)==0);
    assert(nas_task_replace_mount_view(parent,&a)==0);
    assert(parent->mount_view==&a && a.refs==2 && gets==1);
    for(phase=1;phase<=4;phase++) {
        assert(!nas_task_fork_slot() && gets==1 && a.refs==2);
        assert(task_table[1].state==NAS_TASK_FREE && !task_table[1].mount_view);
        check_empty_resources();
    }
    a.refs=UINT32_MAX;
    assert(!nas_task_fork_slot() && gets==1);
    assert(task_table[1].state==NAS_TASK_FREE);
    check_empty_resources();
    a.refs=2;
    child=nas_task_fork_slot();
    assert(child && child->pid==3 && child->mount_view==&a && a.refs==3);
    assert(child->fs!=parent->fs); /* sharing this view is not CLONE_FS */
    b.refs=UINT32_MAX;
    assert(nas_task_replace_mount_view(child,&b)==-EMFILE);
    assert(child->mount_view==&a && a.refs==3);
    b.refs=1;
    assert(nas_task_replace_mount_view(child,&b)==0);
    assert(parent->mount_view==&a && a.refs==2 && b.refs==2);
    /* The final exit path drops before wait4; reap must not put twice. */
    child->state=NAS_TASK_ZOMBIE;
    nas_task_drop_mount_view(child);
    assert(!child->mount_view && b.refs==1);
    nas_task_release(child);
    assert(puts_view==2 && b.refs==1);
    check_empty_resources();

    /* Registry release also handles fork/exec rollback and retired threads. */
    child=nas_task_fork_slot();
    assert(child && child->mount_view==&a && a.refs==3);
    nas_task_release(child);
    assert(!child->mount_view && a.refs==2 && puts_view==3);
    check_empty_resources();
    assert(nas_task_replace_mount_view(parent,NULL)==0);
    assert(!parent->mount_view && a.refs==1 && gets==puts_view);
    puts("TASK_MOUNT_VIEW_LIFETIME_CONTRACT_PASS");
}

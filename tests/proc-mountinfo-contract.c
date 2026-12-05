/* Exercise the real procfs mountinfo wire formatter over a VFS snapshot. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/procfs.c"

static bool remove_child;
struct nas_vfs_mount_view { unsigned selector; };
static struct nas_vfs_mount_view target_view={1};
static struct nas_task leader={.pid=1,.tgid=1,.state=NAS_TASK_RUNNING};
static struct nas_task thread={.pid=2,.tgid=1,.state=NAS_TASK_READY,.is_thread=true};
struct nas_task *nas_current_task=&leader;
struct nas_task *nas_task_by_pid(uint64_t pid) {
    return pid==1 ? &leader : pid==2 ? &thread : NULL;
}
int nas_vfs_mount_view_snapshot(const struct nas_vfs_mount_view *view,
                               unsigned ordinal,struct nas_vfs_mount_snapshot *out) {
    if(view)assert(view==&target_view);
    if(ordinal==0) {
        *out=(struct nas_vfs_mount_snapshot){.source="disk",.fstype="ext4",
            .root="/",.target="/",.mount_id=8,.parent_id=8,.device=8,.permanent=true};
    } else if(ordinal==1 && !remove_child && !view) {
        /* Include a name with whitespace and 12-bit major/20-bit minor. */
        *out=(struct nas_vfs_mount_snapshot){.source="sandbox~tmp",.fstype="tmpfs",
            .root="/sub tree\\dir",.target="/run/p a\\th",.mount_id=43,.parent_id=8,
            .device=0x120029U,.read_only=true,.super_read_only=true,
            .private_restrictions=NAS_VFS_MOUNT_NOSUID|NAS_VFS_MOUNT_NODEV};
    } else return -ENOENT;
    return 0;
}
int main(void) {
    static const char root[]="8 8 0:8 / / rw - ext4 disk rw\n";
    static const char all[]="8 8 0:8 / / rw - ext4 disk rw\n"
        "43 8 512:297 /sub\\040tree\\134dir /run/p\\040a\\134th ro,nosuid,nodev - tmpfs sandbox~tmp ro\n";
    uint8_t output[256]={0};
    unsigned total=0;
    for(;;) {
        int64_t n=proc_mountinfo_read(NULL,total,output+total,3);
        assert(n>=0 && n<=3 && total+(unsigned)n<sizeof(output));
        if(!n)break;
        total+=(unsigned)n;
    }
    assert(total==sizeof(all)-1U && !memcmp(output,all,total));
    thread.mount_view=&target_view;
    int64_t n=proc_task_mount_table_read(NAS_PROC_PID_MOUNTINFO,&thread,0,
                                       output,sizeof(output));
    assert(n==sizeof(root)-1U && !memcmp(output,root,(size_t)n));
    n=proc_task_mount_table_read(NAS_PROC_PID_MOUNTINFO,&leader,0,
                                 output,sizeof(output));
    assert(n==sizeof(all)-1U && !memcmp(output,all,(size_t)n));
    static const char mounts[]="disk / ext4 rw 0 0\n";
    n=proc_task_mount_table_read(NAS_PROC_MOUNTS,&thread,0,output,sizeof(output));
    assert(n==sizeof(mounts)-1U && !memcmp(output,mounts,(size_t)n));
    static const char mounts_all[]="disk / ext4 rw 0 0\n"
        "sandbox~tmp /run/p\\040a\\134th tmpfs ro,nosuid,nodev 0 0\n";
    n=proc_task_mount_table_read(NAS_PROC_MOUNTS,&leader,0,output,sizeof(output));
    assert(n==sizeof(mounts_all)-1U && !memcmp(output,mounts_all,(size_t)n));

    thread.state=NAS_TASK_ZOMBIE;
    assert(proc_task_mount_table_read(NAS_PROC_PID_MOUNTINFO,&thread,0,
                                      output,sizeof(output))==-ENOENT);
    thread.state=NAS_TASK_READY;
    leader.state=NAS_TASK_ZOMBIE;
    leader.group_exit_pending=true;
    assert(proc_task_mount_table_read(NAS_PROC_PID_MOUNTINFO,&leader,0,
                                      output,sizeof(output))==sizeof(all)-1U);
    leader.state=NAS_TASK_RUNNING;
    leader.group_exit_pending=false;
    remove_child=true;
    assert(proc_mountinfo_read(NULL,0,output,sizeof(output))==sizeof(root)-1U);
    assert(!memcmp(output,root,sizeof(root)-1U));
    assert(proc_mountinfo_read(NULL,200,output,0)==0);
    struct nas_proc_node node, decoded;
    assert(nas_proc_lookup("/proc/self/mountinfo",&node));
    assert(node.pid==1 && node.kind==NAS_PROC_PID_MOUNTINFO);
    assert(nas_proc_node_from_ino(nas_proc_ino(node),&decoded));
    assert(decoded.pid==node.pid && decoded.kind==node.kind);
    assert(nas_proc_lookup("/proc/1/task/2/mountinfo",&node));
    assert(nas_proc_node_from_ino(nas_proc_ino(node),&decoded));
    assert(decoded.pid==2 && decoded.tgid==1 && decoded.kind==node.kind);
    assert(!nas_proc_lookup("/proc/17/mountinfo",&node));
    assert(!nas_proc_lookup("/proc/mountinfo",&node));
    puts("PROC_MOUNTINFO_WIRE_CONTRACT_PASS");
}

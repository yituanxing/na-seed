/* Exercise the real procfs mountinfo wire formatter over a VFS snapshot. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/procfs.c"

static bool remove_child;
static struct nas_task leader={.pid=1,.tgid=1,.state=NAS_TASK_RUNNING};
static struct nas_task thread={.pid=2,.tgid=1,.state=NAS_TASK_READY,.is_thread=true};
struct nas_task *nas_current_task=&leader;
struct nas_task *nas_task_by_pid(uint64_t pid) {
    return pid==1 ? &leader : pid==2 ? &thread : NULL;
}
int nas_vfs_mount_snapshot(unsigned ordinal,struct nas_vfs_mount_snapshot *out) {
    if(ordinal==0) {
        *out=(struct nas_vfs_mount_snapshot){.source="disk",.fstype="ext4",
            .target="/",.mount_id=8,.parent_id=8,.device=8,.permanent=true};
    } else if(ordinal==1 && !remove_child) {
        /* Include a name with whitespace and 12-bit major/20-bit minor. */
        *out=(struct nas_vfs_mount_snapshot){.source="sandbox~tmp",.fstype="tmpfs",
            .target="/run/p a\\th",.mount_id=43,.parent_id=8,
            .device=0x120029U,.read_only=true,.super_read_only=true};
    } else return -ENOENT;
    return 0;
}
int main(void) {
    static const char root[]="8 8 0:8 / / rw - ext4 disk rw\n";
    static const char all[]="8 8 0:8 / / rw - ext4 disk rw\n"
        "43 8 512:297 / /run/p\\040a\\134th ro - tmpfs sandbox~tmp ro\n";
    uint8_t output[256]={0};
    unsigned total=0;
    for(;;) {
        int64_t n=proc_mountinfo_read(total,output+total,3);
        assert(n>=0 && n<=3 && total+(unsigned)n<sizeof(output));
        if(!n)break;
        total+=(unsigned)n;
    }
    assert(total==sizeof(all)-1U && !memcmp(output,all,total));
    remove_child=true;
    assert(proc_mountinfo_read(0,output,sizeof(output))==sizeof(root)-1U);
    assert(!memcmp(output,root,sizeof(root)-1U));
    assert(proc_mountinfo_read(200,output,0)==0);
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

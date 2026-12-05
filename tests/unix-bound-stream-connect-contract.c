/* Exercise real AF_UNIX stream state and name ownership under isolated
 * File/VFS/pipe fixtures. The native Linux/QEMU probe checks the ABI. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/fs/unix_socket.c"

struct nas_open_file nas_open_files[NAS_OPEN_FILE_LIMIT];
static struct nas_task task;
struct nas_task *nas_current_task=&task;
static struct nas_file_ops unix_ops;
static unsigned active_allocs,path_releases,pipe_pairs;
static int pipe_failure;

const struct nas_file_ops *nas_fs_ops_for_kind(uint8_t kind) {
    assert(kind==FD_SOCKET);
    return &unix_ops;
}
void *nas_heap_calloc(size_t count,size_t size) {
    void *p=calloc(count,size);
    if(p)++active_allocs;
    return p;
}
bool nas_heap_free(void *p) {
    assert(p && active_allocs);
    --active_allocs;
    free(p);
    return true;
}
int nas_pipe_create_socketpair(unsigned slot,unsigned peer) {
    assert(slot!=peer && nas_open_files[slot].refcount &&
           !nas_open_files[peer].refcount);
    if(pipe_failure)return pipe_failure;
    ++pipe_pairs;
    return 0;
}
void nas_fs_drop_kernel_description(unsigned slot) {
    assert(nas_open_files[slot].refcount==1);
    nas_unix_socket_release(slot);
    nas_open_files[slot]=(struct nas_open_file){0};
}
int nas_vfs_mknod_child(const struct nas_vfs_path *parent,const char *leaf,
                       uint64_t mode,struct nas_vfs_path *owned) {
    assert(parent->dentry && (mode&0170000U)==0140000U);
    const uintptr_t identity=leaf[0]=='s'?201U:202U;
    *owned=(struct nas_vfs_path){.dentry=(void *)identity};
    return 0;
}
int nas_vfs_path_node(const struct nas_vfs_path *path,struct nas_fs_node *out) {
    if(!path || !path->dentry)return -ENOENT;
    *out=(struct nas_fs_node){.ino=(uint64_t)(uintptr_t)path->dentry,.mode=0140777U};
    return 0;
}
int nas_vfs_path_put(struct nas_vfs_path *path) {
    assert(path->dentry);
    ++path_releases;
    *path=(struct nas_vfs_path){0};
    return 0;
}
void nas_print(const char *msg) {
    fprintf(stderr,"panic: %s\n",msg);
}
_Noreturn void nas_arch_halt(void) {
    abort();
}
static void open_client(unsigned slot) {
    nas_open_files[slot]=(struct nas_open_file){.refcount=1,.ops=&unix_ops};
    assert(nas_unix_socket_init(slot)==0);
}
static void expect_name(unsigned slot,bool peer,const void *name,unsigned len) {
    uint8_t buf[108];
    assert(nas_unix_socket_name(slot,peer,buf)==len);
    assert(!memcmp(buf,name,len));
}
int main(void) {
    const uint8_t label[]={0,'s','d','-','b','u','s',0,'x'};
    const uint8_t target_abstract[]={0,'t','a','r','g','e','t'};
    const uint8_t missing[]={0,'n','o','t','h','e','r','e'};
    const char pathname[]="/tmp/test-listen";
    const char source[]="/tmp/test-source";
    const struct nas_vfs_path parent={.dentry=(void *)(uintptr_t)10U};
    const struct nas_vfs_path destination={.dentry=(void *)(uintptr_t)201U};
    uint32_t cred[3];
    unsigned accepted=0;
    assert(nas_unix_socket_connect(3,&destination)==-EBADF);
    open_client(0);
    assert(nas_unix_socket_bind(0,&parent,"server",0777U,pathname)==0);
    task.tgid=400;
    task.credentials.euid=51;task.credentials.egid=52;
    assert(nas_unix_socket_listen(0,1)==0);
    open_client(1);
    assert(nas_unix_socket_bind_abstract(1,label,sizeof(label))==0);
    assert(nas_unix_socket_connect_abstract(1,missing,sizeof(missing))==-ECONNREFUSED);
    pipe_failure=-ENOMEM;
    assert(nas_unix_socket_connect(1,&destination)==-ENOMEM);
    assert(active_allocs==2 && pipe_pairs==0);
    assert(!nas_unix_socket_connected(1) && !nas_unix_socket_readable(0));
    expect_name(1,false,label,sizeof(label));
    pipe_failure=0;
    task.tgid=500;
    task.credentials.euid=61;task.credentials.egid=62;
    assert(nas_unix_socket_connect(1,&destination)==0);
    assert(nas_unix_socket_connected(1) && nas_unix_socket_readable(0));
    assert(nas_unix_socket_connect(1,&destination)==-EISCONN);
    assert(nas_unix_socket_connect_abstract(1,target_abstract,
                                           sizeof(target_abstract))==-EISCONN);
    assert(nas_unix_socket_connect(0,&destination)==-EINVAL);
    assert(nas_unix_socket_accept(0,&accepted)==0);
    assert(nas_unix_socket_accept(0,&accepted)==-EAGAIN && pipe_pairs==1);
    expect_name(1,false,label,sizeof(label));
    expect_name(1,true,pathname,sizeof(pathname));
    expect_name(accepted,false,pathname,sizeof(pathname));
    expect_name(accepted,true,label,sizeof(label));
    assert(!nas_unix_socket_peercred(accepted,cred) &&
           cred[0]==500 && cred[1]==61 && cred[2]==62);
    assert(!nas_unix_socket_peercred(1,cred) &&
           cred[0]==400 && cred[1]==51 && cred[2]==52);
    open_client(3);
    assert(nas_unix_socket_bind_abstract(3,label,sizeof(label))==-EADDRINUSE);
    nas_fs_drop_kernel_description(1);
    expect_name(accepted,true,label,sizeof(label)); /* snapshot held by accepted */
    assert(nas_unix_socket_bind_abstract(3,label,sizeof(label))==0);
    nas_fs_drop_kernel_description(accepted);
    nas_fs_drop_kernel_description(3);
    nas_fs_drop_kernel_description(0);
    assert(path_releases==1 && active_allocs==0);

    open_client(0);open_client(1);
    assert(nas_unix_socket_bind_abstract(0,target_abstract,sizeof(target_abstract))==0);
    assert(nas_unix_socket_listen(0,1)==0);
    assert(nas_unix_socket_bind(1,&parent,"client",0777U,source)==0);
    assert(nas_unix_socket_connect_abstract(1,target_abstract,
                                           sizeof(target_abstract))==0);
    assert(nas_unix_socket_accept(0,&accepted)==0);
    expect_name(accepted,true,source,sizeof(source));
    expect_name(1,false,source,sizeof(source));
    expect_name(1,true,target_abstract,sizeof(target_abstract));
    nas_fs_drop_kernel_description(1);
    nas_fs_drop_kernel_description(accepted);
    nas_fs_drop_kernel_description(0);
    assert(path_releases==2 && active_allocs==0 && pipe_pairs==2);
    puts("UNIX_BOUND_STREAM_CONNECT_CONTRACT_PASS");
    return 0;
}

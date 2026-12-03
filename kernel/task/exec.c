#include <stdint.h>
#include "../arch/abi.h"
#include <stdbool.h>
#include "../errno.h"
#include "../fs/lookup.h"
#include "../fs/path_request.h"
#include "../fs/vfs.h"
#ifdef NAS_ENABLE_M253_NONROOT_DAC
#include "../fs/dac.h"
#endif
#include "../tmpfs.h"
#include "../task.h"
#include "../fd.h"
#include "../arch/arch.h"
#include "../arch/mmu.h"
#include "../mm/usercopy.h"
#include "../fs/syscall.h"
#include "../fs/io.h"
#include "../drivers/serial.h"
#include "../panic.h"
#include "elf.h"
#include "elf_segments.h"
#include "user_stack.h"
#include "../lib/string.h"
#include "exec.h"
#include "../time/clock.h"
#include "process.h"
#include "capability.h"
#include "rusage.h"
#include "signal.h"
#include "ptrace.h"
#include "sched.h"
#define TASK (*nas_current_task)
#define loaded_phdr TASK.loaded_phdr
#define loaded_phnum TASK.loaded_phnum
#define loaded_main_entry TASK.loaded_main_entry
#define loaded_interp_base TASK.loaded_interp_base
#define thread_clear_tid TASK.thread_clear_tid

/* Boot/exec program-name comparison. FD path matching lives in fs/syscall.c. */
/* Snapshot all user pointers before changing the selected MM. ELF bytes
 * come from the VFS-owned filesystem and are explicitly pinned during
 * staging, whether their backing is CPIO, RAM or persistent BlockDevice.
 * The transaction commits only after user ELF/stack construction succeeds. */
/* Real upstream Kbuild passes hundreds of C source paths to native sed.
 * Linux's 64-argv cap was our own artificial limit, not a Kbuild error.
 * Keep a bounded 512-KiB aggregate pool (within the existing 1-MiB
 * initial mapped user stack), NOT 2048 fixed 8-KiB strings in BSS.
 * This is an interim documented capacity, not full Linux ARG_MAX. */
#define EXEC_STRING_MAX 8192
#define EXEC_POOL_BYTES (512U * 1024U)
static struct exec_snapshot {
    /* Linux AT_EXECFN preserves the complete original user pathname, not
     * the 256-byte textual display projection of the resolved VFS Path. */
    char filename[NAS_VFS_WALK_PATH_LIMIT];
    char strings[EXEC_POOL_BYTES];
    unsigned used;
    const char *argv[NAS_ARGV_MAX];
    const char *envp[NAS_ENV_MAX];
    unsigned argc, envc;
    /* #! interpreter and its single optional argument survive user CR3
     * replacement; never retain pointers into a CPIO line buffer. */
    char shebang_path[256], shebang_arg[256];
} pending_exec;

#ifdef NAS_ENABLE_M253_NONROOT_DAC
/* All staged executable sources still require the caller's real VFS DAC
 * execute permission. Set-ID ELF images on the physical, POSIX-metadata
 * ext4 root are admitted for a kernel-owned, transactional credential
 * transition at exec commit. Other provider/mount set-ID policies are not
 * implemented (notably tmpfs MS_NOSUID), so they remain fail-closed.
 * Dynamic PT_INTERP loaders are never privilege-transition sources. */
static int exec_check_dac(const struct nas_fs_node *node,
                          struct nas_fs_node *validated,
                          bool dynamic_loader) {
    struct nas_fs_node fresh={0};
    int rc=nas_vfs_getattr(node,&fresh);
    if(rc)return rc;
    if(nas_dac_nonroot() && (fresh.mode&06000U)) {
        if(dynamic_loader || !node->mount || !node->filesystem ||
           !node->filesystem->exec_source_label ||
           strcmp(node->filesystem->exec_source_label,"lwext4") ||
           TASK.ptrace_tracer_pid)
            return -EPERM;
    }
    rc=nas_dac_mode(node,NAS_DAC_SEARCH);
    if(!rc && validated)*validated=fresh;
    return rc;
}
#endif

/* Exec's pathname is resolved against an independently pinned cwd/dirfd
 * Dentry, never against a transient canonical string or an old directory
 * name. Acquire the independent inode lease WHILE the source Path is alive:
 * the ELF reader must not use a borrowed inode during image staging. */
static int exec_lookup_request(const struct nas_fs_path_request *request,
                               struct nas_fs_node *node,
                               char display[256]) {
    struct nas_vfs_path path={0};
    int rc=nas_fs_lookup_path_at(request->start.dentry?&request->start:NULL,
                                 request->root.dentry?&request->root:NULL,
                                 request->pathname,true,&path);
    if(!rc)rc=nas_vfs_path_node(&path,node);
    if(!rc && display) {
        int printable=nas_vfs_path_string(&path,display);
        if(printable==-ENAMETOOLONG || printable==-ENOENT) {
            /* The inode is usable even when an ancestor was renamed into
             * an overlong path. This short string is only exec diagnostics
             * and task comm; preserve full AT_EXECFN in pending_exec. */
            const char *tail=strrchr(request->pathname,'/');
            tail=(tail && tail[1]) ? tail+1 : request->pathname;
            size_t len=strlen(tail);
            if(len>=256) {tail+=len-255;len=255;}
            memcpy(display,tail,len);
            display[len]=0;
        } else rc=printable;
    }
    if(!rc)rc=nas_vfs_node_pin(node);
    if(path.dentry && nas_vfs_path_put(&path))
        nas_fail("exec source Path reference corrupted");
    return rc;
}
static int exec_lookup_kernel_absolute(const char *pathname,
                                       struct nas_fs_node *node,
                                       char display[256]) {
    struct nas_fs_path_request request;
    int rc=nas_fs_kernel_path_begin((uint64_t)-100,pathname,&request);
    if(rc)return rc;
    rc=exec_lookup_request(&request,node,display);
    nas_fs_path_end(&request);
    return rc;
}

/* The executable source is owned by its filesystem, not by an ISA-
 * specific ELF loader. Immutable CPIO stays zero-copy, writable tmpfs is
 * read through the same sparse inode API as normal file descriptors. */
static bool vfs_elf_read(const void *context, uint64_t offset,
                         uint8_t *destination, uint64_t length) {
    const struct nas_fs_node *node = context;
    return nas_vfs_read_at(node, offset, destination, length) == (int64_t)length;
}
static struct elf_image elf_from_fs_node(const struct nas_fs_node *node) {
    struct elf_image image = {.data = node->data, .size = node->size};
    if (!node->data) {
        image.read_at = vfs_elf_read;
        image.context = node;
    }
    return image;
}
/* Exec owns source inode+mount references across the entire staged MM
 * transaction, independently of the user process's old address space.
 * A borrowed namei snapshot alone cannot guarantee that a file's storage
 * stays alive if the backend becomes reclaimable; File/open uses the SAME
 * VFS inode leases. This introduces no second filename-based exec path. */
static void exec_drop_image_sources(const struct nas_fs_node *source,
                                    const struct nas_fs_node *interpreter) {
    if(interpreter && nas_vfs_node_unpin(interpreter))
        nas_fail("exec interpreter VFS inode reference corrupted");
    if(source && nas_vfs_node_unpin(source))
        nas_fail("exec image VFS inode reference corrupted");
}

/* Linux binfmt_script: interpret a bounded CPIO #! line as an ELF
 * interpreter plus one optional argument. The script itself is NOT mapped
 * as ELF and argv[0] of the original caller is replaced by the interpreter.
 * No recursive shebangs or Linux-binfmt registrations are pretended.
 */
static int read_shebang(const struct elf_image *image,
                        char interpreter[256], char option[256]) {
    uint8_t line[256];
    if (!image || image->size < 3) return -ENOEXEC;
    uint64_t nread = image->size < sizeof(line) ? image->size : sizeof(line);
    if (!nas_elf_image_read(image, 0, line, nread) ||
        line[0] != '#' || line[1] != '!') return -ENOEXEC;
    unsigned end = 2;
    while (end < image->size && end < 256 &&
           line[end] != '\n' && line[end] != 0)
        end++;
    /* Reject a truncated first line rather than guessing an interpreter. */
    if (end == 256 || end == image->size || line[end] == 0)
        return -ENOEXEC;
    unsigned i = 2;
    while (i < end && (line[i] == ' ' || line[i] == '\t'))
        i++;
    unsigned start = i;
    while (i < end && line[i] != ' ' && line[i] != '\t' &&
           line[i] != '\r')
        i++;
    if (i == start || line[start] != '/') return -ENOEXEC;
    unsigned n = i - start;
    for (unsigned j = 0; j < n; j++)
        interpreter[j] = (char)line[start + j];
    interpreter[n] = 0;
    while (i < end && (line[i] == ' ' || line[i] == '\t'))
        i++;
    start = i;
    while (end > start && (line[end - 1] == ' ' ||
                            line[end - 1] == '\t' ||
                            line[end - 1] == '\r'))
        end--;
    n = end - start;
    for (unsigned j = 0; j < n; j++)
        option[j] = (char)line[start + j];
    option[n] = 0;
    return 0;
}
static uint64_t shebang_rewrite_args(void) {
    /* argv[0] is replaced, not appended. Preserve argv[1..] and envp. */
    const bool option = pending_exec.shebang_arg[0] != 0;
    unsigned original = pending_exec.argc;
    if (original + 1 + (option ? 1U : 0U) > NAS_ARGV_MAX)
        return (uint64_t)-E2BIG;
    /* Shift pointers in place; do not allocate 2048 pointers on the
     * privileged kernel stack just to rewrite a #! exec argument vector. */
    unsigned shift = 1U + (option ? 1U : 0U);
    for (unsigned i = original; i > 1U;) {
        --i;
        pending_exec.argv[i + shift] = pending_exec.argv[i];
    }
    pending_exec.argv[0] = pending_exec.shebang_path;
    if (option) pending_exec.argv[1] = pending_exec.shebang_arg;
    pending_exec.argv[shift] = pending_exec.filename;
    pending_exec.argc = original + shift;
    return 0;
}

static uint64_t copy_exec_string(uint64_t addr, const char **result) {
    if (addr >= USER_LIMIT) return (uint64_t)-EFAULT;
    unsigned start = pending_exec.used;
    if (start >= EXEC_POOL_BYTES) return (uint64_t)-E2BIG;
    unsigned max = EXEC_POOL_BYTES - start;
    if (max > EXEC_STRING_MAX) max = EXEC_STRING_MAX;
    char *dst = pending_exec.strings + start;
    /* All user strings, including exec arguments, use the same VMA-aware
     * copy path.  It faults in legitimate lazy pages, never assumes adjacent
     * VA pages are physically adjacent, and stops at the first NUL. */
    int rc=nas_user_read_cstr(addr,dst,max);
    if(rc==-ENAMETOOLONG) {
        nas_print("[EXEC ARG LIMIT] single string over 8191 bytes or total exec strings over 512 KiB\n");
        return (uint64_t)-E2BIG;
    }
    if(rc)return (uint64_t)(int64_t)rc;
    pending_exec.used=start+(unsigned)strlen(dst)+1;
    *result=dst;
    return 0;
}
static uint64_t copy_exec_vector(uint64_t user_array, bool environment) {
    unsigned limit = environment ? NAS_ENV_MAX : NAS_ARGV_MAX;
    if (!user_array) {
        if (!environment) {
            pending_exec.strings[0] = 0;
            pending_exec.used = 1;
            pending_exec.argv[0] = pending_exec.strings;
            pending_exec.argc = 1;
        } else pending_exec.envc = 0;
        return 0;
    }
    for (unsigned i = 0; i <= limit; i++) {
        uint64_t value;
        if (user_array >= USER_LIMIT ||
            i > (USER_LIMIT - user_array) / 8 ||
            !nas_user_read_u64(user_array + i * 8, &value))
            return (uint64_t)-EFAULT;
        if (!value) {
            if (environment) pending_exec.envc = i;
            else {
                pending_exec.argc = i;
                if (!i) {
                    if (pending_exec.used >= EXEC_POOL_BYTES) return (uint64_t)-E2BIG;
                    pending_exec.strings[pending_exec.used] = 0;
                    pending_exec.argv[0] = pending_exec.strings + pending_exec.used++;
                    pending_exec.argc = 1;
                }
            }
            return 0;
        }
        if (i == limit) {
            nas_print("[EXEC ARG LIMIT] ");
            nas_print(environment ? "environment count=" : "argv count=");
            nas_dec(limit);
            nas_print("\n");
            return (uint64_t)-E2BIG;
        }
        const char *stored = 0;
        uint64_t ret = copy_exec_string(value, &stored);
        if ((int64_t)ret < 0) return ret;
        if (environment) pending_exec.envp[i] = stored;
        else pending_exec.argv[i] = stored;
    }
    return (uint64_t)-E2BIG;
}
uint64_t nas_task_execve(uint64_t pathname, uint64_t argv, uint64_t envp,
                          uint64_t *syscall_frame) {
    uint64_t result;
    struct nas_fs_node app={0},loader={0};
    bool app_pinned=false,interpreter_pinned=false;
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    /* Never mutate the live old Task on a failing or rolled-back execve. */
    struct nas_fs_node executable_cred_source={0};
    struct nas_credentials staged_credentials=TASK.credentials;
#endif
    struct nas_fs_path_request request;
    int err=nas_fs_user_path_begin((uint64_t)-100,pathname,&request);
    if(err)return (uint64_t)(int64_t)err;
    char actual[256];
    err=exec_lookup_request(&request,&app,actual);
    /* Linux AT_EXECFN and binfmt_script retain the ORIGINAL execve()
     * pathname, even when namei follows /bin/cat -> /bin/busybox for the
     * image inode. A renamed cwd/dirfd is resolved by the owned Path, but
     * it must never rewrite userspace's argv/AT_EXECFN spelling. */
    if(!err)memcpy(pending_exec.filename,request.pathname,
                   strlen(request.pathname)+1);
    nas_fs_path_end(&request);
    if(err)return (uint64_t)(int64_t)err;
    app_pinned=true;
    if((app.mode&0170000U)!=0100000U || !(app.mode&0111U)) {
        result=(uint64_t)-EACCES;goto exec_fail;
    }
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    err=exec_check_dac(&app,&executable_cred_source,false);
    if(err) {result=(uint64_t)(int64_t)err;goto exec_fail;}
#endif
    struct elf_image main_img=elf_from_fs_node(&app);
#ifdef NASEED_SYSCALL_TRACE
    static unsigned exec_images_logged;
    if (exec_images_logged++ < 16) {
        nas_print("[EXEC IMAGE] path="); nas_print(actual);
        nas_print(" bytes="); nas_hex(main_img.size);
        nas_print(" mode="); nas_hex(app.mode);
        nas_print("\n");
    }
#endif
    uint8_t magic[4] = {0};
    uint64_t available = main_img.size < sizeof(magic) ?
                         main_img.size : sizeof(magic);
    if (!nas_elf_image_read(&main_img, 0, magic, available)) {
        result=(uint64_t)-ENOEXEC;goto exec_fail;
    }
    bool scripted=false;
    if(main_img.size>=2 && magic[0]=='#' && magic[1]=='!') {
        err=read_shebang(&main_img,pending_exec.shebang_path,
                         pending_exec.shebang_arg);
        if(err) {
            result=(uint64_t)(int64_t)err;goto exec_fail;
        }
        char resolved_interpreter[256];
        struct nas_fs_node bin;
        err=exec_lookup_kernel_absolute(pending_exec.shebang_path,
                                        &bin,resolved_interpreter);
        if(err) {
            result=(uint64_t)(int64_t)err;goto exec_fail;
        }
        if((bin.mode&0170000U)!=0100000U || !(bin.mode&0111U)) {
            exec_drop_image_sources(&bin,NULL);
            result=(uint64_t)-EACCES;goto exec_fail;
        }
#ifdef NAS_ENABLE_M253_NONROOT_DAC
        err=exec_check_dac(&bin,&executable_cred_source,false);
        if(err) {
            exec_drop_image_sources(&bin,NULL);
            result=(uint64_t)(int64_t)err;goto exec_fail;
        }
#endif
        /* Interpreter has its OWN inode lease; retire the script source
         * only AFTER acquiring it, never stage borrowed binfmt data. */
        exec_drop_image_sources(&app,NULL);
        app=bin;
        main_img=elf_from_fs_node(&app);
        unsigned n=0;
        do { actual[n]=resolved_interpreter[n]; }
        while(resolved_interpreter[n++]);
        scripted=true;
    }
    if(main_img.size<sizeof(struct elf_hdr) ||
       !nas_elf_image_read(&main_img, 0, magic, sizeof(magic)) ||
       magic[0]!=0x7f || magic[1]!='E' ||
       magic[2]!='L' || magic[3]!='F') {
        result=(uint64_t)-ENOEXEC;goto exec_fail;
    }
    /* Do not consult main_img.data after exec: a sparse tmpfs ELF has no
     * contiguous base pointer. Keep the validated header in kernel stack
     * storage for the post-exec BusyBox/PIE accounting. */
    struct elf_hdr executable_header;
    if (!nas_elf_image_open(&main_img, NAS_ELF_MACHINE, true, 64,
                            &executable_header)) {
        struct elf_hdr rejected={0};
        nas_print("[ELF HEADER REJECT] "); nas_print(actual);
        if (nas_elf_image_read(&main_img,0,&rejected,sizeof(rejected))) {
            nas_print(" machine="); nas_hex(rejected.machine);
            nas_print(" type="); nas_hex(rejected.type);
            nas_print(" phnum="); nas_hex(rejected.phnum);
            nas_print(" size="); nas_hex(main_img.size);
        }
        nas_print("\n");
        result=(uint64_t)-ENOEXEC;goto exec_fail;
    }
    char loader_path[256], requested_loader[256];
    struct elf_image interp_img={0};
    const struct elf_image *interp=0;
    bool has_loader=false;
    if (!nas_elf_interpreter_path(&main_img,NAS_ELF_MACHINE,
                                  requested_loader,sizeof(requested_loader),
                                  &has_loader)) {
        result=(uint64_t)-ENOEXEC;goto exec_fail;
    }
    if (has_loader) {
        err=exec_lookup_kernel_absolute(requested_loader,&loader,loader_path);
        if (err) {
            result=(uint64_t)(int64_t)err;goto exec_fail;
        }
        interpreter_pinned=true;
        if ((loader.mode&0170000U)!=0100000U ||
            !(loader.mode&0111U)) {
            result=(uint64_t)-EACCES;goto exec_fail;
        }
#ifdef NAS_ENABLE_M253_NONROOT_DAC
        err=exec_check_dac(&loader,NULL,true);
        if(err) {result=(uint64_t)(int64_t)err;goto exec_fail;}
#endif
        interp_img=elf_from_fs_node(&loader);
        interp=&interp_img;
    }
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    /* Linux scripts do not grant privilege from their own set-ID bits.
     * The final ELF source owns this stage's credentials. A real root-owned
     * setuid helper may regain ONLY NaSeed's implemented capability subset;
     * saved IDs are copied from the post-transition effective IDs as Linux
     * execve requires. No file-capability xattrs are granted or fabricated. */
    if(!scripted && (executable_cred_source.mode&06000U)) {
        if(executable_cred_source.mode&04000U) {
            const bool raise_root=staged_credentials.euid!=0 &&
                                  executable_cred_source.uid==0;
            nas_cred_effective_uid(&staged_credentials,
                                   executable_cred_source.uid);
            if(raise_root) {
                staged_credentials.cap_initialized=true;
                staged_credentials.cap_effective=NAS_CAP_SUPPORTED;
                staged_credentials.cap_permitted=NAS_CAP_SUPPORTED;
            }
        }
        /* Without group-execute, Linux treats S_ISGID on regular files as
         * a locking bit rather than granting a new effective group. */
        if((executable_cred_source.mode&02000U) &&
           (executable_cred_source.mode&0010U))
            staged_credentials.egid=staged_credentials.fsgid=
                executable_cred_source.gid;
    }
    staged_credentials.fsuid=staged_credentials.euid;
    staged_credentials.fsgid=staged_credentials.egid;
    staged_credentials.suid=staged_credentials.euid;
    staged_credentials.sgid=staged_credentials.egid;
    nas_cap_exec_reset(&staged_credentials);
#endif
    /* Reset the compact pool on EVERY new exec, including retry after
     * failed syscall; do not retain stale pointers from prior attempts. */
    pending_exec.used = 0;
    pending_exec.argc = pending_exec.envc = 0;
    result = copy_exec_vector(argv, false);
    if ((int64_t)result < 0)goto exec_fail;
    result = copy_exec_vector(envp, true);
    if ((int64_t)result < 0)goto exec_fail;
    if (scripted) {
        result = shebang_rewrite_args();
        if ((int64_t)result < 0)goto exec_fail;
    }
    /* Both the main executable and dynamic loader were pinned under
     * their OWN positive Paths BEFORE any ELF header read. No borrowed
     * snapshot survives a filename's Dentry release or a scheduler yield. */
    /* Load and validate the complete new image FIRST. On a failed
     * execve, every existing pthread, FD, robust list and VM must remain
     * untouched; only the successful commit may terminate sibling tasks.
     * The public syscall ABI is identical on all three architectures. */
    struct nas_mm *new_mm=nas_mm_new();
    if (!new_mm) {
        result=(uint64_t)-ENOMEM;goto exec_fail;
    }
    uint64_t new_root=nas_mmu_alloc_root();
    if (!new_root) {
        nas_mm_put(new_mm);
        result=(uint64_t)-ENOMEM;goto exec_fail;
    }
    new_mm->root_phys=new_root;
    struct nas_mm *previous_mm=TASK.mm;
    uint64_t previous_root=previous_mm->root_phys;
    uint64_t old_phdr = loaded_phdr, old_phnum = loaded_phnum;
    uint64_t old_entry = loaded_main_entry, old_interp = loaded_interp_base;
    TASK.mm=new_mm;
    nas_mmu_switch_root(new_root);
    loaded_phdr = loaded_phnum = loaded_main_entry = loaded_interp_base = 0;
    uint64_t entry, sp = 0;
    bool good = nas_elf_load(&main_img, interp,
                             has_loader?requested_loader:NULL,&entry);
#ifdef NASEED_SYSCALL_TRACE
    if (!good) { nas_print("[EXEC REJECT] failed ELF or interpreter load: "); nas_print(actual); nas_print("\n"); }
#endif
    if (good) {
        good=nas_user_stack_map_initial();
#ifdef NASEED_SYSCALL_TRACE
        if (!good) nas_print("[EXEC REJECT] failed user stack map\n");
#endif
    }
    if (good) {
        good=nas_signal_install_trampoline();
#ifdef NASEED_SYSCALL_TRACE
        if (!good) nas_print("[EXEC REJECT] failed signal trampoline\n");
#endif
    }
    if (good) {
        good = nas_build_user_stack(pending_exec.argv, pending_exec.argc,
                                pending_exec.envp, pending_exec.envc,
                                pending_exec.filename,
#ifdef NAS_ENABLE_M253_NONROOT_DAC
                                &staged_credentials,
#else
                                &TASK.credentials,
#endif
                                &sp);
#ifdef NASEED_SYSCALL_TRACE
        if (!good) nas_print("[EXEC REJECT] failed argv/env/auxv stack\n");
#endif
    }
    if (!good) {
        TASK.mm=previous_mm;
        nas_mmu_switch_root(previous_root);
        nas_mm_put(new_mm);
        loaded_phdr = old_phdr;
        loaded_phnum = old_phnum;
        loaded_main_entry = old_entry;
        loaded_interp_base = old_interp;
        result=(uint64_t)-ENOEXEC;goto exec_fail;
    }
    /* The ELF and all stack bytes are now owned by new_mm, not by the
     * underlying filesystem. Drop these independent source references
     * before quiescing sibling threads and committing the new process. */
    exec_drop_image_sources(&app,interpreter_pinned?&loader:NULL);
    app_pinned=false;
    interpreter_pinned=false;
    /* Image validated: unwind every other thread against OLD mappings
     * before freeing the former root. This also marks abandoned robust
     * mutexes OWNER_DIED and clears their child TIDs in the right VM.
     * The new root is kept intact through this temporary switch. */
    uint64_t committed_root = TASK.mm->root_phys;
    struct nas_task *exec_thread = nas_current_task;
    struct nas_task *old_leader = exec_thread->group_leader;
    uint64_t inherited_tgid=old_leader->tgid;
    bool worker_exec=exec_thread!=old_leader;
    TASK.mm=previous_mm;
    nas_mmu_switch_root(previous_root);
    nas_process_exec_quiesce_siblings();
    TASK.mm=new_mm;
    nas_mmu_switch_root(committed_root);

    /* exec from CLONE_THREAD must look like the original *process* to
     * parent wait4. Transfer the stable TGID to the surviving task slot,
     * without transferring any MM, FD, FS or signal backing storage from the dead leader.
     * File-description references are NOT duplicated: the old table and
     * the worker both pointed to one CLONE_FILES object. The parent sees
     * one child PID and precisely one eventual SIGCHLD. */
    if(worker_exec) {
        /* execve from a nonleader replaces the process identity, not its
         * measured resource history. Quiescing siblings already charged
         * their CPU into old_leader->exited_thread_cpu_ns. The old leader's
         * own CPU becomes completed-thread CPU; the surviving worker keeps
         * its own per-TID runtime for RUSAGE_THREAD. Previously waited
         * children also remain owned by this Linux process across execve. */
        exec_thread->exited_thread_cpu_ns=nas_rusage_cpu_add(
            exec_thread->exited_thread_cpu_ns,
            nas_rusage_cpu_add(old_leader->cpu_runtime_ns,
                               old_leader->exited_thread_cpu_ns));
        exec_thread->waited_children_cpu_ns=nas_rusage_cpu_add(
            exec_thread->waited_children_cpu_ns,
            old_leader->waited_children_cpu_ns);
        exec_thread->pid=inherited_tgid;
        exec_thread->tgid=inherited_tgid;
        exec_thread->ppid=old_leader->ppid;
        exec_thread->pgid=old_leader->pgid;
        exec_thread->sid=old_leader->sid;
        exec_thread->group_leader=exec_thread;
        exec_thread->is_thread=false;
        exec_thread->group_exit_pending=false;
        exec_thread->vfork_parent_pid=0;
        exec_thread->vfork_child_pid=0;
        exec_thread->vfork_shared_vm=false;
        nas_task_release(old_leader);
        nas_print("[THREAD EXEC] worker adopted original process tgid=");
        nas_dec(inherited_tgid);nas_print("\n");
    } else {
        exec_thread->group_exit_pending=false;
        nas_print("[THREAD EXEC] leader reaped siblings tgid=");
        nas_dec(inherited_tgid);nas_print("\n");
    }
    /* Commit: syscall can no longer return to old userspace RIP or RSP. */
    for (unsigned fd = 0; fd < 64; fd++)
        if (TASK.fds->entries[fd].kind != FD_CLOSED && TASK.fds->entries[fd].cloexec)
            nas_fs_close_fd(fd);
    /* The freshly prepared MM ALREADY owns its ELF, stack and signal
     * VMAs. Never clear them during exec commit; the old MM's policy is
     * released by nas_mm_put(previous_mm) after the root switch. */
    nas_time_timers_drop(); /* POSIX timers never survive execve. */
    TASK.execed = true; /* fork parent may no longer setpgid after exec */
#ifdef NAS_ENABLE_M257_DEBIAN_SHUTDOWN
    /* This is the committed VFS-resolved, upstream ext4 ELF identity, not
     * PR_SET_NAME, argv[0], an untrusted path string or a script wrapper.
     * Keep the original Debian halt command reachable ONLY from the signed
     * physical-root profile. Reset provenance on every successful exec. */
    TASK.m257_original_debian_halt =
        app.filesystem && app.filesystem->exec_source_label &&
        strcmp(app.filesystem->exec_source_label,"lwext4")==0 &&
        strcmp(actual,"/usr/sbin/halt")==0;
#endif
    /* Commit exactly the staged, already AT_SECURE-visible identity.
     * On exec failure or rollback the old Task's complete credentials were
     * untouched. Never infer privilege from an untrusted pathname/argv. */
#ifdef NAS_ENABLE_M253_NONROOT_DAC
    TASK.credentials=staged_credentials;
    if(!scripted && (executable_cred_source.mode&06000U)) {
        nas_print("[EXEC REAL SETID] pid=");nas_dec(TASK.tgid);
        nas_print(" euid=");nas_dec(TASK.credentials.euid);
        nas_print(" egid=");nas_dec(TASK.credentials.egid);
        nas_print(" saved_uid=");nas_dec(TASK.credentials.suid);
        nas_print("\n");
    }
#else
    nas_cap_exec_reset(&TASK.credentials);
#endif
    TASK.signal_frame_active = false;
    TASK.signal_frame_sp = 0;
    TASK.signal_stack_sp=0;
    TASK.signal_stack_size=0;
    TASK.signal_stack_enabled=false;
    TASK.ppoll_mask_active=false;
    TASK.signal_force_deliver=0;
    thread_clear_tid = 0;
    TASK.thread_set_tid=0; /* new image has no pending CHILD_SETTID store */
    TASK.robust_list_head=0; /* exec replaces userspace robust list */
    nas_arch_context_set_tls(&TASK.arch, 0);
    nas_arch_set_user_tls(0); /* fresh musl/glibc TLS initialization */
    /* Linux execve resets caught handlers to default but preserves ignored
     * dispositions, the process signal mask and pending standard signals. */
    for (unsigned i = 1; i < 65; i++) {
        if (TASK.sighand->actions[i][0] == 1) continue; /* SIG_IGN survives exec */
        for (unsigned j = 0; j < 4; j++) TASK.sighand->actions[i][j] = 0;
    }
    /* A vfork child shared its old page table with its suspended parent.
     * Its new ELF root has committed, but that old root remains parent-owned. */
    if (TASK.vfork_shared_vm) nas_process_vfork_release();
    nas_mm_put(previous_mm);
    const char *basename = actual;
    for (const char *p = basename; *p; p++)
        if (*p == '/') basename = p + 1;
    /* A successful exec resets Linux's task comm to the executable name;
     * a failed exec must leave the old name untouched. */
    unsigned name_len=0;
    while(name_len<15 && basename[name_len])name_len++;
    memset(TASK.comm,0,sizeof(TASK.comm));
    memcpy(TASK.comm,basename,name_len);
    /* Exact post-shebang argv, preserved only AFTER successful ELF commit.
     * No pre-commit failure is allowed to mutate inherited /proc/cmdline. */
    nas_task_set_commandline(&TASK,pending_exec.argv,pending_exec.argc);
    if (scripted) {
        nas_print("[EXEC] CPIO #! interpreter: ");
        nas_print(pending_exec.shebang_path); nas_print("\n");
    }
    nas_print("[EXEC] replaced process with ");
    nas_print(app.filesystem && app.filesystem->exec_source_label
              ? app.filesystem->exec_source_label : "VFS");
    nas_print(" ELF: ");
    nas_print(pending_exec.filename);
    nas_print("\n");
    if(nas_ptrace_exec_commit(nas_current_task,entry,sp)) {
        /* The ptrace stop parks the original kernel stack; after the
         * tracer resumes, install the committed NEW ELF user image into
         * the live return frame. Never return to the old execve opcode. */
        (void)nas_task_schedule(syscall_frame);
        nas_arch_load_user_frame(nas_current_task,syscall_frame);
        return nas_arch_saved_return(nas_current_task);
    }
    nas_arch_enter_user(entry, sp);
    nas_fail("architecture user-entry returned unexpectedly");
exec_fail:
    /* One cleanup owner for all failed exec attempts, including malformed
     * #!, ELF, argv/env, allocation and mapping rollback. A failed exec
     * leaves the caller's old MM/FDs/threads live and leaks no source File. */
    exec_drop_image_sources(app_pinned?&app:NULL,
                            interpreter_pinned?&loader:NULL);
    return result;
}

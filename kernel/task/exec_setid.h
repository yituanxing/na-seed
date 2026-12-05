#ifndef NASEED_TASK_EXEC_SETID_H
#define NASEED_TASK_EXEC_SETID_H

#include "../fs/vfs.h"
#include "capability.h"

/* The caller holds this exact live source inode. Only the execution view
 * ignores set-ID metadata; stat/chmod still observe the real inode bits. */
static inline uint32_t nas_exec_effective_setid_mode(
        const struct nas_vfs_mount *mount,uint32_t mode) {
    return mount && (mount->private_restrictions&NAS_VFS_MOUNT_NOSUID)
         ? mode&~06000U : mode;
}

#ifdef NAS_ENABLE_M253_NONROOT_DAC
static inline bool nas_exec_stage_identity(struct nas_credentials *cred,
        const struct nas_vfs_mount *mount,uint32_t inode_mode,
        uint32_t uid,uint32_t gid,bool scripted) {
    const uint32_t mode=nas_exec_effective_setid_mode(mount,inode_mode);
    const bool setid=!scripted && (mode&06000U);
    if(setid) {
        if(mode&04000U) {
            const bool raise_root=cred->euid!=0 && uid==0;
            nas_cred_effective_uid(cred,uid);
            if(raise_root) {
                cred->cap_initialized=true;
                cred->cap_effective=NAS_CAP_SUPPORTED;
                cred->cap_permitted=NAS_CAP_SUPPORTED;
            }
        }
        /* S_ISGID without group-execute is not a credential source. */
        if((mode&02000U) && (mode&0010U))
            cred->egid=gid;
    }
    cred->fsuid=cred->suid=cred->euid;
    cred->fsgid=cred->sgid=cred->egid;
    nas_cap_exec_reset(cred);
    return setid;
}

#endif /* NAS_ENABLE_M253_NONROOT_DAC */

#endif

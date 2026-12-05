/* Check the production DRM ioctl's value contract, not a simulated display. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/drm_chrdev.c"

bool nas_user_read_bytes(uint64_t address,uint8_t *dst,uint64_t length) {
    if(!address || !dst)return false;
    memcpy(dst,(const void *)(uintptr_t)address,length);
    return true;
}
bool nas_user_write_bytes(uint64_t address,const uint8_t *src,uint64_t length) {
    if(!address || !src)return false;
    memcpy((void *)(uintptr_t)address,src,length);
    return true;
}
int main(void) {
    const uint64_t ids[]={1,2,3,4,5,6,7,0x10,0x11,0x12,0x13,0x14};
    for(unsigned render=0;render<2;render++) {
        for(unsigned i=0;i<sizeof(ids)/sizeof(ids[0]);i++) {
            struct nas_drm_get_cap req={.capability=ids[i],.value=UINT64_MAX};
            assert(drm_cap((uint64_t)(uintptr_t)&req,render)==0);
            assert(req.capability==ids[i] && req.value!=UINT64_MAX);
            printf("%u %llu %llu\n",render,(unsigned long long)ids[i],
                   (unsigned long long)req.value);
        }
        struct nas_drm_get_cap cursor={.capability=8,.value=0};
        assert(drm_cap((uint64_t)(uintptr_t)&cursor,render)==((uint64_t)-EINVAL));
    }
    assert(drm_cap(0,false)==((uint64_t)-EFAULT));
}

#ifndef NASEED_FS_NETLINK_KOBJECT_H
#define NASEED_FS_NETLINK_KOBJECT_H

#include <stdbool.h>
#include <stdint.h>

/* Kernel-owned NETLINK_KOBJECT_UEVENT (15). A monitor is a real, bound
 * Netlink socket. Kernel uevents may be delivered only for actual device
 * transitions; monitor installation itself never synthesizes a hotplug. */
struct nas_file_ops;
/* Native classic socket program ABI (not eBPF or seccomp). */
#define NAS_KOBJECT_FILTER_LIMIT 512U
struct nas_kobject_filter_insn {
    uint16_t code;
    uint8_t jt,jf;
    uint32_t k;
};
_Static_assert(sizeof(struct nas_kobject_filter_insn)==8,"sock_filter ABI");
/* On success only, the provider takes ownership of the heap copy. */
int nas_netlink_kobject_attach_filter(unsigned slot,
    struct nas_kobject_filter_insn *program,unsigned count);
int nas_netlink_kobject_detach_filter(unsigned slot);
const struct nas_file_ops *nas_netlink_kobject_ops(void);
bool nas_netlink_kobject_is_slot(unsigned slot);
int nas_netlink_kobject_open(unsigned slot,uint32_t owner_pid);
int nas_netlink_kobject_protocol(unsigned slot);
int nas_netlink_kobject_bind(unsigned slot,const uint8_t *address,unsigned length);
int nas_netlink_kobject_getsockname(unsigned slot,uint8_t address[12]);
int nas_netlink_kobject_set_sndbuf(unsigned slot,uint32_t requested);
int nas_netlink_kobject_get_sndbuf(unsigned slot,uint32_t *bytes);
int nas_netlink_kobject_set_rcvbuf(unsigned slot,uint32_t requested);
int nas_netlink_kobject_get_rcvbuf(unsigned slot,uint32_t *bytes);
int nas_netlink_kobject_set_passcred(unsigned slot,bool value);
int nas_netlink_kobject_get_passcred(unsigned slot,bool *value);
int64_t nas_netlink_kobject_sendto(unsigned slot,const uint8_t *bytes,
    unsigned length,const uint8_t *destination,unsigned destination_length);
int nas_netlink_kobject_last_sender(unsigned slot,uint32_t sender[3],
                                   uint32_t *group);
int64_t nas_netlink_kobject_recvmsg(unsigned slot,uint8_t *destination,
    unsigned capacity,unsigned flags,uint8_t source[12],
    uint32_t *source_length,uint32_t *msg_flags);
/* Linux sysfs-triggered KOBJ_ADD/KOBJ_CHANGE/KOBJ_REMOVE on a genuine
 * currently registered input device. No synthetic boot device can enter
 * this publisher: the live input core identity is checked by the owner. */
int nas_netlink_kobject_emit_input(unsigned index,bool event_node,
                                  const char *action);
/* Re-announce a verified, live DRM sysfs device through trusted kernel
 * multicast group 1; the sysfs provider supplies its real bus DEVPATH. */
int nas_netlink_kobject_emit_drm(const char *devpath,bool render,
                                const char *action);
#endif

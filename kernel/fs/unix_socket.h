#ifndef NASEED_FS_UNIX_SOCKET_H
#define NASEED_FS_UNIX_SOCKET_H
#include <stdbool.h>
#include <stdint.h>
#include "vfs.h"
/* In-kernel AF_UNIX SOCK_STREAM endpoint ownership. The actual byte queues
 * are the same refcounted bidirectional pipes used by socketpair(). */
int nas_unix_socket_init(unsigned slot);
int nas_unix_socket_reuseaddr(unsigned slot,bool set,bool value);
int nas_unix_socket_pair_ready(unsigned first,unsigned second);
void nas_unix_socket_release(unsigned slot);
/* Bind through one VFS-owned parent Path; the socket open description keeps
 * the returned positive inode Path until its FINAL close. Display text is
 * a sockaddr snapshot only, never a lookup key. */
int nas_unix_socket_bind(unsigned slot,const struct nas_vfs_path *parent,
                         const char *leaf,uint32_t mode,
                         const char *display_name);
int nas_unix_socket_bind_abstract(unsigned slot,const uint8_t *name,unsigned length);
int nas_unix_socket_connect_abstract(unsigned slot,const uint8_t *name,unsigned length);
int nas_unix_socket_listen(unsigned slot,unsigned backlog);
/* target is a BORROWED positive Path held by the syscall namei owner. */
int nas_unix_socket_connect(unsigned slot,const struct nas_vfs_path *target);
int nas_unix_socket_accept(unsigned slot,unsigned *peer_slot);
bool nas_unix_socket_connected(unsigned slot);
bool nas_unix_socket_listening(unsigned slot);
bool nas_unix_socket_readable(unsigned slot);
unsigned nas_unix_socket_name(unsigned slot,bool peer,uint8_t out[108]);
/* Read-only /proc/net/unix snapshot of an actual live AF_UNIX File slot.
 * The inode matches /proc/<pid>/fd socket:[slot+1] and the refcount is the
 * shared OpenFile owner count; no fabricated registry or socket is added.
 * false means this File slot does not own a live AF_UNIX endpoint. */
struct nas_unix_proc_record {
    uint64_t inode;
    uint32_t references,flags,type,state;
    uint8_t name[109];
    unsigned name_length;
    bool abstract;
};
bool nas_unix_socket_proc_snapshot(unsigned slot,
                                   struct nas_unix_proc_record *out);
/* Linux SO_PEERCRED: connection-time credentials, never the caller's. */
int nas_unix_socket_peercred(unsigned slot,uint32_t credentials[3]);
#define NAS_UNIX_MAX_RIGHTS 12U
/* One in-flight message owns its File pins independently of mutable task
 * FD numbers. prepare reserves the recipient queue before payload I/O can
 * park; commit transfers rights, cancel releases them on every failure. */
struct nas_unix_rights_transfer {
    unsigned sender,receiver,count;
    bool active;
    uint8_t kinds[NAS_UNIX_MAX_RIGHTS];
    uint16_t slots[NAS_UNIX_MAX_RIGHTS];
};
int nas_unix_rights_prepare(unsigned sender,const uint8_t *kinds,
                            const uint16_t *slots,unsigned count,
                            struct nas_unix_rights_transfer *transfer);
void nas_unix_rights_commit(struct nas_unix_rights_transfer *transfer);
void nas_unix_rights_cancel(struct nas_unix_rights_transfer *transfer);
unsigned nas_unix_rights_count(unsigned receiver);
unsigned nas_unix_rights_receive(unsigned receiver,uint8_t *kinds,
                                  uint16_t *slots,unsigned max_count);
#endif

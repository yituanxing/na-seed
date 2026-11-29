#ifndef NASEED_FS_UNIX_RECORD_H
#define NASEED_FS_UNIX_RECORD_H
#include <stdint.h>
#include <stdbool.h>
#include "vfs.h"
/* Real, bounded AF_UNIX SOCK_DGRAM(2)/SOCK_SEQPACKET(5).
 * Distinct FileOps identity keeps stream pipes and record queues separate. */
struct nas_file_ops;
const struct nas_file_ops *nas_unix_record_ops(void);
bool nas_unix_record_is_slot(unsigned slot);
int nas_unix_record_open(unsigned slot,unsigned socket_type);
int nas_unix_record_pair_ready(unsigned first,unsigned second,unsigned socket_type);
int nas_unix_record_type(unsigned slot);
int nas_unix_record_bind(unsigned slot,const struct nas_vfs_path *parent,
                         const char *leaf,uint32_t mode,const char *display);
int nas_unix_record_bind_abstract(unsigned slot,const uint8_t *name,unsigned length);
int nas_unix_record_listen(unsigned slot,unsigned backlog);
int nas_unix_record_connect(unsigned slot,const struct nas_vfs_path *target);
int nas_unix_record_connect_abstract(unsigned slot,const uint8_t *name,unsigned length);
int nas_unix_record_accept(unsigned slot,unsigned *new_slot);
bool nas_unix_record_listening(unsigned slot);
int nas_unix_record_reuseaddr(unsigned slot,bool set,bool value);
int nas_unix_record_passcred(unsigned slot,bool set,bool value);

unsigned nas_unix_record_name(unsigned slot,bool peer,uint8_t out[108]);
int nas_unix_record_peercred(unsigned slot,uint32_t credentials[3]);
int64_t nas_unix_record_send_connected(unsigned slot,const uint8_t *data,unsigned length);
int64_t nas_unix_record_sendto(unsigned slot,const struct nas_vfs_path *target,
                               const uint8_t *abstract_name,unsigned abstract_len,
                               const uint8_t *data,unsigned length);
int64_t nas_unix_record_recvfrom(unsigned slot,uint8_t *data,unsigned cap,
                                 bool peek,uint8_t source[112],
                                 unsigned *source_len,unsigned *original_len,
                                 uint32_t credentials[3]);
#endif

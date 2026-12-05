#ifndef NASEED_FS_EPOLL_H
#define NASEED_FS_EPOLL_H
#include <stdint.h>
#include <stdbool.h>
struct nas_task;
uint64_t nas_epoll_create1(uint64_t flags);
uint64_t nas_epoll_ctl(uint64_t epfd,uint64_t op,uint64_t fd,uint64_t event);
uint64_t nas_epoll_wait(uint64_t epfd,uint64_t events,uint64_t maxevents,uint64_t timeout);
/* Pin the epoll instance once before parking; completion and readiness use
 * the original slot even if a sibling closes/rebinds the integer epfd. */
int nas_epoll_hold_instance(uint64_t epfd,unsigned *slot);
uint64_t nas_epoll_wait_description(unsigned slot,uint64_t events,
                                    uint64_t maxevents,uint64_t timeout);
uint16_t nas_epoll_description_poll(unsigned slot,uint16_t interests);
void nas_epoll_arm_current_task(uint64_t epfd);
bool nas_epoll_task_ready(const struct nas_task *task);
#ifdef NAS_EXPERIMENT_READY_STREAM_LATENCY
bool nas_epoll_task_stream_rx_ready(const struct nas_task *task);
#endif
/* Provider-generated poll wakeup, independent of epoll wait sampling. */
void nas_epoll_notify(unsigned slot,uint16_t events);
void nas_epoll_target_final_close(unsigned slot);
void nas_epoll_release(unsigned slot);
#endif

#ifndef NASEED_FUTEX_WAIT_H
#define NASEED_FUTEX_WAIT_H
#include <stdint.h>
#include <stdbool.h>
struct nas_task;
struct nas_mm;
/* Single-CPU non-PI futex wait ownership. The task retains its MM ref. */
bool nas_futex_wait_arm(struct nas_task *);
void nas_futex_wait_cancel(struct nas_task *);
unsigned nas_futex_wait_wake(struct nas_mm *,uint64_t,unsigned,uint32_t);
unsigned nas_futex_wait_requeue(struct nas_mm *,uint64_t,uint64_t,unsigned);
#ifdef NAS_DIAG_VOID_XFWM_WAIT
void nas_futex_diag_begin(const struct nas_task *,uint64_t,uint32_t);
void nas_futex_diag_status(const struct nas_task *,uint64_t);
void nas_futex_diag_finish(const struct nas_task *,uint64_t);
#endif
#endif

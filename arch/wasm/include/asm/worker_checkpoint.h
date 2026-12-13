/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_WORKER_CHECKPOINT_H
#define _WASM_WORKER_CHECKPOINT_H

#include <linux/atomic.h>
#include <linux/types.h>

struct task_struct;
struct pt_regs;

struct wasm_fast_global_state {
	atomic_t worker_checkpoint;
	atomic_t remote_published;
} __aligned(8);

extern struct wasm_fast_global_state wasm_fast_global_state;

static __always_inline u64 wasm_fast_global_state_read(void)
{
	return READ_ONCE(*(const u64 *)&wasm_fast_global_state);
}

bool wasm_worker_checkpoint_update(struct task_struct *task);
void wasm_worker_checkpoint_wait(void);
void wasm_worker_prepare_user_return(struct pt_regs *regs);

#endif

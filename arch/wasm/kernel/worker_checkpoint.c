// SPDX-License-Identifier: GPL-2.0
#include <linux/irq-entry-common.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <asm/wasm_imports.h>
#include <asm/worker_checkpoint.h>

/*
 * A parked Worker may update its own module metadata without owning a CPU.
 * It must not wait for another participant, run user code or reenter Linux.
 * A separate return barrier keeps provisional participants out of userspace.
 */
bool wasm_worker_checkpoint_update(struct task_struct *task)
{
	int state = wasm_kernel_worker_checkpoint_v2();

	BUG_ON(state < 0 || state > 2);
	if (state == 2)
		set_tsk_thread_flag(task, TIF_WASM_WORKER_BARRIER);
	else
		clear_tsk_thread_flag(task, TIF_WASM_WORKER_BARRIER);
	return state != 0;
}

/* Called only with a logical CPU at a schedulable kernel boundary. */
void wasm_worker_checkpoint_wait(void)
{
	bool irq_was_disabled = irqs_disabled();

	if (irq_was_disabled)
		local_irq_enable();
	for (;;) {
		wasm_worker_checkpoint_update(current);
		if (!test_thread_flag(TIF_WASM_WORKER_BARRIER))
			break;
		/* Fatal signals terminate the task without executing user code. */
		if (fatal_signal_pending(current))
			do_group_exit(SIGKILL);
		schedule_timeout_uninterruptible(1);
	}
	if (irq_was_disabled)
		local_irq_disable();
}

/* Bit 0 = 1 until a host calls worker_checkpoint_hint_v1(0) to opt into
 * active-membership tracking; bits 1..31 count active dynamic Workers. */
struct wasm_fast_global_state wasm_fast_global_state = {
	.worker_checkpoint = ATOMIC_INIT(1),
	.remote_published = ATOMIC_INIT(0),
};

__attribute__((export_name("worker_checkpoint_hint_v1"))) void
wasm_worker_checkpoint_hint_v1(int delta)
{
	if (delta == 0)
		atomic_andnot(1, &wasm_fast_global_state.worker_checkpoint);
	else
		atomic_add(delta << 1, &wasm_fast_global_state.worker_checkpoint);
}

/* The generic prepare hook runs after ordinary return work, with IRQs off. */
void wasm_worker_prepare_user_return(struct pt_regs *regs)
{
	unsigned long work;

	lockdep_assert_irqs_disabled();
	if (likely(!test_thread_flag(TIF_WASM_WORKER_BARRIER) &&
		   (!atomic_read(&wasm_fast_global_state.worker_checkpoint) ||
		    wasm_kernel_worker_checkpoint_v2() == 0)))
		return;
	wasm_worker_checkpoint_wait();
	/*
	 * Waiting may queue ordinary reschedule or signal return work. The
	 * generic loop also handles a new barrier recorded during a schedule.
	 */
	work = read_thread_flags();
	if (work & EXIT_TO_USER_MODE_WORK)
		exit_to_user_mode_loop(regs, work);
}

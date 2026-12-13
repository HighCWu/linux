#include <asm/delay.h>
#include <asm/globals.h>
#include <asm/remote_vm.h>
#include <asm/mmap_file.h>
#include <asm/sysmem.h>
#include <asm/user_context.h>
#include <asm/wasm_imports.h>
#include <asm/worker_checkpoint.h>
#include <linux/entry-common.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/task.h>

struct task_bootstrap_args {
	struct task_struct *task;
	int (*fn)(void *);
	void *fn_arg;
	atomic_t aborted;
};

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	*dst = *src;
	atomic_set(&task_thread_info(dst)->running_cpu, WASM_CPU_PARKED);
	task_thread_info(dst)->context_mm = NULL;
	task_thread_info(dst)->in_user_context = false;
	task_thread_info(dst)->syscall_nesting = 0;
	task_thread_info(dst)->active_siginfo = NULL;
	task_thread_info(dst)->active_signal_frame = NULL;
	task_thread_info(dst)->bootstrap_args = NULL;
	task_thread_info(dst)->mmap_callbacks = NULL;
	return 0;
}

/* An unpublished task may fail after copy_thread() has created its Worker.
 * Do not free its task, stack or bootstrap arguments while that Worker can
 * still read them. The final release store is its last shared-memory access;
 * the imported halt throws out of Wasm without returning to this stack. */
static __noreturn void abort_task_entry(struct task_bootstrap_args *args)
{
	atomic_set_release(&args->aborted, 1);
	wasm_kernel_halt_worker();
	__builtin_unreachable();
}

/* Let loaders refuse post-copy failure features on older kernel blobs. */
__attribute__((export_name("fork_worker_abort_abi")))
int wasm_fork_worker_abort_abi(void)
{
	return 1;
}

void exit_thread(struct task_struct *p)
{
	struct thread_info *info = task_thread_info(p);
	struct task_bootstrap_args *args = info->bootstrap_args;

	wasm_mmap_copy_abort_task(p);
	info->active_siginfo = NULL;
	info->active_signal_frame = NULL;
	if (!args)
		return;
	/* This Worker has never been made runnable. Changing the waited value,
	 * rather than only notifying, also covers abort-before-wait races. */
	BUG_ON(atomic_xchg(&info->running_cpu, WASM_CPU_FORK_ABORT) !=
	       WASM_CPU_PARKED);
	__builtin_wasm_memory_atomic_notify(&info->running_cpu.counter, 1);
	while (!atomic_read_acquire(&args->aborted))
		/* No notify after the final acknowledgement: it could touch memory
		 * already freed by this parent. A bounded wait observes the store. */
		__builtin_wasm_memory_atomic_wait32(&args->aborted.counter, 0,
						  1000 * 1000);
	info->bootstrap_args = NULL;
	kfree(args);
}

struct task_struct *__switch_to(struct task_struct *from,
				struct task_struct *to)
{
	struct thread_info *from_info = task_thread_info(from);
	struct thread_info *to_info = task_thread_info(to);
	struct task_struct *prev;
	int cpu, other_cpu;
	long long timeout_ns;

	cpu = atomic_xchg(&from_info->running_cpu, WASM_CPU_PARKED);
	BUG_ON(current != from);
	BUG_ON(cpu < 0 || cpu != get_current_cpu());

	/*
	 * Give the current cpu to the new worker. A remote request may have
	 * changed PARKED to REMOTE_WAKE concurrently; either negative state is
	 * unscheduled and may receive the cpu. If this consumes REMOTE_WAKE,
	 * the worker services the still-published request after waking.
	 */
	do {
		other_cpu = atomic_read(&to_info->running_cpu);
		BUG_ON(other_cpu >= 0);
	} while (atomic_cmpxchg(&to_info->running_cpu, other_cpu, cpu) !=
		 other_cpu);

	// wake the other worker:
	// pr_info("wake cpu=%i task=%p\n", cpu, to);
	BUG_ON(__builtin_wasm_memory_atomic_notify(
		       &to_info->running_cpu.counter,
		       /* at most, wake up: */ 1) > 1);

	// pr_info("waiting cpu=%i task=%p in switch\n", cpu, from);

	// this is set to true in do_task_dead:
	if (wasm_get_thread_done())
		wasm_kernel_halt_worker();

	/*
	 * This task no longer owns a logical CPU. Service after publishing the
	 * parked state so a concurrent requester either sees its request here
	 * or changes the waited-on value to REMOTE_WAKE below.
	 */
	wasm_service_remote_request(from);

	// sleep this worker:
	for (;;) {
		cpu = atomic_read(&from_info->running_cpu);
		if (cpu >= 0)
			break;
		if (cpu == WASM_CPU_REMOTE_WAKE) {
			/*
			 * Acknowledge before servicing. Clearing afterward could
			 * erase the kick belonging to a newly-published request.
			 */
			if (atomic_cmpxchg(&from_info->running_cpu,
					   WASM_CPU_REMOTE_WAKE,
					   WASM_CPU_PARKED) ==
			    WASM_CPU_REMOTE_WAKE)
				wasm_service_remote_request(from);
			continue;
		}

		BUG_ON(cpu != WASM_CPU_PARKED);
		/*
		 * This worker has no logical CPU while parked. The host callback only
		 * services Worker publication metadata; it neither runs guest code nor
		 * reenters the kernel. Bound the wait only when that work source exists.
		 */
		if (wasm_worker_checkpoint_update(from))
			timeout_ns = WASM_WORKER_CHECKPOINT_TIMEOUT_NS;
		else
			timeout_ns = -1;
		__builtin_wasm_memory_atomic_wait32(
			&from_info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: */ timeout_ns);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != from_info->cpu);
	set_current_cpu(cpu);
	prev = get_current_task_on(cpu);
	set_current_task(current);
	wasm_service_remote_request(from);

	// pr_info("woke up cpu=%i task=%p in switch\n", cpu, from);

	/*
	 * The generic NOMMU switch_mm() is empty. membarrier requires a full
	 * barrier after the scheduler publishes rq->curr and before this task
	 * returns to userspace, including a handoff between kernel instances.
	 */
	if (IS_ENABLED(CONFIG_MEMBARRIER))
		smp_mb();

	return prev;
}

static void noinline_for_stack task_entry_inner(struct task_bootstrap_args *args)
{
	struct task_struct *task = args->task;
	int (*fn)(void *) = args->fn;
	int fn_ret;
	void *fn_arg = args->fn_arg;
	struct thread_info *info = task_thread_info(task);
	struct task_struct *prev;
	int cpu, ret;

	// early_printk("                       waiting cpu=%i task=%p in entry\n",
	// 	     atomic_read(&info->running_cpu), task);

	// if we don't currently have a cpu, wait for one
	for (;;) {
		cpu = atomic_read(&info->running_cpu);
		if (cpu >= 0)
			break;
		if (cpu == WASM_CPU_FORK_ABORT)
			abort_task_entry(args);
		if (cpu == WASM_CPU_REMOTE_WAKE) {
			if (atomic_cmpxchg(&info->running_cpu,
					   WASM_CPU_REMOTE_WAKE,
					   WASM_CPU_PARKED) ==
			    WASM_CPU_REMOTE_WAKE)
				wasm_service_remote_request(task);
			continue;
		}

		BUG_ON(cpu != WASM_CPU_PARKED);
		ret = __builtin_wasm_memory_atomic_wait32(
			&info->running_cpu.counter,
			/* block if the value is: */ WASM_CPU_PARKED,
			/* timeout: 1s */ 1000 * 1000 * 1000);
		if (ret == 2 && atomic_read(&info->running_cpu) < 0)
			early_printk("task %p %s %d is waiting for cpu in entry\n",
				     task, task->comm, task->pid);
	}

	BUG_ON(cpu >= nr_cpu_ids || cpu != info->cpu);
	set_current_cpu(cpu);

	prev = get_current_task_on(raw_smp_processor_id());
	set_current_task(task);
	wasm_service_remote_request(task);

	info->bootstrap_args = NULL;
	kfree(args);

	// early_printk(
	// 	"                       woke up cpu=%i task=%p prev=%p kcpu=%i in entry\n",
	// 	raw_smp_processor_id(), task, prev, info->cpu);

	schedule_tail(prev);

	BUG_ON(!fn);

	// callback returns when the kernel thread execs a process
	fn_ret = fn(fn_arg);

	/*
	 * Do not run return work before a new clone's user callback has set up
	 * its C stack and TLS. Its first syscall is the existing checkpoint.
	 */
	wasm_run_user();

	/* A returned entry or fatal user trap terminates the whole process,
	 * not just this Worker. Ordinary SYS_exit still uses do_exit().
	 */

	local_irq_enable();
	do_group_exit(SIGSEGV);
}

static void task_entry(void *args)
{
	set_stack_pointer(
		task_pt_regs(((struct task_bootstrap_args *)args)->task) - 1);
	task_entry_inner(args);
}

int wasm_call_clone_fn(void *arg);

__attribute__((export_name("native_clone3_fork_abi")))
int wasm_native_clone3_fork_abi(void)
{
	return 1;
}

static int wasm_return_from_clone3(void *entry)
{
	wasm_user_switch_entry((uintptr_t)entry, 0);
	return 0;
}

/*
 * The host waits for a private-memory snapshot inside copy_thread(), before
 * the child becomes runnable. A long host atomic wait must not monopolize a
 * logical CPU and prevent RCU/timers from making progress. The host calls this
 * only between bounded wait slices on that sleepable kernel stack, never from
 * userspace, a signal callback, or an atomic section.
 */
__attribute__((export_name("copy_worker_wait"))) void wasm_copy_worker_wait(void)
{
	BUG_ON(in_atomic() || irqs_disabled());
	schedule_timeout_uninterruptible(1);
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	struct pt_regs *childregs = task_pt_regs(p);
	struct task_bootstrap_args *bootstrap_args;
	enum wasm_user_memory user_memory = WASM_USER_MEMORY_NONE;
	char name[TASK_COMM_LEN + 16] = { 0 };
	int name_len;
	int ret;
	uintptr_t entry = 0;

	memset(childregs, 0, sizeof(struct pt_regs));

	atomic_set(&task_thread_info(p)->running_cpu, WASM_CPU_PARKED);
	if (args->flags & CLONE_SETTLS)
		task_thread_info(p)->tp_value = args->tls;

	// don't spawn a worker for idle threads
	// this is probably a bad idea
	if (args->idle)
		return 0;

	/* Generic clone3 has no callback function. It returns into a saved user
	 * continuation, never onto the parent's live Wasm/C stack. Refuse before
	 * spawning a Worker when the loader cannot supply that continuation. */
	if (!args->fn) {
		if (!current->mm || (args->flags & CLONE_VM) ||
		    atomic_read(&current->mm->mm_users) != 1 ||
		    args->stack || args->stack_size || (args->flags & CLONE_SETTLS))
			return -EOPNOTSUPP;
		entry = wasm_user_fork_v1_entry();
		if (!entry)
			return -EOPNOTSUPP;
	}

	bootstrap_args =
		kzalloc(sizeof(struct task_bootstrap_args), GFP_KERNEL);
	if (!bootstrap_args)
		return -ENOMEM;
	bootstrap_args->fn = entry ? wasm_return_from_clone3 : args->fn;
	bootstrap_args->fn_arg = entry ? (void *)entry : args->fn_arg;
	bootstrap_args->task = p;
	atomic_set(&bootstrap_args->aborted, 0);
	task_thread_info(p)->bootstrap_args = bootstrap_args;

	name_len = snprintf(name, ARRAY_SIZE(name), "%s (%d)", p->comm, p->pid);

	if (entry || args->fn == wasm_call_clone_fn)
		user_memory = args->flags & CLONE_VM ?
			WASM_USER_MEMORY_SHARE : WASM_USER_MEMORY_COPY;
	if (user_memory != WASM_USER_MEMORY_NONE)
		task_thread_info(p)->context_mm = p->mm;

	ret = wasm_kernel_spawn_worker(&task_entry, bootstrap_args, name,
				       name_len, user_memory);
	if (ret) {
		task_thread_info(p)->bootstrap_args = NULL;
		kfree(bootstrap_args);
		return ret;
	}

	return 0;
}

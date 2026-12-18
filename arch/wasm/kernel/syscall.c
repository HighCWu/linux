#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/entry-common.h>
#include <linux/hrtimer.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fsnotify.h>
#include <linux/io_uring.h>
#include <linux/limits.h>
#include <linux/major.h>
#include <linux/minmax.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/nommu_mincore.h>
#include <linux/overflow.h>
#include <linux/percpu.h>
#include <linux/pipe_fs_i.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/pid_namespace.h>
#include <linux/resource.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/xacct.h>
#include <linux/seccomp.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/string.h>
#include <linux/time.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#ifdef CONFIG_WASM_MMAP_COPY_TEST
#include <linux/slab.h>
#endif
#include <asm/globals.h>
#include <asm/irq.h>
#include <asm/mmu.h>
#include <asm/remote_vm.h>
#include <asm/mmap_file.h>
#include <asm/wasm_imports.h>
#include <asm/wasm_vfs_seq.h>
#include <asm/worker_checkpoint.h>

static long wasm_mincore_query(unsigned long start, unsigned long pages,
			       unsigned char *vec)
{
	long resident = wasm_user_mmap_query_span(start, pages);

	if (!resident)
		return -ENOMEM;
	if (resident < 0)
		return resident;
	if ((unsigned long)resident > pages)
		return -EIO;

	memset(vec, 1, (size_t)resident);
	return resident;
}

SYSCALL_DEFINE3(wasm_mincore, unsigned long, start, size_t, len,
		unsigned char __user *, vec)
{
	return nommu_mincore(start, len, vec, wasm_mincore_query);
}

/* SysV shmget/shmctl operate on kernel-managed metadata and use ordinary
 * uaccess. NOMMU shmat/shmdt instead expose a kernel-linear mapping address
 * that is not represented in this process's independent user WebAssembly.Memory.
 * Keep attachment syscalls unavailable until real shared backing exists. */
#define sys_shmat sys_wasm_shm_unavailable
#define sys_shmdt sys_wasm_shm_unavailable
#undef __SYSCALL
#define __SYSCALL(nr, sym) asmlinkage long sym(const struct pt_regs *regs);
#include <asm/unistd.h>

typedef asmlinkage long (*syscall_handler_t)(const struct pt_regs *regs);

#ifdef CONFIG_WASM_MMAP_COPY_TEST
/* Deliberately absent from UAPI headers and default kernels. */
#define WASM_MMAP_COPY_TEST_NR (__NR_arch_specific_syscall + 9)
asmlinkage long sys_wasm_mmap_copy_test(const struct pt_regs *regs);
asmlinkage long sys_wasm_mmap_file_create_test(const struct pt_regs *regs);
asmlinkage long sys_wasm_mmap_file_read_test(const struct pt_regs *regs);
asmlinkage long sys_wasm_mmap_provenance_test(const struct pt_regs *regs);
asmlinkage long sys_wasm_mmap_stats_test(const struct pt_regs *regs);
#endif

#undef __SYSCALL
#define __SYSCALL(nr, sym) [nr] = (syscall_handler_t)sym,

syscall_handler_t syscall_table[__NR_syscalls] = {
	[0 ... __NR_syscalls - 1] = (syscall_handler_t)sys_ni_syscall,
#include <asm/unistd.h>
#ifdef CONFIG_WASM_MMAP_COPY_TEST
	[WASM_MMAP_COPY_TEST_NR] = sys_wasm_mmap_copy_test,
	[__NR_arch_specific_syscall + 10] = sys_wasm_mmap_file_create_test,
	[__NR_arch_specific_syscall + 11] = sys_wasm_mmap_file_read_test,
	[__NR_arch_specific_syscall + 12] = sys_wasm_mmap_provenance_test,
	[__NR_arch_specific_syscall + 13] = sys_wasm_mmap_stats_test,
#endif
#undef sys_shmat
#undef sys_shmdt
};

static noinline void wasm_syscall_periodic_work(void)
{
	struct wasm_cpu_timer *t =
		(struct wasm_cpu_timer *)get_current_wasm_timer();

	if (likely(t)) {
		set_current_syscall_countdown(WASM_TIMER_SYSCALL_BUDGET);
		rcu_note_context_switch(false);
		if (t->deadline_ns)
			wasm_timer_check();
	}
}

#ifdef CONFIG_64BIT
#define WASM_FAST_CLOCK_GETTIME_NR __NR_clock_gettime
#define WASM_FAST_CLOCK_GETRES_NR __NR_clock_getres
#else
#define WASM_FAST_CLOCK_GETTIME_NR __NR_clock_gettime64
#define WASM_FAST_CLOCK_GETRES_NR __NR_clock_getres_time64
#endif

#define WASM_FAST_SYSCALL_ENABLED                                       \
	(!IS_ENABLED(CONFIG_CONTEXT_TRACKING_USER) &&                   \
	 !IS_ENABLED(CONFIG_PROVE_LOCKING) &&                           \
	 !IS_ENABLED(CONFIG_AUDITSYSCALL) && !IS_ENABLED(CONFIG_RSEQ))

static __always_inline bool wasm_worker_checkpoint_may_need_wait(void)
{
	if (likely(get_current_worker_checkpoint_unjoined()))
		return false;
	return atomic_read(&wasm_fast_global_state.worker_checkpoint) != 0;
}

static __always_inline u64 wasm_fast_state_check(void)
{
	if (likely(get_current_worker_checkpoint_unjoined()))
		return (u64)(u32)atomic_read(
			&wasm_fast_global_state.remote_published);
	return wasm_fast_global_state_read();
}

static noinline long wasm_syscall_body(long nr, unsigned long arg0,
				       unsigned long arg1, unsigned long arg2,
				       unsigned long arg3, unsigned long arg4,
				       unsigned long arg5)
{
	struct thread_info *ti = current_thread_info();
	struct pt_regs *regs = current_pt_regs();
	bool sp_loaded = false;
	unsigned long sp = 0;
	int sp_error = 0;
	bool first_entry = true;
	long ret;

	ti->syscall_nesting++;

	if (WASM_FAST_SYSCALL_ENABLED && likely(nr != __NR_sigaltstack) &&
	    likely(!((READ_ONCE(ti->syscall_work) &
		      (SYSCALL_WORK_ENTER | SYSCALL_WORK_EXIT)) |
		     current->ptrace))) {
		struct mm_struct *mm;
		unsigned long ti_work;

		ti->in_user_context = false;
		regs->user_mode = 0;
		instrumentation_begin();
		local_irq_enable();

		regs->syscall_args[0] = arg0;
		regs->syscall_args[1] = arg1;
		regs->syscall_args[2] = arg2;
		regs->syscall_args[3] = arg3;
		regs->syscall_args[4] = arg4;
		regs->syscall_args[5] = arg5;
		regs->syscall_nr = nr;

		{
			u32 count = get_current_syscall_countdown();

			if (unlikely(count <= 1))
				wasm_syscall_periodic_work();
			else
				set_current_syscall_countdown(count - 1);
		}
		mm = READ_ONCE(current->mm);
		if (unlikely(mm && atomic_read(&mm->context.remote.state) ==
					   WASM_REMOTE_PUBLISHED))
			wasm_service_remote_request(current);

		if (unlikely(nr < 0 || nr >= ARRAY_SIZE(syscall_table)))
			ret = -ENOSYS;
		else
			ret = syscall_table[nr](regs);

		raw_local_irq_disable();
		ti_work = read_thread_flags();
		if (likely(!(ti_work & EXIT_TO_USER_MODE_WORK) &&
			   !(READ_ONCE(ti->syscall_work) & SYSCALL_WORK_EXIT) &&
			   !wasm_worker_checkpoint_may_need_wait())) {
			instrumentation_end();
			ti->in_user_context = true;
			regs->user_mode = 1;
			ti->syscall_nesting--;
			return ret;
		}

		regs->user_sp = 0;
		regs->syscall_return = ret;
		regs->restart_syscall_nr = -1;
		local_irq_enable();
		if (unlikely(current->ptrace ||
			     (READ_ONCE(ti->syscall_work) & SYSCALL_WORK_EXIT))) {
			sp_error = wasm_user_signal_stack_pointer(&sp);
			regs->user_sp = sp;
			sp_loaded = true;
		}
		instrumentation_end();
		syscall_exit_to_user_mode(regs);
		regs->user_mode = 1;
		if (regs->restart_syscall_nr < 0) {
			ret = regs->syscall_return;
			ti->syscall_nesting--;
			return ret;
		}
		nr = regs->restart_syscall_nr;
		first_entry = false;
	}

	for (;;) {
		struct wasm_cpu_timer *t;
		struct mm_struct *mm;

		/*
		 * Reactivate the kernel context before any instrumentable work,
		 * user-stack import, or RCU operation. A restart follows a real
		 * generic exit transition too, so it must enter again.
		 */
		raw_local_irq_disable();
		enter_from_user_mode(regs);
		instrumentation_begin();
		regs->user_mode = 0;
		local_irq_enable();

		if (first_entry) {
			regs->user_sp = 0;
			regs->syscall_args[0] = arg0;
			regs->syscall_args[1] = arg1;
			regs->syscall_args[2] = arg2;
			regs->syscall_args[3] = arg3;
			regs->syscall_args[4] = arg4;
			regs->syscall_args[5] = arg5;
			first_entry = false;
		}

		if (unlikely(!sp_loaded &&
			     (nr == __NR_sigaltstack || current->ptrace ||
			      (READ_ONCE(ti->syscall_work) &
			       SYSCALL_WORK_ENTER)))) {
			sp_error = wasm_user_signal_stack_pointer(&sp);
			regs->user_sp = sp;
			sp_loaded = true;
		}

		/* Generic ptrace entry work reads the current syscall number. */
		regs->syscall_nr = nr;
		/* Entry tracing may skip execution and supply its own result. */
		regs->syscall_return = -ENOSYS;
		nr = syscall_enter_from_user_mode_work(regs, nr);
		regs->syscall_nr = nr;
		regs->restart_syscall_nr = -1;

		if (unlikely(!sp_loaded && nr == __NR_sigaltstack)) {
			sp_error = wasm_user_signal_stack_pointer(&sp);
			regs->user_sp = sp;
			sp_loaded = true;
		}

		/*
		 * Amortize RCU quiescent-state reporting and timer deadline
		 * polling across WASM_TIMER_SYSCALL_BUDGET syscalls.
		 */
		{
			u32 count = get_current_syscall_countdown();

			if (unlikely(count <= 1))
				wasm_syscall_periodic_work();
			else
				set_current_syscall_countdown(count - 1);
		}
		mm = READ_ONCE(current->mm);
		if (unlikely(mm && atomic_read(&mm->context.remote.state) ==
					   WASM_REMOTE_PUBLISHED))
			wasm_service_remote_request(current);

		if (nr == __NR_sigaltstack && sp_error)
			regs->syscall_return = sp_error;
		else if (nr != -1 && (nr < 0 || nr >= ARRAY_SIZE(syscall_table)))
			regs->syscall_return = -ENOSYS;
		else if (nr >= 0)
			regs->syscall_return = syscall_table[nr](regs);

		if (unlikely(!sp_loaded &&
			     (current->ptrace ||
			      (READ_ONCE(ti->syscall_work) &
			       SYSCALL_WORK_EXIT)))) {
			sp_error = wasm_user_signal_stack_pointer(&sp);
			regs->user_sp = sp;
			sp_loaded = true;
		}

		instrumentation_end();
		syscall_exit_to_user_mode(regs);
		regs->user_mode = 1;

		if (regs->restart_syscall_nr < 0) {
			ret = regs->syscall_return;
			ti->syscall_nesting--;
			return ret;
		}
		nr = regs->restart_syscall_nr;
	}
}

static noinline long wasm_syscall_nested(long nr, unsigned long arg0,
					 unsigned long arg1, unsigned long arg2,
					 unsigned long arg3, unsigned long arg4,
					 unsigned long arg5)
{
	struct pt_regs *regs = current_pt_regs();
	struct pt_regs saved_outer = *regs;
	long ret = wasm_syscall_body(nr, arg0, arg1, arg2, arg3, arg4, arg5);

	*regs = saved_outer;
	return ret;
}

static noinline long wasm_fast_clock_gettime(clockid_t clkid,
					     struct __kernel_timespec __user *tp)
{
	struct timespec64 ts;

	switch (clkid) {
	case CLOCK_MONOTONIC:
		ktime_get_ts64(&ts);
		break;
	case CLOCK_REALTIME:
		ktime_get_real_ts64(&ts);
		break;
	case CLOCK_BOOTTIME:
		ktime_get_boottime_ts64(&ts);
		break;
	case CLOCK_MONOTONIC_RAW:
		ktime_get_raw_ts64(&ts);
		break;
	case CLOCK_TAI:
		ktime_get_clocktai_ts64(&ts);
		break;
	case CLOCK_MONOTONIC_COARSE:
		ktime_get_coarse_ts64(&ts);
		break;
	case CLOCK_REALTIME_COARSE:
		ktime_get_coarse_real_ts64(&ts);
		break;
	default:
		return -EINVAL;
	}
	return put_timespec64(&ts, tp) ? -EFAULT : 0;
}

static noinline long wasm_fast_clock_getres(clockid_t clkid,
					    struct __kernel_timespec __user *tp)
{
	struct timespec64 ts;

	switch (clkid) {
	case CLOCK_MONOTONIC:
	case CLOCK_REALTIME:
	case CLOCK_BOOTTIME:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_TAI:
		ts.tv_sec = 0;
		ts.tv_nsec = hrtimer_resolution;
		break;
	case CLOCK_MONOTONIC_COARSE:
	case CLOCK_REALTIME_COARSE:
		ts.tv_sec = 0;
		ts.tv_nsec = LOW_RES_NSEC;
		break;
	default:
		return -EINVAL;
	}
	if (!tp)
		return 0;
	return put_timespec64(&ts, tp) ? -EFAULT : 0;
}

static noinline long wasm_fast_getcpu(unsigned __user *cpup,
				      unsigned __user *nodep)
{
	unsigned int cpu = raw_smp_processor_id();

	if (cpup && put_user(cpu, cpup))
		return -EFAULT;
	if (nodep && put_user(cpu_to_node(cpu), nodep))
		return -EFAULT;
	return 0;
}

#ifdef __NR_gettimeofday
static noinline long wasm_fast_gettimeofday(struct __kernel_old_timeval __user *tv,
					    struct timezone __user *tz)
{
	struct timespec64 ts;
	struct __kernel_old_timeval ktv;

	if (unlikely(tz != NULL)) {
		if (copy_to_user(tz, &sys_tz, sizeof(sys_tz)))
			return -EFAULT;
	}
	if (!tv)
		return 0;
	ktime_get_real_ts64(&ts);
	ktv.tv_sec = ts.tv_sec;
	ktv.tv_usec = ts.tv_nsec / 1000;
	return copy_to_user(tv, &ktv, sizeof(ktv)) ? -EFAULT : 0;
}
#endif

static noinline long wasm_fast_getresuid(uid_t __user *ruidp,
					 uid_t __user *euidp,
					 uid_t __user *suidp)
{
	const struct cred *cred = current_cred();
	int retval;

	retval = put_user(from_kuid_munged(cred->user_ns, cred->uid), ruidp);
	if (!retval)
		retval = put_user(from_kuid_munged(cred->user_ns, cred->euid),
				  euidp);
	if (!retval)
		retval = put_user(from_kuid_munged(cred->user_ns, cred->suid),
				  suidp);
	return retval;
}

static noinline long wasm_fast_getresgid(gid_t __user *rgidp,
					 gid_t __user *egidp,
					 gid_t __user *sgidp)
{
	const struct cred *cred = current_cred();
	int retval;

	retval = put_user(from_kgid_munged(cred->user_ns, cred->gid), rgidp);
	if (!retval)
		retval = put_user(from_kgid_munged(cred->user_ns, cred->egid),
				  egidp);
	if (!retval)
		retval = put_user(from_kgid_munged(cred->user_ns, cred->sgid),
				  sgidp);
	return retval;
}

static noinline long wasm_fast_getpgid0(void)
{
	long ret;

	rcu_read_lock();
	ret = task_pgrp_vnr(current);
	rcu_read_unlock();
	return ret;
}

static noinline long wasm_fast_getsid0(void)
{
	long ret;

	rcu_read_lock();
	ret = task_session_vnr(current);
	rcu_read_unlock();
	return ret;
}

static noinline long wasm_syscall_finish_slow(struct pt_regs *regs, long nr,
					      unsigned long arg0,
					      unsigned long arg1,
					      unsigned long arg2, long ret)
{
	struct thread_info *ti = current_thread_info();
	unsigned long sp = 0;

	regs->user_sp = 0;
	regs->syscall_nr = nr;
	regs->syscall_args[0] = arg0;
	regs->syscall_args[1] = arg1;
	regs->syscall_args[2] = arg2;
	regs->syscall_args[3] = 0;
	regs->syscall_args[4] = 0;
	regs->syscall_args[5] = 0;
	regs->syscall_return = ret;
	regs->restart_syscall_nr = -1;

	local_irq_enable();
	if (unlikely(current->ptrace ||
		     (READ_ONCE(ti->syscall_work) & SYSCALL_WORK_EXIT))) {
		(void)wasm_user_signal_stack_pointer(&sp);
		regs->user_sp = sp;
	}

	instrumentation_end();
	syscall_exit_to_user_mode(regs);
	regs->user_mode = 1;

	if (unlikely(regs->restart_syscall_nr >= 0)) {
		ti->syscall_nesting--;
		return wasm_syscall_body(regs->restart_syscall_nr,
					 regs->syscall_args[0],
					 regs->syscall_args[1],
					 regs->syscall_args[2],
					 regs->syscall_args[3],
					 regs->syscall_args[4],
					 regs->syscall_args[5]);
	}
	ret = regs->syscall_return;
	ti->syscall_nesting--;
	return ret;
}

static noinline long wasm_try_fast_leaf0_slow(long nr, struct task_struct *tsk,
					      u32 count)
{
	struct pid *pid;
	long ret;

	if (nr != __NR_getppid && nr != __NR_getpid && nr != __NR_gettid &&
	    nr != __NR_getuid && nr != __NR_geteuid &&
	    nr != __NR_getgid && nr != __NR_getegid)
		return -1;

	set_current_syscall_countdown(count - 1);
	instrumentation_begin();
	if (nr == __NR_getuid || nr == __NR_geteuid ||
	    nr == __NR_getgid || nr == __NR_getegid) {
		const struct cred *cred = current_cred();

		if (nr == __NR_getuid)
			ret = from_kuid_munged(cred->user_ns, cred->uid);
		else if (nr == __NR_geteuid)
			ret = from_kuid_munged(cred->user_ns, cred->euid);
		else if (nr == __NR_getgid)
			ret = from_kgid_munged(cred->user_ns, cred->gid);
		else
			ret = from_kgid_munged(cred->user_ns, cred->egid);
		instrumentation_end();
		return ret;
	}
	pid = tsk->thread_pid;
	if (likely(pid && pid->level == 0)) {
		if (nr == __NR_getppid) {
			rcu_read_lock();
			ret = READ_ONCE(
				rcu_dereference(tsk->real_parent)->tgid);
			rcu_read_unlock();
		} else if (nr == __NR_getpid) {
			ret = tsk->tgid;
		} else {
			ret = tsk->pid;
		}
	} else {
		if (nr == __NR_getppid) {
			rcu_read_lock();
			ret = task_tgid_vnr(rcu_dereference(tsk->real_parent));
			rcu_read_unlock();
		} else if (nr == __NR_getpid) {
			ret = task_tgid_vnr(tsk);
		} else {
			ret = task_pid_vnr(tsk);
		}
	}
	instrumentation_end();
	return ret;
}

static __always_inline long wasm_try_fast_leaf0(long nr)
{
	struct task_struct *tsk;
	struct thread_info *ti;
	const volatile s64 *summary;
	u32 count;

	if (!WASM_FAST_SYSCALL_ENABLED)
		return -1;

	tsk = current;
	ti = task_thread_info(tsk);
	if (unlikely((((u64)ti->syscall_nesting |
		       (u64)(READ_ONCE(ti->syscall_work) &
			     (SYSCALL_WORK_ENTER | SYSCALL_WORK_EXIT)) |
		       (u64)tsk->ptrace |
		       (u64)(read_ti_thread_flags(ti) & EXIT_TO_USER_MODE_WORK) |
		       wasm_fast_state_check())) != 0))
		return -1;

	count = get_current_syscall_countdown();
	if (unlikely(count <= 1))
		return -1;

	summary = (const volatile s64 *)get_current_irq_summary();
	if (unlikely(*summary != 0))
		return -1;

	if (likely(get_current_leaf0_root_up())) {
		if (likely(nr == __NR_getppid)) {
			set_current_syscall_countdown(count - 1);
			return READ_ONCE(
				rcu_dereference_raw(tsk->real_parent)->tgid);
		}
		if (nr == __NR_getpid) {
			set_current_syscall_countdown(count - 1);
			return tsk->tgid;
		}
		if (nr == __NR_gettid) {
			set_current_syscall_countdown(count - 1);
			return tsk->pid;
		}
		if (nr == __NR_getuid || nr == __NR_geteuid ||
		    nr == __NR_getgid || nr == __NR_getegid) {
			const struct cred *cred = current_cred();

			set_current_syscall_countdown(count - 1);
			if (nr == __NR_getuid)
				return from_kuid_munged(cred->user_ns, cred->uid);
			if (nr == __NR_geteuid)
				return from_kuid_munged(cred->user_ns, cred->euid);
			if (nr == __NR_getgid)
				return from_kgid_munged(cred->user_ns, cred->gid);
			return from_kgid_munged(cred->user_ns, cred->egid);
		}
		return -1;
	}
	return wasm_try_fast_leaf0_slow(nr, tsk, count);
}

static __always_inline bool wasm_try_fast3(long nr, unsigned long arg0,
					   unsigned long arg1,
					   unsigned long arg2, long *ret_out)
{
	struct thread_info *ti;
	struct pt_regs *regs;
	unsigned long ti_work;
	long ret;

	if (!WASM_FAST_SYSCALL_ENABLED)
		return false;
	if (nr != __NR_read && nr != __NR_write &&
	    nr != WASM_FAST_CLOCK_GETTIME_NR &&
	    nr != WASM_FAST_CLOCK_GETRES_NR &&
	    nr != __NR_getcpu &&
	    nr != __NR_getresuid &&
	    nr != __NR_getresgid &&
	    nr != __NR_getpgid &&
	    nr != __NR_getsid
#ifdef __NR_gettimeofday
	    && nr != __NR_gettimeofday
#endif
	    )
		return false;
	if ((nr == __NR_getpgid || nr == __NR_getsid) && arg0 != 0)
		return false;
	if ((nr == WASM_FAST_CLOCK_GETTIME_NR ||
	     nr == WASM_FAST_CLOCK_GETRES_NR) &&
	    arg0 != CLOCK_MONOTONIC && arg0 != CLOCK_REALTIME &&
	    arg0 != CLOCK_BOOTTIME && arg0 != CLOCK_MONOTONIC_RAW &&
	    arg0 != CLOCK_TAI && arg0 != CLOCK_MONOTONIC_COARSE &&
	    arg0 != CLOCK_REALTIME_COARSE)
		return false;

	ti = current_thread_info();
	if (unlikely(ti->syscall_nesting != 0 ||
		     ((READ_ONCE(ti->syscall_work) &
		       (SYSCALL_WORK_ENTER | SYSCALL_WORK_EXIT)) |
		      current->ptrace |
		      (u32)wasm_worker_checkpoint_may_need_wait()) != 0))
		return false;

	regs = current_pt_regs();
	ti->syscall_nesting = 1;
	ti->in_user_context = false;
	regs->user_mode = 0;
	instrumentation_begin();
	local_irq_enable();

	{
		u32 count = get_current_syscall_countdown();

		if (unlikely(count <= 1))
			wasm_syscall_periodic_work();
		else
			set_current_syscall_countdown(count - 1);
	}
	if (unlikely(atomic_read(&wasm_fast_global_state.remote_published)))
		wasm_service_remote_request(current);

	if (nr == __NR_read)
		ret = ksys_read((unsigned int)arg0, (char __user *)arg1,
				(size_t)arg2);
	else if (nr == __NR_write)
		ret = ksys_write((unsigned int)arg0, (const char __user *)arg1,
				 (size_t)arg2);
	else if (nr == WASM_FAST_CLOCK_GETTIME_NR)
		ret = wasm_fast_clock_gettime(
			(clockid_t)arg0,
			(struct __kernel_timespec __user *)arg1);
	else if (nr == WASM_FAST_CLOCK_GETRES_NR)
		ret = wasm_fast_clock_getres(
			(clockid_t)arg0,
			(struct __kernel_timespec __user *)arg1);
	else if (nr == __NR_getcpu)
		ret = wasm_fast_getcpu((unsigned __user *)arg0,
				       (unsigned __user *)arg1);
	else if (nr == __NR_getresuid)
		ret = wasm_fast_getresuid((uid_t __user *)arg0,
					  (uid_t __user *)arg1,
					  (uid_t __user *)arg2);
	else if (nr == __NR_getresgid)
		ret = wasm_fast_getresgid((gid_t __user *)arg0,
					  (gid_t __user *)arg1,
					  (gid_t __user *)arg2);
	else if (nr == __NR_getpgid)
		ret = wasm_fast_getpgid0();
	else if (nr == __NR_getsid)
		ret = wasm_fast_getsid0();
#ifdef __NR_gettimeofday
	else
		ret = wasm_fast_gettimeofday(
			(struct __kernel_old_timeval __user *)arg0,
			(struct timezone __user *)arg1);
#else
	else
		ret = -ENOSYS;
#endif

	raw_local_irq_disable();
	ti_work = read_thread_flags();
	if (likely(!(ti_work & EXIT_TO_USER_MODE_WORK) &&
		   !(READ_ONCE(ti->syscall_work) & SYSCALL_WORK_EXIT) &&
		   !wasm_worker_checkpoint_may_need_wait())) {
		instrumentation_end();
		ti->in_user_context = true;
		regs->user_mode = 1;
		ti->syscall_nesting = 0;
		*ret_out = ret;
		return true;
	}
	*ret_out = wasm_syscall_finish_slow(regs, nr, arg0, arg1, arg2, ret);
	return true;
}

static __always_inline long wasm_syscall_slow(long nr, unsigned long arg0,
					      unsigned long arg1,
					      unsigned long arg2,
					      unsigned long arg3,
					      unsigned long arg4,
					      unsigned long arg5)
{
	if (unlikely(current_thread_info()->syscall_nesting != 0))
		return wasm_syscall_nested(nr, arg0, arg1, arg2, arg3, arg4,
					   arg5);
	return wasm_syscall_body(nr, arg0, arg1, arg2, arg3, arg4, arg5);
}

__attribute__((export_name("syscall"))) noinstr long
wasm_syscall(long nr, unsigned long arg0, unsigned long arg1,
	     unsigned long arg2, unsigned long arg3, unsigned long arg4,
	     unsigned long arg5)
{
	long ret;

	if (unlikely(nr == __NR_getppid || nr == __NR_getpid ||
		     nr == __NR_gettid || nr == __NR_getuid ||
		     nr == __NR_geteuid || nr == __NR_getgid ||
		     nr == __NR_getegid)) {
		ret = wasm_try_fast_leaf0(nr);
		if (ret >= 0)
			return ret;
	}
	if (wasm_try_fast3(nr, arg0, arg1, arg2, &ret))
		return ret;
	return wasm_syscall_slow(nr, arg0, arg1, arg2, arg3, arg4, arg5);
}

__attribute__((export_name("syscall_fast0"))) noinstr long
wasm_syscall_fast0(long nr)
{
	long ret = wasm_try_fast_leaf0(nr);

	if (likely(ret >= 0))
		return ret;
	return wasm_syscall_slow(nr, 0, 0, 0, 0, 0, 0);
}

__attribute__((export_name("syscall_try_leaf0"))) noinstr long
wasm_syscall_try_leaf0(long nr)
{
	return wasm_try_fast_leaf0(nr);
}

static noinline long wasm_try_fast_rw(long nr, unsigned long fd,
				      unsigned long buf, unsigned long len)
{
	struct task_struct *tsk;
	struct thread_info *ti;
	const volatile s64 *summary;
	struct files_struct *files;
	struct fdtable *fdt;
	struct file *file;
	struct inode *inode;
	u32 count;
	long ret;

	if (!WASM_FAST_SYSCALL_ENABLED)
		return -1;
	if (unlikely(len == 0 || len > PAGE_SIZE || buf == 0 ||
		     !access_ok((const void __user *)buf, len)))
		return -1;

	tsk = current;
	ti = task_thread_info(tsk);
	if (unlikely((((u64)ti->syscall_nesting |
		       (u64)(READ_ONCE(ti->syscall_work) &
			     (SYSCALL_WORK_ENTER | SYSCALL_WORK_EXIT)) |
		       (u64)tsk->ptrace |
		       (u64)(read_ti_thread_flags(ti) & EXIT_TO_USER_MODE_WORK) |
		       wasm_fast_state_check())) != 0))
		return -1;

	count = get_current_syscall_countdown();
	if (unlikely(count <= 1))
		return -1;

	summary = (const volatile s64 *)get_current_irq_summary();
	if (unlikely(*summary != 0))
		return -1;

	files = tsk->files;
	if (unlikely(!files || atomic_read(&files->count) != 1))
		return -1;

	fd = (unsigned int)fd;
	fdt = rcu_dereference_raw(files->fdt);
	if (unlikely(fd >= fdt->max_fds))
		return -1;

	file = rcu_dereference_raw(fdt->fd[fd]);
	if (unlikely(!file))
		return -1;

	if (nr == __NR_read) {
		if (unlikely(!(file->f_mode & FMODE_READ)))
			return -1;
	} else {
		if (unlikely(!(file->f_mode & FMODE_WRITE)))
			return -1;
	}

	inode = file_inode(file);
	if (unlikely(fsnotify_sb_has_watchers(inode->i_sb)))
		return -1;

#if IS_ENABLED(CONFIG_SECURITY_APPARMOR) || IS_ENABLED(CONFIG_SECURITY_SELINUX)
	if (unlikely(security_file_permission(
			file, nr == __NR_read ? MAY_READ : MAY_WRITE)))
		return -1;
#endif

	if (file->f_op == &pipeanon_fops) {
		if (nr == __NR_read)
			ret = anon_pipe_try_read_leaf(file, (char __user *)buf,
						      len);
		else
			ret = anon_pipe_try_write_leaf(
				file, (const char __user *)buf, len);
		if (unlikely(ret < 0))
			return -1;
	} else if (S_ISCHR(inode->i_mode) &&
		   inode->i_rdev == MKDEV(MEM_MAJOR, 5)) {
		if (nr == __NR_read) {
			if (unlikely(wasm_user_write_zeroes(
					(void __user *)buf, len)))
				return -1;
		}
		ret = (long)len;
	} else if (S_ISCHR(inode->i_mode) &&
		   inode->i_rdev == MKDEV(MEM_MAJOR, 3)) {
		ret = (nr == __NR_read) ? 0L : (long)len;
	} else {
		return -1;
	}

	set_current_syscall_countdown(count - 1);
	if (nr == __NR_read) {
		add_rchar(tsk, ret);
		inc_syscr(tsk);
	} else {
		add_wchar(tsk, ret);
		inc_syscw(tsk);
	}
	return ret;
}

__attribute__((export_name("syscall_fast3"))) noinstr long
wasm_syscall_fast3(long nr, unsigned long arg0, unsigned long arg1,
		   unsigned long arg2)
{
	long ret;

	if ((unsigned long)(nr - __NR_read) <= 1) {
		ret = wasm_try_fast_rw(nr, arg0, arg1, arg2);
		if (likely(ret >= 0))
			return ret;
	}
	if (wasm_try_fast3(nr, arg0, arg1, arg2, &ret))
		return ret;
	return wasm_syscall_slow(nr, arg0, arg1, arg2, 0, 0, 0);
}

__attribute__((export_name("vdso_clock_mono_ns"))) noinstr s64
wasm_vdso_clock_mono_ns(void)
{
	struct thread_info *ti;
	const volatile s64 *summary;
	u32 count;
	u64 ns;

	if (!WASM_FAST_SYSCALL_ENABLED)
		return -1;

	ti = current_thread_info();
	if (unlikely((((u64)ti->syscall_nesting |
		       (u64)(READ_ONCE(ti->syscall_work) &
			     (SYSCALL_WORK_ENTER | SYSCALL_WORK_EXIT)) |
		       (u64)current->ptrace |
		       (u64)(read_thread_flags() & EXIT_TO_USER_MODE_WORK) |
		       wasm_fast_state_check())) != 0))
		return -1;

	count = get_current_syscall_countdown();
	if (unlikely(count <= 1))
		return -1;

	summary = (const volatile s64 *)get_current_irq_summary();
	if (unlikely(*summary != 0))
		return -1;

	set_current_syscall_countdown(count - 1);
	instrumentation_begin();
	ns = ktime_get_mono_fast_ns();
	instrumentation_end();
	return (s64)ns;
}

static noinline long wasm_syscall_direct_body(long nr, unsigned long arg0,
					      unsigned long arg1,
					      unsigned long arg2,
					      unsigned long arg3,
					      unsigned long arg4,
					      unsigned long arg5)
{
	long ret;

	if (unlikely((unsigned long)nr >= __NR_gettid &&
		     ((unsigned long)nr > INT_MAX || nr == __NR_clone ||
		      nr == __NR_clone3 || nr == __NR_execve ||
		      nr == __NR_execveat || nr == 244 ||
		      (nr == __NR_gettid &&
		       get_direct_syscall_refresh_gettid()))))
		return wasm_user_syscall_slow(nr, arg0, arg1, arg2, arg3,
						 arg4, arg5);

	set_direct_syscall_flags(get_direct_syscall_flags() | 1u);

	if ((unsigned long)(nr - __NR_read) <= 1) {
		if (!wasm_try_fast3(nr, arg0, arg1, arg2, &ret))
			ret = wasm_syscall_slow(nr, arg0, arg1, arg2, 0, 0, 0);
	} else if (nr == WASM_FAST_CLOCK_GETTIME_NR) {
		if (!wasm_try_fast3(nr, arg0, arg1, arg2, &ret))
			ret = wasm_syscall_slow(nr, arg0, arg1, arg2, 0, 0, 0);
	} else if (nr == __NR_gettid) {
		ret = wasm_try_fast_leaf0(nr);
		if (ret < 0)
			ret = wasm_syscall_slow(nr, 0, 0, 0, 0, 0, 0);
	} else {
		ret = wasm_syscall_slow(nr, arg0, arg1, arg2, arg3, arg4, arg5);
	}

	set_direct_syscall_flags(get_direct_syscall_flags() & ~1u);
	return ret;
}

__attribute__((export_name("syscall_direct"))) noinstr long
wasm_syscall_direct(long nr, unsigned long arg0, unsigned long arg1,
		       unsigned long arg2, unsigned long arg3,
		       unsigned long arg4, unsigned long arg5)
{
	if (unlikely(get_direct_syscall_flags() != 0))
		return wasm_user_syscall_slow(nr, arg0, arg1, arg2, arg3,
						 arg4, arg5);

	if (likely((unsigned long)(nr - __NR_getpid) <= 1)) {
		long ret = wasm_try_fast_leaf0(nr);

		if (likely(ret >= 0))
			return ret;
	} else if ((unsigned long)(nr - __NR_read) <= 1) {
		long ret = wasm_try_fast_rw(nr, arg0, arg1, arg2);

		if (likely(ret >= 0))
			return ret;
	} else if (nr == WASM_FAST_CLOCK_GETTIME_NR && arg0 == CLOCK_MONOTONIC &&
		   arg1 != 0) {
		s64 ns = wasm_vdso_clock_mono_ns();

		if (likely(ns >= 0)) {
			struct __kernel_timespec ts;

			ts.tv_sec = (u64)ns / NSEC_PER_SEC;
			ts.tv_nsec = (u64)ns % NSEC_PER_SEC;
			if (likely(wasm_user_write((void __user *)arg1, &ts,
						   sizeof(ts)) == 0))
				return 0;
		}
	}

	set_direct_syscall_saved_sp(get_stack_pointer());
	return wasm_syscall_direct_body(nr, arg0, arg1, arg2, arg3, arg4, arg5);
}

/* Private compiler/Worker execution boundary, not a Linux syscall. The host
 * must defer this while an allocator/startup callback is live, and until the
 * current user instance has initialized its own stack and native TLS. A signal
 * handler without such callbacks may nest this entry: its signal frame and
 * blocked mask are already installed, and the saved pt_regs below protects
 * the interrupted return work just as a nested real syscall does.
 * In particular, do not manufacture a gettid syscall: that would add seccomp
 * and ptrace events to ordinary computation and kill strict-seccomp tasks.
 */
__attribute__((export_name("user_poll"))) noinstr int
wasm_user_poll(void)
{
	struct pt_regs *regs = current_pt_regs();
	struct pt_regs saved;
	unsigned long sp = 0;
	int error;

	if (!current_thread_info()->in_user_context)
		return -EAGAIN;
	raw_local_irq_disable();
	enter_from_user_mode(regs);
	instrumentation_begin();
	saved = *regs;
	regs->user_mode = 0;
	regs->syscall_nr = -1;
	regs->restart_syscall_nr = -1;
	regs->syscall_return = 0;
	error = wasm_user_signal_stack_pointer(&sp);
	regs->user_sp = sp;
	if (!error) {
		/* Like a syscall entry, this proves a user quiescent state, but
		 * does not run syscall-specific tracing, policy or restart work. */
		rcu_note_context_switch(false);
		local_irq_enable();
		wasm_timer_check();
		wasm_service_remote_request(current);
		local_irq_disable();
		irqentry_exit_to_user_mode_prepare(regs);
	}
	/* Copy back while RCU is still watching and instrumentation is legal.
	 * The generic IRQ return helper's final transition follows this copy.
	 * An invalid user stack refuses without delivering a pending handler on
	 * a stale stack; the caller must report the execution-ABI failure. */
	*regs = saved;
	instrumentation_end();
	exit_to_user_mode();
	return error;
}

/* Private maintenance boundary for compiler polls inside loader-critical
 * user operations. Unlike user_poll(), this must not inspect the user
 * stack or run any user return work: a loader may have temporarily changed
 * tables and is not a safe point for signal delivery. It only lets RCU,
 * clockevent timers, and cooperative scheduling make progress. */
#define WASM_USER_MAINTENANCE_ALLOW_SCHEDULE 1U

static noinstr int wasm_user_maintenance(u32 flags)
{
	struct pt_regs *regs = current_pt_regs();
	struct pt_regs saved;
	bool allow_schedule = flags & WASM_USER_MAINTENANCE_ALLOW_SCHEDULE;

	if (flags & ~WASM_USER_MAINTENANCE_ALLOW_SCHEDULE)
		return -EINVAL;

	if (!current_thread_info()->in_user_context)
		return -EAGAIN;
	raw_local_irq_disable();
	enter_from_user_mode(regs);
	instrumentation_begin();
	saved = *regs;
	regs->user_mode = 0;
	regs->syscall_nr = -1;
	regs->restart_syscall_nr = -1;
	regs->syscall_return = 0;

	/* Mark the transition out of userspace only after generic entry has
	 * reactivated RCU, then service maintenance with IRQs enabled. */
	rcu_note_context_switch(false);
	/*
	 * Timer-only maintenance must leave NEED_RESCHED pending while IRQ
	 * handlers and RCU make progress.
	 */
	if (!allow_schedule)
		preempt_disable_notrace();
	local_irq_enable();
	wasm_timer_check();
	if (allow_schedule && need_resched())
		schedule();
	if (allow_schedule)
		wasm_worker_checkpoint_wait();

	/* Restore the interrupted user register image without running signal,
	 * ptrace, syscall-exit, or other user-return preparation. */
	local_irq_disable();
	if (!allow_schedule)
		preempt_enable_no_resched_notrace();
	*regs = saved;
	instrumentation_end();
	exit_to_user_mode();
	return 0;
}

/* Compiler/Worker-only maintenance selector: bit 0 permits schedule(). */
__attribute__((export_name("user_maintenance"))) noinstr int
wasm_user_maintenance_entry(int flags)
{
	return wasm_user_maintenance((u32)flags);
}

/* Hosts predating this reviewed nesting contract keep deferring handlers.
 * This private fixed-i32 capability does not alter the Linux syscall ABI. */
__attribute__((export_name("user_poll_nested"))) noinstr int
wasm_user_poll_nested(void)
{
	return 1;
}

/*
 * Fast read-only pre-check for cooperative user polling (linux_user_poll
 * poll_needed). Returns 0 when no signal, reschedule, worker barrier, IRQ,
 * remote-VM request, or periodic RCU/timer check is due.
 */
static DEFINE_PER_CPU(unsigned int, wasm_poll_skip_count);

__attribute__((export_name("user_poll_needed"))) noinstr int
wasm_user_poll_needed(void)
{
	struct mm_struct *mm;
	unsigned int skips;

	if (!current_thread_info()->in_user_context)
		return 0;
	if (read_thread_flags() &
	    (EXIT_TO_USER_MODE_WORK | _TIF_WASM_WORKER_BARRIER))
		return 1;
	if (wasm_has_pending_irq())
		return 1;
	mm = current->mm;
	if (mm && atomic_read(&mm->context.remote.state) != WASM_REMOTE_IDLE)
		return 1;
	/* Periodically enter user_poll so clockevent timers and RCU
	 * quiescent states stay responsive even in syscall-free loops. */
	skips = __this_cpu_inc_return(wasm_poll_skip_count);
	if ((skips & 31U) == 0)
		return 1;
	return 0;
}

/*
 * Monotonic generation counter incremented on every regular/shmem/tmpfs file
 * data or size mutation across the VM (starting at 1; 0 means unavailable),
 * plus a wait-free 512-bucket per-inode dirty 4 KiB page-span tracker so
 * NOMMU shared-file readers can skip unmodified inodes and refresh only
 * mutated page spans without scanning whole files.
 */
atomic64_t wasm_vfs_write_seq = ATOMIC64_INIT(1);

#define WASM_VFS_INO_BUCKETS 512U
#define WASM_VFS_INO_MASK (WASM_VFS_INO_BUCKETS - 1U)
#define WASM_VFS_SPAN_MAX_UNION_PAGES 64U

struct wasm_vfs_ino_slot {
	atomic_t write_lock;
	atomic_t gen;
	u64 ino;
	s64 seq;
	s64 prev_seq;
	u64 span; /* (page_count << 32) | page_start; 0 = full refresh */
};

static struct wasm_vfs_ino_slot wasm_vfs_ino_table[WASM_VFS_INO_BUCKETS];

static inline u32 wasm_vfs_ino_bucket(u64 ino)
{
	return (u32)((ino ^ (ino >> 12) ^ (ino >> 24)) & WASM_VFS_INO_MASK);
}

void wasm_note_vfs_modify_range(const struct inode *inode, loff_t pos, size_t len)
{
	struct wasm_vfs_ino_slot *slot;
	s64 new_seq;
	u64 ino;
	u64 new_span = 0;

	if (!inode || !S_ISREG(inode->i_mode))
		return;

	ino = (u64)inode->i_ino;
	if (len > 0 && pos >= 0) {
		u64 p0 = (u64)pos >> 12;
		u64 p1 = ((u64)pos + (u64)len - 1ULL) >> 12;
		if (p1 >= p0 && p1 < (1ULL << 32)) {
			u64 cnt = p1 - p0 + 1ULL;
			if (cnt < (1ULL << 32))
				new_span = (cnt << 32) | p0;
		}
	}

	slot = &wasm_vfs_ino_table[wasm_vfs_ino_bucket(ino)];
	while (atomic_cmpxchg_acquire(&slot->write_lock, 0, 1) != 0)
		cpu_relax();
	atomic_inc(&slot->gen);
	virt_wmb();

	new_seq = atomic64_inc_return(&wasm_vfs_write_seq);
	if (new_span != 0 && slot->ino == ino && slot->span != 0) {
		u64 old_p0 = slot->span & 0xFFFFFFFFULL;
		u64 old_p1 = old_p0 + (slot->span >> 32) - 1ULL;
		u64 new_p0 = new_span & 0xFFFFFFFFULL;
		u64 new_p1 = new_p0 + (new_span >> 32) - 1ULL;
		u64 u_p0 = min(old_p0, new_p0);
		u64 u_p1 = max(old_p1, new_p1);
		u64 u_cnt = u_p1 - u_p0 + 1ULL;
		if (u_cnt <= WASM_VFS_SPAN_MAX_UNION_PAGES) {
			slot->span = (u_cnt << 32) | u_p0;
			slot->seq = new_seq;
		} else {
			slot->prev_seq = slot->seq;
			slot->span = new_span;
			slot->seq = new_seq;
		}
	} else if (new_span != 0) {
		slot->prev_seq = slot->seq;
		slot->ino = ino;
		slot->span = new_span;
		slot->seq = new_seq;
	} else {
		slot->prev_seq = new_seq;
		slot->ino = ino;
		slot->span = 0;
		slot->seq = new_seq;
	}

	virt_wmb();
	atomic_inc(&slot->gen);
	atomic_set_release(&slot->write_lock, 0);
}

__attribute__((export_name("vfs_write_seq"))) noinstr s64
wasm_get_vfs_write_seq(void)
{
	return atomic64_read(&wasm_vfs_write_seq);
}

__attribute__((export_name("vfs_ino_write_seq"))) noinstr s64
wasm_vfs_ino_write_seq(s64 ino)
{
	struct wasm_vfs_ino_slot *slot = &wasm_vfs_ino_table[wasm_vfs_ino_bucket((u64)ino)];
	int g1 = atomic_read(&slot->gen);
	s64 seq;

	if (g1 & 1)
		return atomic64_read(&wasm_vfs_write_seq);
	virt_rmb();
	seq = READ_ONCE(slot->seq);
	virt_rmb();
	if (atomic_read(&slot->gen) != g1)
		return atomic64_read(&wasm_vfs_write_seq);
	return seq;
}

__attribute__((export_name("vfs_ino_dirty_span"))) noinstr s64
wasm_vfs_ino_dirty_span(s64 ino, s64 since_seq)
{
	struct wasm_vfs_ino_slot *slot = &wasm_vfs_ino_table[wasm_vfs_ino_bucket((u64)ino)];
	int g1 = atomic_read(&slot->gen);
	u64 s_ino, s_span;
	s64 s_seq, s_prev;

	if (g1 & 1)
		return -1;
	virt_rmb();
	s_seq = READ_ONCE(slot->seq);
	s_prev = READ_ONCE(slot->prev_seq);
	s_ino = READ_ONCE(slot->ino);
	s_span = READ_ONCE(slot->span);
	virt_rmb();
	if (atomic_read(&slot->gen) != g1)
		return -1;

	if (s_seq <= since_seq)
		return 0;
	if (s_ino == (u64)ino && s_prev <= since_seq && s_span != 0)
		return (s64)s_span;
	return -1;
}

SYSCALL_DEFINE0(wasm_shm_unavailable)
{
	return -ENOSYS;
}

/* Private execution query, not a user import or a syscall. An adapter must
 * route restricted calls through wasm_syscall before inspecting user memory,
 * rejecting arguments, or starting a continuation. The ordinary kernel entry
 * then performs ptrace/seccomp handling; the host does not implement policy.
 */
__attribute__((export_name("seccomp_strict"))) int
wasm_seccomp_strict(void)
{
#ifdef CONFIG_SECCOMP
	return READ_ONCE(current->seccomp.mode) == SECCOMP_MODE_STRICT;
#else
	return 0;
#endif
}

/* Private execution boundary: a user allocator can re-enter a live kernel
 * callback. Restore its caller's IRQ state before resuming that callback,
 * not after the outer syscall has already performed post-callback cleanup. */
__attribute__((export_name("callback_irq_save"))) unsigned int
wasm_callback_irq_save(void)
{
	return (unsigned int)arch_local_save_flags();
}

__attribute__((export_name("callback_irq_restore"))) void
wasm_callback_irq_restore(unsigned int flags)
{
	unsigned long irqflags = flags;

	local_irq_restore(irqflags);
}

/* WASM_BRK_SYSCALL_BEGIN */
/* Standard brk over the existing process-owned direct heap, never an MMU. */
SYSCALL_DEFINE1(wasm_brk, unsigned long, requested)
{
	struct mm_struct *mm = current->mm;
	u64 layout[3]; /* initial break, static data start/end */
	unsigned long old, updated, limit, pages;
	long result;
	int error;

	if (!mm)
		return -ENOMEM;
	/* No kernel lock may span a user callback: mutex wakeups and signals
	 * can re-enter Linux. Layout is immutable; the allocator's own state
	 * mutex serializes the monotonic break and its memory.grow operation. */
	error = wasm_user_brk_layout(layout);
	if (error)
		return error;
	if (layout[0] > TASK_SIZE || layout[2] > layout[0] ||
	    layout[1] > layout[2] || !layout[0])
		return -EFAULT;
	old = wasm_user_brk_update(0);
	if (old < layout[0] || old > TASK_SIZE)
		return -EFAULT;
	result = old;
	/* The allocator owns mmap backing in the same monotonic arena. Refuse
	 * shrink/replacement rather than making those live allocations overlap.
	 * Like Linux brk, a refused change returns the unchanged break, not errno. */
	if (!requested || requested <= old || requested > TASK_SIZE ||
	    requested >= (unsigned long)-4095)
		goto out;
	if (check_data_rlimit(rlimit(RLIMIT_DATA), requested, layout[0],
			      layout[2], layout[1]))
		goto out;
	limit = rlimit(RLIMIT_AS);
	pages = requested / PAGE_SIZE + !!(requested % PAGE_SIZE);
	if (limit != RLIM_INFINITY && pages > limit / PAGE_SIZE)
		goto out;
	updated = wasm_user_brk_update(requested);
	if (updated < old || updated > TASK_SIZE)
		return -EFAULT;
	result = updated;
out:
	/* A later callback may finish before this frame resumes. Publish a
	 * high-water break so an older observation cannot undo its record. */
	spin_lock(&mm->arg_lock);
	mm->start_brk = layout[0];
	mm->start_data = layout[1];
	mm->end_data = layout[2];
	if (mm->brk < (unsigned long)result)
		mm->brk = result;
	spin_unlock(&mm->arg_lock);
	return result;
}
/* WASM_BRK_SYSCALL_END */

SYSCALL_DEFINE1(set_thread_area, unsigned long, addr)
{
	struct thread_info *ti = task_thread_info(current);
	ti->tp_value = addr;
	return 0;
}

/*
 * CONFIG_MMU remains disabled.  These wrappers deliberately implement only
 * direct, anonymous mappings: the returned number is an ordinary offset in
 * the caller's WebAssembly.Memory and needs no address translation.  The
 * process-local runtime owns the allocator because it already owns brk and is
 * the only layer that can prevent the two direct allocation paths from
 * overlapping.
 */
SYSCALL_DEFINE6(wasm_mmap, unsigned long, addr, size_t, len, unsigned long, prot,
		unsigned long, flags, long, fd, unsigned long, pgoff)
{
	/* Resident private backing satisfies population hints. Stack and the
	 * historical executable/deny-write hints do not grant page permissions. */
	const unsigned long advisory_flags = MAP_NORESERVE | MAP_POPULATE |
		MAP_NONBLOCK | MAP_STACK | MAP_DENYWRITE | MAP_EXECUTABLE |
		MAP_LOCKED;
	const unsigned long supported_flags = MAP_PRIVATE | MAP_ANONYMOUS |
		MAP_FIXED | MAP_FIXED_NOREPLACE | advisory_flags;

	if (!(flags & MAP_ANONYMOUS)) {
		long uring_ret = wasm_io_uring_mmap(addr, len, prot, flags, fd,
						      pgoff);
		if (uring_ret != -ENOIOCTLCMD)
			return uring_ret;
	}
#ifdef CONFIG_WASM_FILE_MMAP
	if (!(flags & MAP_ANONYMOUS))
		return wasm_mmap_file(addr, len, prot, flags, fd, pgoff);
#endif
	/* mmap uses byte offsets on wasm64; mmap2 uses 4096-byte units on
	 * wasm32 even though a Wasm page is 64 KiB. Preserve the Linux entry
	 * alignment check before ignoring the offset of anonymous backing. */
#ifdef CONFIG_64BIT
	if (!PAGE_ALIGNED(pgoff))
		return -EINVAL;
#else
	if (pgoff & ((PAGE_SIZE >> 12) - 1))
		return -EINVAL;
#endif
	if (!len || (flags & MAP_TYPE) != MAP_PRIVATE ||
	    !(flags & MAP_ANONYMOUS))
		return -EINVAL;
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && !addr)
		return -ENOMEM;
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && !PAGE_ALIGNED(addr))
		return -EINVAL;
	/* Like NOMMU private copies, a read-only or PROT_NONE request does not
	 * imply enforced hardware protection. WRITE implies READ in direct
	 * linear memory. Never pretend to supply guard traps, read isolation
	 * or code loading. */
	if ((flags & ~supported_flags) ||
	    (prot & ~(PROT_READ | PROT_WRITE)))
		return -EINVAL;
	/* Older execution allocators admit READ or READ|WRITE only. */
	if (prot & PROT_WRITE)
		prot |= PROT_READ;
	if (len > ULONG_MAX - (PAGE_SIZE - 1))
		return -ENOMEM;
	if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) &&
	    (addr >= TASK_SIZE || ALIGN(len, PAGE_SIZE) > TASK_SIZE - addr))
		return -ENOMEM;
	if ((flags & MAP_LOCKED) && !capable(CAP_IPC_LOCK)) {
		unsigned long lock_limit = rlimit(RLIMIT_MEMLOCK);

		if (!lock_limit)
			return -EPERM;
		if (ALIGN(len, PAGE_SIZE) > lock_limit)
			return -ENOMEM;
	}
	if ((flags & MAP_FIXED) && !(flags & MAP_FIXED_NOREPLACE))
		return wasm_user_mmap_fixed(addr, ALIGN(len, PAGE_SIZE));
	/* NOREPLACE takes priority even when the caller also supplies FIXED.
	 * Normalize advisory bits and ignored anonymous fd/offset for old allocators. */
	flags &= ~(MAP_FIXED | advisory_flags);
	fd = -1;
	pgoff = 0;

	return wasm_user_mmap(addr, ALIGN(len, PAGE_SIZE), prot, flags, fd,
				 pgoff);
}

/* Direct linear memory has no movable page tables. The process allocator
 * owns reservations shared with brk; it validates ownership and performs any
 * admitted anonymous copy before publishing the replacement record. */
SYSCALL_DEFINE5(wasm_mremap, unsigned long, addr, unsigned long, old_len,
	       unsigned long, new_len, unsigned long, flags,
	       unsigned long, new_addr)
{
	unsigned long old_rounded, new_rounded, end;

	if (!PAGE_ALIGNED(addr) || !new_len || (flags & ~7UL) ||
	    ((flags & (MREMAP_FIXED | MREMAP_DONTUNMAP)) && !(flags & MREMAP_MAYMOVE)))
		return -EINVAL;
	if ((flags & MREMAP_FIXED) && !PAGE_ALIGNED(new_addr))
		return -EINVAL;
	/* Linux's old_len=0 shared alias operation is not a private direct copy. */
	if (!old_len)
		return -EOPNOTSUPP;
	if (check_add_overflow(old_len, PAGE_SIZE - 1, &old_rounded))
		return -EINVAL;
	if (check_add_overflow(new_len, PAGE_SIZE - 1, &new_rounded))
		return -ENOMEM;
	old_rounded &= PAGE_MASK;
	new_rounded &= PAGE_MASK;
	if ((flags & MREMAP_DONTUNMAP) && old_rounded != new_rounded)
		return -EINVAL;
	if (check_add_overflow(addr, old_rounded, &end) || end > TASK_SIZE)
		return -EFAULT;
	if (new_rounded > TASK_SIZE)
		return -ENOMEM;
	if (flags & MREMAP_FIXED) {
		if (!new_addr || new_addr > TASK_SIZE || new_rounded > TASK_SIZE - new_addr)
			return -ENOMEM;
		if (new_addr < end && addr < new_addr + new_rounded)
			return -EINVAL;
		if (flags & MREMAP_DONTUNMAP)
			return wasm_user_mremap_dontunmap(addr, old_rounded,
							     new_rounded, flags,
							     new_addr);
		return wasm_user_mremap_fixed(addr, old_rounded, new_rounded, new_addr);
	}
	if (flags & MREMAP_DONTUNMAP)
		return wasm_user_mremap_dontunmap(addr, old_rounded,
							     new_rounded, flags,
							     new_addr);
	return wasm_user_mremap(addr, old_rounded, new_rounded, flags);
}

/* Direct linear memory has no hardware page protection bits. Validate
 * alignment, supported flags and complete mapping coverage via the user
 * allocator span query; unsupported PROT_EXEC or unmapped holes fail cleanly. */
static long wasm_do_mprotect(unsigned long addr, size_t len, unsigned long prot)
{
	unsigned long rounded, cursor, end;

	if (!PAGE_ALIGNED(addr) || (prot & ~(PROT_READ | PROT_WRITE)))
		return -EINVAL;
	if (!len)
		return 0;
	if (check_add_overflow(len, PAGE_SIZE - 1, &rounded))
		return -ENOMEM;
	rounded &= PAGE_MASK;
	if (check_add_overflow(addr, rounded, &end) || end > TASK_SIZE)
		return -ENOMEM;

	cursor = addr;
	while (cursor < end) {
		unsigned long remaining = (end - cursor) >> PAGE_SHIFT;
		long span = wasm_user_mmap_query_span(cursor, remaining);

		if (!span)
			return -ENOMEM;
		if (span < 0)
			return span;
		if ((unsigned long)span > remaining)
			span = remaining;
		cursor += (unsigned long)span << PAGE_SHIFT;
	}
	return 0;
}

SYSCALL_DEFINE3(wasm_mprotect, unsigned long, addr, size_t, len, int, prot)
{
	return wasm_do_mprotect(addr, len, (unsigned long)prot);
}

SYSCALL_DEFINE4(wasm_pkey_mprotect, unsigned long, start, size_t, len,
		unsigned long, prot, int, pkey)
{
	if (pkey != -1 && pkey != 0)
		return -EINVAL;
	return wasm_do_mprotect(start, len, prot);
}

SYSCALL_DEFINE2(wasm_pkey_alloc, unsigned long, flags, unsigned long, init_val)
{
	if (flags || (init_val & ~(PKEY_DISABLE_ACCESS | PKEY_DISABLE_WRITE)))
		return -EINVAL;
	return -ENOSPC;
}

SYSCALL_DEFINE1(wasm_pkey_free, int, pkey)
{
	return -EINVAL;
}

/* Direct linear memory pages are non-swappable and already resident in Wasm
 * linear memory. Validate alignment, address bounds, RLIMIT_MEMLOCK, and
 * complete mapping coverage via the user allocator span query. */
static long wasm_validate_mlock_range(unsigned long start, size_t len,
				      bool check_rlimit)
{
	unsigned long addr, rounded, end, cursor;
	unsigned long lock_limit;

	if (!len)
		return 0;

	addr = start & PAGE_MASK;
	if (check_add_overflow(len, (start & ~PAGE_MASK) + PAGE_SIZE - 1,
			       &rounded))
		return -ENOMEM;
	rounded &= PAGE_MASK;
	if (check_add_overflow(addr, rounded, &end) || end > TASK_SIZE)
		return -ENOMEM;

	if (check_rlimit && !capable(CAP_IPC_LOCK)) {
		lock_limit = rlimit(RLIMIT_MEMLOCK);
		if (!lock_limit)
			return -EPERM;
		if (rounded > lock_limit)
			return -ENOMEM;
	}

	cursor = addr;
	while (cursor < end) {
		unsigned long remaining = (end - cursor) >> PAGE_SHIFT;
		long span = wasm_user_mmap_query_span(cursor, remaining);

		if (!span)
			return -ENOMEM;
		if (span < 0)
			return span;
		if ((unsigned long)span > remaining)
			span = remaining;
		cursor += (unsigned long)span << PAGE_SHIFT;
	}
	return 0;
}

SYSCALL_DEFINE3(wasm_mseal, unsigned long, start, size_t, len,
		unsigned long, flags)
{
	unsigned long rounded, end;

	if (flags || !PAGE_ALIGNED(start))
		return -EINVAL;
	if (!len)
		return 0;
	if (check_add_overflow(len, PAGE_SIZE - 1, &rounded))
		return -ENOMEM;
	rounded &= PAGE_MASK;
	if (check_add_overflow(start, rounded, &end) || end > TASK_SIZE)
		return -ENOMEM;
	return wasm_validate_mlock_range(start, rounded, false);
}

SYSCALL_DEFINE3(wasm_map_shadow_stack, unsigned long, addr,
		unsigned long, size, unsigned int, flags)
{
	unsigned long rounded;

	if (flags & ~0x1U)
		return -EINVAL;
	if (!size || (size & 7UL))
		return -EINVAL;
	if (check_add_overflow(size, PAGE_SIZE - 1, &rounded))
		return -ENOMEM;
	if (addr && !PAGE_ALIGNED(addr))
		return -EINVAL;
	return -EOPNOTSUPP;
}

SYSCALL_DEFINE2(wasm_mlock, unsigned long, start, size_t, len)
{
	return wasm_validate_mlock_range(start, len, true);
}

SYSCALL_DEFINE3(wasm_mlock2, unsigned long, start, size_t, len, int, flags)
{
	if (flags & ~MLOCK_ONFAULT)
		return -EINVAL;
	return wasm_validate_mlock_range(start, len, true);
}

SYSCALL_DEFINE2(wasm_munlock, unsigned long, start, size_t, len)
{
	return wasm_validate_mlock_range(start, len, false);
}

SYSCALL_DEFINE1(wasm_mlockall, int, flags)
{
	if (!flags || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) ||
	    flags == MCL_ONFAULT)
		return -EINVAL;
	if (!capable(CAP_IPC_LOCK) && !rlimit(RLIMIT_MEMLOCK))
		return -EPERM;
	return 0;
}

SYSCALL_DEFINE0(wasm_munlockall)
{
	return 0;
}

/* No VMA or file writeback is invented here. All supported direct mappings
 * are private; the process allocator must authenticate complete coverage. */
SYSCALL_DEFINE3(wasm_msync, unsigned long, addr, size_t, len, int, flags)
{
	unsigned long rounded, end;

	if (!PAGE_ALIGNED(addr) || (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
	    ((flags & MS_ASYNC) && (flags & MS_SYNC)))
		return -EINVAL;
	if (!len)
		return 0;
	if (check_add_overflow(len, PAGE_SIZE - 1, &rounded))
		return -ENOMEM;
	rounded &= PAGE_MASK;
	if (check_add_overflow(addr, rounded, &end) || end > TASK_SIZE)
		return -ENOMEM;
	return wasm_user_msync(addr, rounded, flags);
}

/* These hints apply only to registered direct mappings. DONTNEED and FREE
 * discard anonymous bytes, not address reservations or Wasm memory capacity.
 * FREE permits immediate discard; the direct allocator chooses that policy. */
static long wasm_do_madvise_range(unsigned long addr, size_t len, int advice)
{
	unsigned long rounded, end;

	if (!PAGE_ALIGNED(addr) ||
	    check_add_overflow(len, PAGE_SIZE - 1, &rounded))
		return -EINVAL;
	if (!len)
		return 0;
	rounded &= PAGE_MASK;
	if (check_add_overflow(addr, rounded, &end))
		return -EINVAL;
	if (end > TASK_SIZE)
		return -ENOMEM;

	if ((advice >= MADV_NORMAL && advice <= MADV_DONTNEED) ||
	    advice == MADV_FREE || advice == MADV_WIPEONFORK ||
	    advice == MADV_KEEPONFORK)
		return wasm_user_madvise(addr, rounded, advice);

	if (advice == MADV_DONTNEED_LOCKED)
		return wasm_user_madvise(addr, rounded, MADV_DONTNEED);

	switch (advice) {
	case MADV_COLD:
	case MADV_PAGEOUT:
	case MADV_POPULATE_READ:
	case MADV_POPULATE_WRITE:
	case MADV_DONTDUMP:
	case MADV_DODUMP:
	case MADV_HUGEPAGE:
	case MADV_NOHUGEPAGE:
	case MADV_MERGEABLE:
	case MADV_UNMERGEABLE:
	case MADV_COLLAPSE:
		return wasm_validate_mlock_range(addr, rounded, false);
	default:
		return -EINVAL;
	}
}

SYSCALL_DEFINE3(wasm_madvise, unsigned long, addr, size_t, len, int, advice)
{
	return wasm_do_madvise_range(addr, len, advice);
}

SYSCALL_DEFINE5(wasm_process_madvise, int, pidfd,
		const struct iovec __user *, vec, size_t, vlen,
		int, behavior, unsigned int, flags)
{
	struct pid *pid;
	struct task_struct *task;
	unsigned int f_flags = 0;
	ssize_t total = 0;
	size_t i;

	if (flags != 0 || vlen > UIO_MAXIOV)
		return -EINVAL;
	switch (behavior) {
	case MADV_COLD:
	case MADV_PAGEOUT:
	case MADV_WILLNEED:
	case MADV_COLLAPSE:
	case MADV_DONTNEED:
	case MADV_DONTNEED_LOCKED:
	case MADV_FREE:
	case MADV_POPULATE_READ:
	case MADV_POPULATE_WRITE:
		break;
	default:
		return -EINVAL;
	}
	if (!vlen)
		return 0;

	pid = pidfd_get_pid(pidfd, &f_flags);
	if (IS_ERR(pid))
		return PTR_ERR(pid);
	task = get_pid_task(pid, PIDTYPE_PID);
	put_pid(pid);
	if (!task)
		return -ESRCH;
	if (task->mm != current->mm) {
		put_task_struct(task);
		return -EOPNOTSUPP;
	}
	put_task_struct(task);

	for (i = 0; i < vlen; i++) {
		struct iovec iov;
		long ret;

		if (copy_from_user(&iov, &vec[i], sizeof(iov)))
			return total ? total : -EFAULT;
		if (!iov.iov_len)
			continue;
		ret = wasm_do_madvise_range((unsigned long)iov.iov_base,
					    iov.iov_len, behavior);
		if (ret < 0)
			return total ? total : ret;
		if (check_add_overflow(total, (ssize_t)iov.iov_len, &total))
			return total ? total : -EINVAL;
	}
	return total;
}

SYSCALL_DEFINE2(wasm_process_mrelease, int, pidfd, unsigned int, flags)
{
	struct pid *pid;
	struct task_struct *task;
	unsigned int f_flags = 0;

	if (flags)
		return -EINVAL;

	pid = pidfd_get_pid(pidfd, &f_flags);
	if (IS_ERR(pid))
		return PTR_ERR(pid);
	task = get_pid_task(pid, PIDTYPE_PID);
	put_pid(pid);
	if (!task)
		return -ESRCH;
	if (!(task->flags & PF_EXITING)) {
		put_task_struct(task);
		return -EINVAL;
	}
	put_task_struct(task);
	return 0;
}

SYSCALL_DEFINE2(wasm_munmap, unsigned long, addr, size_t, len)
{
	unsigned long rounded;

	if (!PAGE_ALIGNED(addr) || !len ||
	    check_add_overflow(len, PAGE_SIZE - 1, &rounded))
		return -EINVAL;
	rounded &= PAGE_MASK;
	if (check_add_overflow(addr, rounded, &addr) || addr > TASK_SIZE)
		return -EINVAL;

	wasm_io_uring_munmap(current->mm, addr - rounded, rounded);
	return wasm_user_munmap(addr - rounded, rounded);
}

#ifdef CONFIG_WASM_MMAP_COPY_TEST
/* Bounded, kernel-owned synthetic data; no file read or asynchronous producer.
 * Keep ownership until the allocator's synchronous copy/publication returns. */
SYSCALL_DEFINE1(wasm_mmap_copy_test, unsigned long, length)
{
	const unsigned long rounded = 2 * PAGE_SIZE;
	u8 *staging;
	unsigned long i;
	long result;

	if (length > rounded)
		return -EINVAL;
	staging = kmalloc(rounded, GFP_KERNEL);
	if (!staging)
		return -ENOMEM;
	for (i = 0; i < length; i++)
		staging[i] = (u8)(i * 37 + 11);
	result = wasm_user_mmap_init_map(rounded, staging, length);
	kfree(staging);
	return result;
}
#endif

__attribute__((export_name("get_thread_area"))) unsigned long
wasm_get_thread_area(void)
{
	struct thread_info *ti = task_thread_info(current);
	return ti->tp_value;
}

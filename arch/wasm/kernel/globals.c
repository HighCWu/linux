// SPDX-License-Identifier: GPL-2.0
#include <asm/smp.h>
#include <asm/asm.h>
#include <asm/globals.h>
#include <asm/irq.h>
#include <asm/page.h>
#include <asm/percpu.h>
#include <asm/thread_info.h>
#include <linux/cache.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/screen_info.h>

unsigned long init_stack[THREAD_SIZE / sizeof(unsigned long)] = { 0 };
struct task_struct *current_tasks[NR_CPUS] = { 0 };

struct screen_info screen_info = {};

static bool wasm_percpu_ready;
static int wasm_smp_enabled;

__asm__(".globl current_cpu\n"
	"current_cpu:\n"
	".globl current_task\n"
	"current_task:\n"
	".globl thread_done\n"
	"thread_done:\n"
	".globl current_irqflags\n"
	"current_irqflags:\n"
	".globl current_percpu_offset\n"
	"current_percpu_offset:\n"
	".globl current_irq_summary\n"
	"current_irq_summary:\n"
	".globl current_wasm_timer\n"
	"current_wasm_timer:\n"
	".globl current_smp_active\n"
	"current_smp_active:\n"
	".globl current_leaf0_root_up\n"
	"current_leaf0_root_up:\n"
	".globl current_syscall_countdown\n"
	"current_syscall_countdown:\n"
	".globl current_direct_syscall_flags\n"
	"current_direct_syscall_flags:\n"
	".globl current_direct_syscall_refresh_gettid\n"
	"current_direct_syscall_refresh_gettid:\n"
	".globl current_direct_syscall_saved_sp\n"
	"current_direct_syscall_saved_sp:\n"
	".globl current_worker_checkpoint_unjoined\n"
	"current_worker_checkpoint_unjoined:\n");

static inline void wasm_update_leaf0_root_up(struct task_struct *task)
{
	struct pid *pid = task ? task->thread_pid : NULL;

	set_current_leaf0_root_up(!READ_ONCE(wasm_smp_enabled) && pid &&
				  pid->level == 0);
}

void wasm_enable_smp(void)
{
	WRITE_ONCE(wasm_smp_enabled, 1);
	set_current_smp_active(1);
	set_current_leaf0_root_up(0);
}

void wasm_refresh_cpu_globals(int cpu)
{
	set_current_percpu_offset(__per_cpu_offset[cpu]);
	set_current_irq_summary(wasm_cpu_irq_summary_ptr(cpu));
	set_current_wasm_timer(wasm_cpu_timer_ptr(cpu));
	set_current_smp_active(READ_ONCE(wasm_smp_enabled));
	wasm_update_leaf0_root_up(current_tasks[cpu]);
}

void wasm_mark_percpu_ready(void)
{
	wasm_percpu_ready = true;
	wasm_refresh_cpu_globals(0);
}

void set_current_cpu(int cpu)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_cpu" ::"r"(cpu));
	if (wasm_percpu_ready && cpu >= 0)
		wasm_refresh_cpu_globals(cpu);
}

void set_current_task(struct task_struct *task)
{
	current_tasks[raw_smp_processor_id()] = task;
	__asm__ volatile("local.get %0\n"
			 "global.set current_task" ::"r"(task));
	wasm_update_leaf0_root_up(task);
}

struct task_struct *get_current_task_on(int cpu)
{
	return current_tasks[cpu];
}

__attribute__((export_name("direct_syscall_set_flag_bit_v1"))) void
wasm_direct_syscall_set_flag_bit(u32 mask, int set)
{
	u32 flags = get_direct_syscall_flags();

	if (set)
		flags |= mask;
	else
		flags &= ~mask;
	set_direct_syscall_flags(flags);
	if (mask & 2u)
		set_current_worker_checkpoint_unjoined(set ? 0u : 1u);
}

__attribute__((export_name("direct_syscall_get_flags_v1"))) u32
wasm_direct_syscall_get_flags(void)
{
	return get_direct_syscall_flags();
}

__attribute__((export_name("direct_syscall_set_refresh_gettid_v1"))) void
wasm_direct_syscall_set_refresh_gettid(u32 val)
{
	set_direct_syscall_refresh_gettid(val);
}

__attribute__((export_name("direct_syscall_recover_v1"))) int
wasm_direct_syscall_recover(void)
{
	u32 flags = get_direct_syscall_flags();

	if ((flags & 1u) == 0)
		return 0;
	set_stack_pointer(get_direct_syscall_saved_sp());
	set_direct_syscall_flags(flags & ~1u);
	return 1;
}

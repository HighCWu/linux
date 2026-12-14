/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_GLOBALS_H
#define _WASM_GLOBALS_H

#include <asm/asm.h>
#include <linux/types.h>

#ifndef __ASSEMBLER__

__asm__(".globaltype __stack_pointer, " WASM_PTR_TYPE "\n"
	".globaltype current_cpu, i32\n"
	".globaltype current_task, " WASM_PTR_TYPE "\n"
	".globaltype thread_done, i32\n"
	".globaltype current_irqflags, i32\n"
	".globaltype current_percpu_offset, " WASM_PTR_TYPE "\n"
	".globaltype current_irq_summary, " WASM_PTR_TYPE "\n"
	".globaltype current_wasm_timer, " WASM_PTR_TYPE "\n"
	".globaltype current_smp_active, i32\n"
	".globaltype current_leaf0_root_up, i32\n"
	".globaltype current_syscall_countdown, i32\n"
	".globaltype current_direct_syscall_flags, i32\n"
	".globaltype current_direct_syscall_refresh_gettid, i32\n"
	".globaltype current_direct_syscall_saved_sp, " WASM_PTR_TYPE "\n"
	".globaltype current_worker_checkpoint_unjoined, i32\n");

static inline __attribute__((always_inline)) void set_stack_pointer(void *ptr)
{
	__asm__ volatile("local.get %0\n"
			 "global.set __stack_pointer" ::"r"(ptr));
}

static inline __attribute__((always_inline)) void *get_stack_pointer(void)
{
	void *ptr;
	__asm__ volatile("global.get __stack_pointer\n"
			 "local.set %0"
			 : "=r"(ptr));
	return ptr;
}

static inline __attribute__((always_inline)) int get_current_cpu(void)
{
	int cpu;
	__asm__ volatile("global.get current_cpu\n"
			 "local.set %0"
			 : "=r"(cpu));
	return cpu;
}

struct task_struct;

static inline __attribute__((always_inline)) struct task_struct *
get_current_task(void)
{
	struct task_struct *task;
	__asm__ volatile("global.get current_task\n"
			 "local.set %0"
			 : "=r"(task));
	return task;
}

static inline __attribute__((always_inline)) u32 get_current_irqflags(void)
{
	u32 flags;
	__asm__ volatile("global.get current_irqflags\n"
			 "local.set %0"
			 : "=r"(flags));
	return flags;
}

static inline __attribute__((always_inline)) void
set_current_irqflags(u32 flags)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_irqflags" ::"r"(flags));
}

static inline __attribute__((always_inline)) unsigned long
get_current_percpu_offset(void)
{
	unsigned long offset;
	__asm__ volatile("global.get current_percpu_offset\n"
			 "local.set %0"
			 : "=r"(offset));
	return offset;
}

static inline __attribute__((always_inline)) void
set_current_percpu_offset(unsigned long offset)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_percpu_offset" ::"r"(offset));
}

static inline __attribute__((always_inline)) void *
get_current_irq_summary(void)
{
	void *ptr;
	__asm__ volatile("global.get current_irq_summary\n"
			 "local.set %0"
			 : "=r"(ptr));
	return ptr;
}

static inline __attribute__((always_inline)) void
set_current_irq_summary(void *ptr)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_irq_summary" ::"r"(ptr));
}

static inline __attribute__((always_inline)) void *
get_current_wasm_timer(void)
{
	void *ptr;
	__asm__ volatile("global.get current_wasm_timer\n"
			 "local.set %0"
			 : "=r"(ptr));
	return ptr;
}

static inline __attribute__((always_inline)) void
set_current_wasm_timer(void *ptr)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_wasm_timer" ::"r"(ptr));
}

static inline __attribute__((always_inline)) void wasm_set_thread_done(int done)
{
	__asm__ volatile("local.get %0\n"
			 "global.set thread_done" ::"r"(done));
}

static inline __attribute__((always_inline)) int wasm_get_thread_done(void)
{
	int done;
	__asm__ volatile("global.get thread_done\n"
			 "local.set %0"
			 : "=r"(done));
	return done;
}

static inline __attribute__((always_inline)) int get_current_smp_active(void)
{
	int active;
	__asm__ volatile("global.get current_smp_active\n"
			 "local.set %0"
			 : "=r"(active));
	return active;
}

static inline __attribute__((always_inline)) void
set_current_smp_active(int active)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_smp_active" ::"r"(active));
}

static inline __attribute__((always_inline)) int get_current_leaf0_root_up(void)
{
	int fast;
	__asm__ volatile("global.get current_leaf0_root_up\n"
			 "local.set %0"
			 : "=r"(fast));
	return fast;
}

static inline __attribute__((always_inline)) void
set_current_leaf0_root_up(int fast)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_leaf0_root_up" ::"r"(fast));
}

static inline __attribute__((always_inline)) u32
get_current_syscall_countdown(void)
{
	u32 count;
	__asm__ volatile("global.get current_syscall_countdown\n"
			 "local.set %0"
			 : "=r"(count));
	return count;
}

static inline __attribute__((always_inline)) void
set_current_syscall_countdown(u32 count)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_syscall_countdown" ::"r"(count));
}

static inline __attribute__((always_inline)) u32
get_direct_syscall_flags(void)
{
	u32 flags;
	__asm__ volatile("global.get current_direct_syscall_flags\n"
			 "local.set %0"
			 : "=r"(flags));
	return flags;
}

static inline __attribute__((always_inline)) void
set_direct_syscall_flags(u32 flags)
{
	__asm__ volatile("local.get %0\n"
			 "global.set current_direct_syscall_flags" ::"r"(flags));
}

static inline __attribute__((always_inline)) u32
get_direct_syscall_refresh_gettid(void)
{
	u32 val;
	__asm__ volatile("global.get current_direct_syscall_refresh_gettid\n"
			 "local.set %0"
			 : "=r"(val));
	return val;
}

static inline __attribute__((always_inline)) void
set_direct_syscall_refresh_gettid(u32 val)
{
	__asm__ volatile(
		"local.get %0\n"
		"global.set current_direct_syscall_refresh_gettid" ::"r"(val));
}

static inline __attribute__((always_inline)) void *
get_direct_syscall_saved_sp(void)
{
	void *ptr;
	__asm__ volatile("global.get current_direct_syscall_saved_sp\n"
			 "local.set %0"
			 : "=r"(ptr));
	return ptr;
}

static inline __attribute__((always_inline)) void
set_direct_syscall_saved_sp(void *ptr)
{
	__asm__ volatile(
		"local.get %0\n"
		"global.set current_direct_syscall_saved_sp" ::"r"(ptr));
}

static inline __attribute__((always_inline)) u32
get_current_worker_checkpoint_unjoined(void)
{
	u32 val;
	__asm__ volatile("global.get current_worker_checkpoint_unjoined\n"
			 "local.set %0"
			 : "=r"(val));
	return val;
}

static inline __attribute__((always_inline)) void
set_current_worker_checkpoint_unjoined(u32 val)
{
	__asm__ volatile(
		"local.get %0\n"
		"global.set current_worker_checkpoint_unjoined" ::"r"(val));
}

void set_current_cpu(int cpu);
void set_current_task(struct task_struct *task);
struct task_struct *get_current_task_on(int cpu);
void wasm_refresh_cpu_globals(int cpu);
void wasm_mark_percpu_ready(void);
void wasm_enable_smp(void);

#endif /* !__ASSEMBLER__ */

#endif

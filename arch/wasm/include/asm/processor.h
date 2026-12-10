#ifndef _WASM_PROCESSOR_H
#define _WASM_PROCESSOR_H

#include <asm/bug.h>
#include <asm/current.h>
#include <asm/globals.h>
#include <asm/thread_info.h>
#include <asm/wasm_imports.h>

struct task_struct;

void cpu_relax(void);

#define current_text_addr() wasm_kernel_return_address(-1)

static inline unsigned long thread_saved_pc(struct task_struct *tsk)
{
	BUG();
	return 0;
}

static inline void prepare_to_copy(struct task_struct *tsk)
{
	BUG();
}

static inline unsigned long __get_wchan(struct task_struct *p)
{
	/* Wasm does not expose kernel stack unwinding for /proc/<pid>/wchan. */
	return 0;
}

static inline void flush_thread(void)
{
	/* The old image's TLS is no longer part of the new address space.
	 * Reset only at exec commit; failed image preparation must retain it. */
	current_thread_info()->tp_value = 0;
}

struct thread_struct {};

#define INIT_THREAD \
	{           \
	}

#define task_pt_regs(task) ((struct pt_regs *)(task->stack + THREAD_SIZE) - 1)

#ifdef CONFIG_64BIT
#define TASK_SIZE (1UL << 34)
#else
#define TASK_SIZE U32_MAX
#endif

#define TASK_UNMAPPED_BASE 0

#define KSTK_EIP(tsk) (0)
#define KSTK_ESP(tsk) (0)

#define on_thread_stack() \
	((unsigned long)get_stack_pointer() - (unsigned long)current->stack < THREAD_SIZE)

#endif

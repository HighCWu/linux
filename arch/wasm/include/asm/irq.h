#ifndef _WASM_IRQ_H
#define _WASM_IRQ_H

#include <linux/types.h>

#define IPI_IRQ 1
#define TIMER_IRQ 2
#define FIRST_EXT_IRQ 3
#define NR_IRQS 256

#define WASM_TIMER_SYSCALL_BUDGET 4096U

struct wasm_cpu_timer {
	u64 deadline_ns;
	u32 syscall_countdown;
};

int wasm_alloc_irq(void);
void wasm_free_irq(int irq);
u64 wasm_get_timer_deadline(void);
void wasm_timer_check(void);
void wasm_timer_check_syscall(void);
bool wasm_has_pending_irq(void);
void *wasm_cpu_irq_summary_ptr(int cpu);
void *wasm_cpu_timer_ptr(int cpu);

#include <asm-generic/irq.h>

#endif

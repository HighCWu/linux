/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_IRQFLAGS_H
#define _WASM_IRQFLAGS_H

#include <asm/globals.h>
#include <linux/types.h>

#define ARCH_IRQ_DISABLED 0
#define ARCH_IRQ_ENABLED 1

extern void wasm_run_pending_irqs(void);

static inline __attribute__((always_inline)) unsigned long
arch_local_save_flags(void)
{
	return (unsigned long)get_current_irqflags();
}

static inline __attribute__((always_inline)) void
arch_local_irq_disable(void)
{
	set_current_irqflags(ARCH_IRQ_DISABLED);
}

static inline __attribute__((always_inline)) unsigned long
arch_local_irq_save(void)
{
	unsigned long flags = arch_local_save_flags();

	set_current_irqflags(ARCH_IRQ_DISABLED);
	return flags;
}

static inline __attribute__((always_inline)) void
arch_local_irq_restore(unsigned long flags)
{
	if (flags == ARCH_IRQ_ENABLED) {
		const s64 *summary = (const s64 *)get_current_irq_summary();

		if (__builtin_expect(
			    summary &&
				    __atomic_load_n(summary, __ATOMIC_SEQ_CST) != 0,
			    0))
			wasm_run_pending_irqs();
	}
	set_current_irqflags((u32)flags);
}

static inline __attribute__((always_inline)) void
arch_local_irq_enable(void)
{
	arch_local_irq_restore(ARCH_IRQ_ENABLED);
}

static inline __attribute__((always_inline)) int
arch_irqs_disabled_flags(unsigned long flags)
{
	return flags == ARCH_IRQ_DISABLED;
}

static inline __attribute__((always_inline)) int arch_irqs_disabled(void)
{
	return arch_irqs_disabled_flags(arch_local_save_flags());
}

#endif

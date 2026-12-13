#ifndef _WASM_PERCPU_H
#define _WASM_PERCPU_H

#include <asm/globals.h>

#ifdef CONFIG_SMP
#define __my_cpu_offset get_current_percpu_offset()
#endif

#define arch_remap_percpu_ptr(ptr) wasm_remap_percpu_ptr(ptr)

#include <asm-generic/percpu.h>

void *__percpu_section_remap(const void __percpu *addr);

/* The ordinary DEFINE_PER_CPU section contains the IRQ and timer state.
 * Its bounds are fixed at boot, and per-CPU delta is precomputed.
 */
struct wasm_percpu_range {
	unsigned long start, size, delta;
};

extern struct wasm_percpu_range wasm_percpu_main;

static __always_inline void *wasm_remap_percpu_ptr(const void __percpu *addr)
{
	unsigned long offset = (__force unsigned long)addr - wasm_percpu_main.start;

	if (likely(offset < wasm_percpu_main.size))
		return (void *)((__force unsigned long)addr + wasm_percpu_main.delta);
	return __percpu_section_remap(addr);
}

#endif

#ifndef _WASM_PERCPU_H
#define _WASM_PERCPU_H

#define arch_remap_percpu_ptr(ptr) wasm_remap_percpu_ptr(ptr)

#include <asm-generic/percpu.h>

void *__percpu_section_remap(const void __percpu *addr);

/* The ordinary DEFINE_PER_CPU section contains the IRQ and timer state.
 * Its bounds are fixed at boot, but the CPU offset still comes from the
 * generic per-CPU accessor on each access.
 */
struct wasm_percpu_range {
	unsigned long start, size;
	void *mapped;
};

extern struct wasm_percpu_range wasm_percpu_main;

static __always_inline void *wasm_remap_percpu_ptr(const void __percpu *addr)
{
	unsigned long offset = (__force unsigned long)addr - wasm_percpu_main.start;

	if (likely(offset < wasm_percpu_main.size))
		return wasm_percpu_main.mapped + offset;
	return __percpu_section_remap(addr);
}

#endif

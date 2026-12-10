/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_WASM_RUNTIME_H
#define _UAPI_ASM_WASM_RUNTIME_H

/*
 * Versioned Linux-on-Wasm execution ABI constants shared across the UAPI
 * boundary. Userspace runtimes may consume these read-only queries through
 * the host-bound Wasm import namespaces without linking kernel internals:
 *
 * - linux_user_poll_v1 / linux_user_poll_v2:
 *     i32 poll_needed(void)
 *       Returns 0 when no pending signal, reschedule, IRQ, remote-VM copy,
 *       or periodic timer/RCU check requires entering checkpoint().
 *
 * - linux_vfs_seq_v1:
 *     i64 read(void)
 *       Returns a strictly positive monotonic sequence number incremented on
 *       regular/shmem/tmpfs file data or size mutations across the VM.
 *       Returns 0 when unavailable (older kernel fallback).
 */
#define WASM_USER_POLL_NEEDED_ABI_V1	1
#define WASM_VFS_SEQ_ABI_V1		1

#endif /* _UAPI_ASM_WASM_RUNTIME_H */

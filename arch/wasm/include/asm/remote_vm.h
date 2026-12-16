/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _WASM_REMOTE_VM_H
#define _WASM_REMOTE_VM_H

#include <linux/types.h>

struct task_struct;
struct mm_struct;

void wasm_service_remote_request(struct task_struct *task);
int wasm_current_remote_memory_id(void);
int wasm_remote_memory_ready(int id);
int wasm_dynamic_file_pin_abi(void);
/* Internal engine capability: mm clone preserves dynamic-file pin refs. */
int wasm_dynamic_file_copy_abi(void);
int wasm_dynamic_file_pin(int fd, u64 device, u64 inode);
int wasm_dynamic_file_unpin(int id);
int wasm_dynamic_files_clone(struct mm_struct *old_mm,
			     struct mm_struct *new_mm);
void wasm_dynamic_file_refs_release(struct mm_struct *mm);

#endif

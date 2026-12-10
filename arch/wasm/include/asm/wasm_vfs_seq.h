/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_WASM_VFS_SEQ_H
#define _ASM_WASM_VFS_SEQ_H

#include <linux/atomic.h>
#include <linux/fs.h>

extern atomic64_t wasm_vfs_write_seq;

void wasm_note_vfs_modify_range(const struct inode *inode, loff_t pos, size_t len);

static inline void wasm_note_vfs_modify(const struct inode *inode)
{
	if (inode && S_ISREG(inode->i_mode))
		wasm_note_vfs_modify_range(inode, 0, 0);
}

#endif /* _ASM_WASM_VFS_SEQ_H */

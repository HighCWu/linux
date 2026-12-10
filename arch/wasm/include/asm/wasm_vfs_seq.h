/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_WASM_VFS_SEQ_H
#define _ASM_WASM_VFS_SEQ_H

#include <linux/atomic.h>
#include <linux/fs.h>

extern atomic64_t wasm_vfs_write_seq;

static inline void wasm_note_vfs_modify(const struct inode *inode)
{
	if (inode && S_ISREG(inode->i_mode))
		atomic64_inc(&wasm_vfs_write_seq);
}

#endif /* _ASM_WASM_VFS_SEQ_H */

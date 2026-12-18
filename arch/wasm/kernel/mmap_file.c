// SPDX-License-Identifier: GPL-2.0
/* Bounded eager private copies, not an MMU, shared mappings or page protection. */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/erofs.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/resource.h>
#include <linux/security.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/irq.h>
#include <asm/mmap_file.h>
#include <asm/virtio_snapshot.h>
#include <asm/wasm_imports.h>
#include <asm/thread_info.h>

#define COPY_BUDGET (8 * PAGE_SIZE)
static atomic_t copy_reserved = ATOMIC_INIT(0);
static atomic_t copy_requests = ATOMIC_INIT(0);
static atomic_t copy_staging = ATOMIC_INIT(0);

/* Heap-owned because a user SjLj/trap can discard the original C frame.
 * Only publish after kernel_read has returned: exit must never free a
 * buffer still owned by an asynchronous producer. Each task owns its list. */
struct wasm_mmap_callback {
	struct wasm_mmap_callback *next;
	struct file *file;
	void *staging;
	unsigned long rounded;
	unsigned long charge;
#ifdef CONFIG_WASM_FILE_MMAP_STREAM
	loff_t position;
	bool stream;
	bool used;
	bool reading;
	bool aborted;
#endif
};

static void release_callback(struct wasm_mmap_callback *callback)
{
#ifdef CONFIG_WASM_FILE_MMAP_STREAM
	/* A kernel/host trap inside a producer is fatal to this machine. Retain
	 * unjoined storage under its bounded reservation until machine teardown,
	 * rather than recycling bytes an in-flight producer might still touch.
	 */
	if (callback->reading) {
		callback->aborted = true;
		return;
	}
#endif
	kfree(callback->staging);
	atomic_dec(&copy_staging);
	atomic_sub(callback->charge, &copy_reserved);
	atomic_dec(&copy_requests);
	fput(callback->file);
	kfree(callback);
}

void wasm_mmap_copy_abort_task(struct task_struct *task)
{
	struct thread_info *info = task_thread_info(task);
	struct wasm_mmap_callback *callback;

	while ((callback = info->mmap_callbacks)) {
		info->mmap_callbacks = callback->next;
		release_callback(callback);
	}
}

/* Internal execution export, never a Linux syscall or user module import.
 * Called before the bridge rethrows a callback exception, while this task
 * still owns its CPU. A callback's exit instead cleans in exit_thread(). */
#ifdef __wasm__
__attribute__((export_name("abort_file_mmap")))
#endif
void wasm_abort_file_mmap(void)
{
	struct thread_info *info = task_thread_info(current);
	struct wasm_mmap_callback *callback = info->mmap_callbacks;

	if (callback) {
		info->mmap_callbacks = callback->next;
		release_callback(callback);
	}
}
#ifdef CONFIG_WASM_MMAP_COPY_TEST
static atomic_t copy_callback_attempts = ATOMIC_INIT(0);
#endif

static bool reserve_copy(unsigned long rounded)
{
	int charge = 2 * rounded;
	int used = atomic_read(&copy_reserved);

	do {
		if (used > (int)COPY_BUDGET - charge)
			return false;
	} while (!atomic_try_cmpxchg(&copy_reserved, &used, used + charge));
	return true;
}

/* Internal gauges, exposed only by the opt-in private test syscall. */
long wasm_mmap_copy_stat(unsigned int selector)
{
	switch (selector) {
	case 0:
		return atomic_read(&copy_requests);
	case 1:
		return atomic_read(&copy_staging);
	case 3:
		return atomic_read(&copy_reserved);
#ifdef CONFIG_WASM_MMAP_COPY_TEST
	case 0x100:
		return atomic_read(&copy_callback_attempts);
#endif
	default:
		return -EINVAL;
	}
}

bool wasm_mmap_snapshot_source(struct file *file)
{
	struct super_block *sb = file_inode(file)->i_sb;

	return erofs_is_single_bdev(sb) &&
		wasm_bdev_has_snapshot_source(sb->s_bdev);
}

/* Consumes the caller's file reference. kernel_read owns its producer until
 * return; an allocator callback never sees a still-running producer. Strict
 * snapshot fixtures require exact content. Ordinary NOMMU copies instead
 * accept one short read and zero the remainder, as mm/nommu.c does. */
static long copy_file(struct file *file, unsigned long length,
		      u64 offset, loff_t size, bool snapshot)
{
	unsigned long rounded;
	loff_t position;
	size_t count, done = 0;
	u8 *staging;
	struct wasm_mmap_callback *callback;
	struct thread_info *info;
	long result = -EINVAL;

	if (!length || length > 2 * PAGE_SIZE || offset > LLONG_MAX ||
	    !PAGE_ALIGNED(offset))
		goto put;
	rounded = ALIGN(length, PAGE_SIZE);
	atomic_inc(&copy_requests);
	/* The strict snapshot contract rejects pages wholly beyond EOF.
	 * Ordinary NOMMU copies may instead contain an entirely zero tail. */
	if (snapshot && (size <= 0 || offset >= size ||
			 rounded - PAGE_SIZE >= size - offset))
		goto out;
	count = snapshot ? min_t(u64, rounded, size - offset) : rounded;
	result = -ENOMEM;
	if (!reserve_copy(rounded))
		goto out;
	staging = kmalloc(count, GFP_KERNEL);
	if (!staging)
		goto unreserve;
	atomic_inc(&copy_staging);
	position = offset;
	while (done < count) {
		ssize_t read;

		if (fatal_signal_pending(current)) {
			result = -EINTR;
			goto free;
		}
		read = kernel_read(file, staging + done, count - done, &position);

		if (!snapshot) {
			if (read < 0) {
				result = read;
				goto free;
			}
			/* The initialized allocator clears rounded bytes before
			 * copying these initialized bytes, including a zero read. */
			count = read;
			break;
		}
		if (read <= 0) {
			result = read ? read : -EIO;
			goto free;
		}
		done += read;
	}
	/* kernel_read has returned, so no producer can still write staging.
	 * A fatal signal observed here must not start a new user allocator
	 * callback. Keep ownership until this point, then take ordinary cleanup. */
	if (fatal_signal_pending(current)) {
		result = -EINTR;
		goto free;
	}
	callback = kmalloc(sizeof(*callback), GFP_KERNEL);
	if (!callback) {
		result = -ENOMEM;
		goto free;
	}
	info = task_thread_info(current);
	callback->file = file;
	callback->staging = staging;
	callback->rounded = rounded;
	callback->charge = 2 * rounded;
#ifdef CONFIG_WASM_FILE_MMAP_STREAM
	callback->stream = false;
	callback->reading = false;
	callback->aborted = false;
#endif
	callback->next = info->mmap_callbacks;
	info->mmap_callbacks = callback;
#ifdef CONFIG_WASM_MMAP_COPY_TEST
	atomic_inc(&copy_callback_attempts);
#endif
	result = wasm_user_mmap_init_map(rounded, staging, count);
	info->mmap_callbacks = callback->next;
	release_callback(callback);
	return result;
free:
	kfree(staging);
	atomic_dec(&copy_staging);
unreserve:
	atomic_sub(2 * rounded, &copy_reserved);
out:
	atomic_dec(&copy_requests);
put:
	fput(file);
	return result;
}

long wasm_mmap_copy_file(struct file *file, unsigned long length,
			u64 offset, loff_t size)
{
	return copy_file(file, length, offset, size, true);
}

#ifdef CONFIG_WASM_FILE_MMAP_STREAM
/* Called once by the host while the existing user initializer owns fresh,
 * zeroed, unpublished backing. Retain the file, staging and task callback
 * until every synchronous kernel_read has returned. No fd is re-looked up.
 */
#ifdef __wasm__
__attribute__((export_name("populate_file_mmap")))
#endif
int wasm_populate_file_mmap(void __user *destination, unsigned long rounded)
{
	struct wasm_mmap_callback *callback =
		task_thread_info(current)->mmap_callbacks;
	unsigned long done = 0;

	if (!callback || !callback->stream || callback->used)
		return -EPERM;
	callback->used = true;
	if (rounded != callback->rounded || !destination ||
	    !access_ok(destination, rounded))
		return -EFAULT;
	while (done < rounded) {
		size_t count = min_t(unsigned long, PAGE_SIZE, rounded - done);
		ssize_t read;

		if (callback->aborted || fatal_signal_pending(current))
			return -EINTR;
		callback->reading = true;
		read = kernel_read(callback->file, callback->staging, count,
				   &callback->position);
		callback->reading = false;
		/* A producer may have slept. Never initialize more user bytes
		 * after a fatal signal became visible while it owned staging.
		 */
		if (callback->aborted || fatal_signal_pending(current))
			return -EINTR;
		if (read < 0)
			return read;
		if (!read)
			break;
		if (copy_to_user((char __user *)destination + done,
				 callback->staging, read))
			return -EFAULT;
		done += read;
		/* Like the existing NOMMU copy, a short read leaves a zero tail. */
		if (read < count)
			break;
		wasm_timer_check();
		cond_resched();
	}
	return callback->aborted || fatal_signal_pending(current) ? -EINTR : 0;
}

static long stream_file(struct file *file, unsigned long rounded, u64 offset)
{
	struct thread_info *info = task_thread_info(current);
	struct wasm_mmap_callback *callback;
	void *staging;
	long result = -ENOMEM;

	atomic_inc(&copy_requests);
	if (fatal_signal_pending(current)) {
		result = -EINTR;
		goto out;
	}
	/* Two pages bound kernel staging plus metadata. Unlike the old eager
	 * budget this does not charge the entire user candidate: its allocation
	 * is bounded by the process's direct linear-memory capacity.
	 */
	if (!reserve_copy(PAGE_SIZE))
		goto out;
	staging = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!staging)
		goto unreserve;
	atomic_inc(&copy_staging);
	callback = kmalloc(sizeof(*callback), GFP_KERNEL);
	if (!callback)
		goto free;
	*callback = (struct wasm_mmap_callback) {
		.next = info->mmap_callbacks, .file = file, .staging = staging,
		.rounded = rounded, .charge = 2 * PAGE_SIZE,
		.position = offset, .stream = true,
	};
	info->mmap_callbacks = callback;
	if (fatal_signal_pending(current)) {
		result = -EINTR;
	} else {
#ifdef CONFIG_WASM_MMAP_COPY_TEST
		atomic_inc(&copy_callback_attempts);
#endif
		result = wasm_user_mmap_stream_map(rounded);
	}
	info->mmap_callbacks = callback->next;
	release_callback(callback);
	return result;
free:
	kfree(staging);
	atomic_dec(&copy_staging);
unreserve:
	atomic_sub(2 * PAGE_SIZE, &copy_reserved);
out:
	atomic_dec(&copy_requests);
	fput(file);
	return result;
}
#endif

#ifdef CONFIG_WASM_FILE_MMAP
/* Standard Linux mmap/mmap2 shape; the versioned bridge carries only a bounded
 * copy, never fd/offset/provenance. NOMMU PROT_READ is not enforced write
 * protection. Each request receives independent backing, even when read-only. */
long wasm_mmap_file(unsigned long addr, unsigned long length,
		    unsigned long prot, unsigned long flags, long fd,
		    unsigned long raw_offset)
{
	/* Private copies are resident before publication. Population/reservation
	 * hints need no additional work, and historical executable/deny-write
	 * hints do not grant execute permission or lock the source file. */
	const unsigned long advisory_flags = MAP_POPULATE | MAP_NONBLOCK |
		MAP_NORESERVE | MAP_STACK | MAP_DENYWRITE | MAP_EXECUTABLE |
		MAP_LOCKED;
	u64 offset = raw_offset;
	struct file *file;
	unsigned long capabilities;
	bool stream = false;
	long result;

	(void)addr; /* A non-fixed placement hint may be ignored. */
	if (!length || (flags & MAP_TYPE) != MAP_PRIVATE)
		return -EINVAL;
	if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
		return -ENOMEM;
	/* Like anonymous direct mappings, WRITE may imply READ in NOMMU.
	 * Accept it without inventing access isolation; LSM sees the original
	 * request, not a silently widened protection mask. */
	if ((flags & ~(MAP_PRIVATE | advisory_flags)) ||
	    !prot || (prot & ~(PROT_READ | PROT_WRITE)))
		return -EINVAL;
	if (length > ULONG_MAX - (PAGE_SIZE - 1))
		return -ENOMEM;
	if ((flags & MAP_LOCKED) && !capable(CAP_IPC_LOCK)) {
		unsigned long lock_limit = rlimit(RLIMIT_MEMLOCK);

		if (!lock_limit)
			return -EPERM;
		if (ALIGN(length, PAGE_SIZE) > lock_limit)
			return -ENOMEM;
	}
#ifdef CONFIG_WASM_FILE_MMAP_STREAM
	stream = wasm_user_mmap_stream_capabilities() & 1;
#endif
	if (!stream && length > 2 * PAGE_SIZE)
		return -ENOMEM;
#ifdef CONFIG_32BIT
	/* mmap2 uses 4096-byte units, not the architecture's 64-KiB page. */
	offset <<= 12;
#endif
	if (offset > LLONG_MAX - ALIGN(length, PAGE_SIZE))
		return -EOVERFLOW;
	if (!PAGE_ALIGNED(offset))
		return -EINVAL;
	file = fget(fd);
	if (!file)
		return -EBADF;
	result = -EACCES;
	if (!(file->f_mode & FMODE_READ))
		goto put;
	result = -EOPNOTSUPP;
	if (!S_ISREG(file_inode(file)->i_mode))
		goto put;
	/* Use the filesystem's NOMMU copy capability, not an immutable-media
	 * whitelist. Never substitute a copy for a driver that forbids mapping
	 * or offers only direct/shared storage in the kernel's own memory. */
	result = -ENODEV;
	if (!can_mmap_file(file) || !(file->f_mode & FMODE_CAN_READ))
		goto put;
	capabilities = file->f_op->mmap_capabilities ?
		file->f_op->mmap_capabilities(file) : NOMMU_MAP_COPY;
	if (!(capabilities & NOMMU_MAP_COPY))
		goto put;
	result = -EOPNOTSUPP;
	/* Old modules must fail before staging allocation or any VFS read.
	 * Bit 0 describes initialized private-copy execution, not file admission. */
	if (!(wasm_user_mmap_init_capabilities() & 1))
		goto put;
	result = security_mmap_file(file, prot, flags);
	if (result)
		goto put;
#ifdef CONFIG_WASM_FILE_MMAP_STREAM
	if (stream)
		return stream_file(file, ALIGN(length, PAGE_SIZE), offset);
#endif
	return copy_file(file, length, offset, 0, false);
put:
	fput(file);
	return result;
}
#endif

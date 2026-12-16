// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/vmalloc.h>
#include <uapi/linux/virtio_gpu.h>

#define WASM_VGPU_MAX_SUBMIT_BYTES (4U * 1024U * 1024U)
#define WASM_VGPU_BOUNCE_BYTES     (64U * 1024U)
#define WASM_VGPU_MAX_MINORS       4U

struct wasm_vgpu_dev {
	struct virtio_device *vdev;
	struct virtqueue *ctrl_vq;
	struct virtqueue *cursor_vq;
	bool has_virgl;
	bool removed;
	dev_t devt;
	struct cdev cdev;
	struct device *dev;
	struct mutex lock;
	struct completion ctrl_done;
	atomic_t next_ctx_id;

	struct virtio_gpu_ctx_create ctx_create;
	struct virtio_gpu_ctx_destroy ctx_destroy;
	struct virtio_gpu_cmd_submit submit_hdr;
	struct virtio_gpu_ctrl_hdr resp_hdr;
	u8 *bounce_buf;
};

struct wasm_vgpu_file {
	struct wasm_vgpu_dev *vg;
	u32 ctx_id;
};

static dev_t wasm_vgpu_base_devt;
static atomic_t wasm_vgpu_minor = ATOMIC_INIT(128);

static char *wasm_drm_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return kasprintf(GFP_KERNEL, "dri/%s", dev_name(dev));
}

static const struct class wasm_drm_class = {
	.name = "drm",
	.devnode = wasm_drm_devnode,
};

static void wasm_vgpu_ctrl_cb(struct virtqueue *vq)
{
	struct wasm_vgpu_dev *vg = vq->vdev->priv;
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		complete(&vg->ctrl_done);
}

static void wasm_vgpu_cursor_cb(struct virtqueue *vq)
{
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		;
}

static int wasm_vgpu_send_cmd(struct wasm_vgpu_dev *vg, const void *hdr,
			      size_t hdr_len, const void *payload,
			      size_t payload_len)
{
	struct scatterlist out_hdr, out_pay, in_sg;
	struct sg_table sgt;
	bool use_sgt = false;
	int err;

	memset(&vg->resp_hdr, 0, sizeof(vg->resp_hdr));
	sg_init_one(&in_sg, &vg->resp_hdr, sizeof(vg->resp_hdr));

	if (!payload || payload_len == 0) {
		struct scatterlist *sgs[2] = { &out_hdr, &in_sg };

		sg_init_one(&out_hdr, hdr, hdr_len);
		reinit_completion(&vg->ctrl_done);
		err = virtqueue_add_sgs(vg->ctrl_vq, sgs, 1, 1, vg, GFP_KERNEL);
	} else if (!is_vmalloc_addr(payload)) {
		struct scatterlist *sgs[3] = { &out_hdr, &out_pay, &in_sg };

		sg_init_one(&out_hdr, hdr, hdr_len);
		sg_init_one(&out_pay, payload, payload_len);
		reinit_completion(&vg->ctrl_done);
		err = virtqueue_add_sgs(vg->ctrl_vq, sgs, 2, 1, vg, GFP_KERNEL);
	} else {
		unsigned long addr = (unsigned long)payload;
		unsigned int nr_pages = DIV_ROUND_UP(offset_in_page(addr) + payload_len,
						     PAGE_SIZE);
		struct scatterlist *sgs[2];
		struct scatterlist *sg;
		size_t left = payload_len;
		const u8 *cur = payload;
		unsigned int i;

		err = sg_alloc_table(&sgt, 1 + nr_pages, GFP_KERNEL);
		if (err)
			return err;
		use_sgt = true;
		sg = sgt.sgl;
		sg_set_buf(sg, hdr, hdr_len);
		for (i = 0; i < nr_pages && left > 0; ++i) {
			unsigned int off = offset_in_page(cur);
			unsigned int chunk = min_t(size_t, left, PAGE_SIZE - off);
			struct page *pg = vmalloc_to_page(cur);

			sg = sg_next(sg);
			if (!pg || !sg) {
				sg_free_table(&sgt);
				return -EFAULT;
			}
			sg_set_page(sg, pg, chunk, off);
			cur += chunk;
			left -= chunk;
		}
		sgs[0] = sgt.sgl;
		sgs[1] = &in_sg;
		reinit_completion(&vg->ctrl_done);
		err = virtqueue_add_sgs(vg->ctrl_vq, sgs, 1, 1, vg, GFP_KERNEL);
	}

	if (err) {
		if (use_sgt)
			sg_free_table(&sgt);
		return err;
	}

	virtqueue_kick(vg->ctrl_vq);
	wait_for_completion(&vg->ctrl_done);

	if (use_sgt)
		sg_free_table(&sgt);

	return le32_to_cpu(vg->resp_hdr.type) == VIRTIO_GPU_RESP_OK_NODATA ? 0 : -EIO;
}

static int wasm_vgpu_open(struct inode *inode, struct file *filp)
{
	struct wasm_vgpu_dev *vg = container_of(inode->i_cdev,
						struct wasm_vgpu_dev, cdev);
	struct wasm_vgpu_file *f;
	int err = 0;

	if (vg->removed)
		return -ENODEV;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;

	f->vg = vg;
	f->ctx_id = (u32)atomic_inc_return(&vg->next_ctx_id);

	if (vg->has_virgl) {
		mutex_lock(&vg->lock);
		if (vg->removed) {
			err = -ENODEV;
		} else {
			memset(&vg->ctx_create, 0, sizeof(vg->ctx_create));
			vg->ctx_create.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_CTX_CREATE);
			vg->ctx_create.hdr.ctx_id = cpu_to_le32(f->ctx_id);
			vg->ctx_create.nlen = cpu_to_le32(5);
			memcpy(vg->ctx_create.debug_name, "wafex", 5);
			err = wasm_vgpu_send_cmd(vg, &vg->ctx_create,
						 sizeof(vg->ctx_create), NULL, 0);
		}
		mutex_unlock(&vg->lock);
		if (err) {
			kfree(f);
			return err;
		}
	}

	filp->private_data = f;
	return 0;
}

static ssize_t wasm_vgpu_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct wasm_vgpu_file *f = iocb->ki_filp->private_data;
	struct wasm_vgpu_dev *vg = f->vg;
	size_t count = iov_iter_count(from);
	u8 *payload;
	bool alloc_tmp = false;
	int err;

	if (count == 0)
		return 0;
	if (count > WASM_VGPU_MAX_SUBMIT_BYTES)
		return -EINVAL;
	if (vg->removed)
		return -ENODEV;

	mutex_lock(&vg->lock);
	if (vg->removed) {
		mutex_unlock(&vg->lock);
		return -ENODEV;
	}

	if (count <= WASM_VGPU_BOUNCE_BYTES) {
		payload = vg->bounce_buf;
	} else {
		payload = kvmalloc(count, GFP_KERNEL);
		if (!payload) {
			mutex_unlock(&vg->lock);
			return -ENOMEM;
		}
		alloc_tmp = true;
	}

	if (copy_from_iter(payload, count, from) != count) {
		if (alloc_tmp)
			kvfree(payload);
		mutex_unlock(&vg->lock);
		return -EFAULT;
	}

	memset(&vg->submit_hdr, 0, sizeof(vg->submit_hdr));
	vg->submit_hdr.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_SUBMIT_3D);
	vg->submit_hdr.hdr.ctx_id = cpu_to_le32(f->ctx_id);
	vg->submit_hdr.size = cpu_to_le32((u32)count);
	err = wasm_vgpu_send_cmd(vg, &vg->submit_hdr, sizeof(vg->submit_hdr),
				 payload, count);

	if (alloc_tmp)
		kvfree(payload);
	mutex_unlock(&vg->lock);

	return err ? err : (ssize_t)count;
}

static int wasm_vgpu_release(struct inode *inode, struct file *filp)
{
	struct wasm_vgpu_file *f = filp->private_data;
	struct wasm_vgpu_dev *vg = f->vg;

	if (vg->has_virgl && !vg->removed) {
		mutex_lock(&vg->lock);
		if (!vg->removed) {
			memset(&vg->ctx_destroy, 0, sizeof(vg->ctx_destroy));
			vg->ctx_destroy.hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_CTX_DESTROY);
			vg->ctx_destroy.hdr.ctx_id = cpu_to_le32(f->ctx_id);
			(void)wasm_vgpu_send_cmd(vg, &vg->ctx_destroy,
						 sizeof(vg->ctx_destroy), NULL, 0);
		}
		mutex_unlock(&vg->lock);
	}
	kfree(f);
	return 0;
}

static const struct file_operations wasm_vgpu_fops = {
	.owner = THIS_MODULE,
	.open = wasm_vgpu_open,
	.write_iter = wasm_vgpu_write_iter,
	.release = wasm_vgpu_release,
	.llseek = noop_llseek,
};

static int wasm_vgpu_probe(struct virtio_device *vdev)
{
	struct virtqueue_info vqs_info[2] = {
		{ "control", wasm_vgpu_ctrl_cb },
		{ "cursor", wasm_vgpu_cursor_cb },
	};
	struct virtqueue *vqs[2] = {};
	struct wasm_vgpu_dev *vg;
	int minor;
	int err;

	vg = kzalloc(sizeof(*vg), GFP_KERNEL);
	if (!vg)
		return -ENOMEM;

	vg->bounce_buf = kmalloc(WASM_VGPU_BOUNCE_BYTES, GFP_KERNEL);
	if (!vg->bounce_buf) {
		kfree(vg);
		return -ENOMEM;
	}

	vg->vdev = vdev;
	mutex_init(&vg->lock);
	init_completion(&vg->ctrl_done);
	atomic_set(&vg->next_ctx_id, 0);
	vdev->priv = vg;

	err = virtio_find_vqs(vdev, 2, vqs, vqs_info, NULL);
	if (err)
		goto err_free;

	vg->ctrl_vq = vqs[0];
	vg->cursor_vq = vqs[1];
	vg->has_virgl = virtio_has_feature(vdev, VIRTIO_GPU_F_VIRGL);

	virtio_device_ready(vdev);

	minor = atomic_fetch_inc(&wasm_vgpu_minor);
	if (minor < 128 || minor >= (int)(128 + WASM_VGPU_MAX_MINORS)) {
		err = -ENOSPC;
		goto err_del_vqs;
	}

	vg->devt = MKDEV(MAJOR(wasm_vgpu_base_devt), minor - 128);
	cdev_init(&vg->cdev, &wasm_vgpu_fops);
	vg->cdev.owner = THIS_MODULE;
	err = cdev_add(&vg->cdev, vg->devt, 1);
	if (err)
		goto err_del_vqs;

	vg->dev = device_create(&wasm_drm_class, &vdev->dev, vg->devt, vg,
				"renderD%d", minor);
	if (IS_ERR(vg->dev)) {
		err = PTR_ERR(vg->dev);
		vg->dev = NULL;
		goto err_cdev;
	}

	return 0;

err_cdev:
	cdev_del(&vg->cdev);
err_del_vqs:
	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
err_free:
	kfree(vg->bounce_buf);
	kfree(vg);
	return err;
}

static void wasm_vgpu_remove(struct virtio_device *vdev)
{
	struct wasm_vgpu_dev *vg = vdev->priv;

	vg->removed = true;
	if (vg->dev) {
		device_destroy(&wasm_drm_class, vg->devt);
		vg->dev = NULL;
	}
	cdev_del(&vg->cdev);
	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
	kfree(vg->bounce_buf);
	kfree(vg);
}

static const unsigned int wasm_vgpu_features[] = {
	VIRTIO_GPU_F_VIRGL,
};

static const struct virtio_device_id wasm_vgpu_id_table[] = {
	{ VIRTIO_ID_GPU, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static struct virtio_driver wasm_vgpu_driver = {
	.driver.name = "virtio-gpu-wasm",
	.driver.owner = THIS_MODULE,
	.id_table = wasm_vgpu_id_table,
	.feature_table = wasm_vgpu_features,
	.feature_table_size = ARRAY_SIZE(wasm_vgpu_features),
	.probe = wasm_vgpu_probe,
	.remove = wasm_vgpu_remove,
};

static int __init wasm_vgpu_init(void)
{
	int err;

	err = class_register(&wasm_drm_class);
	if (err)
		return err;

	err = alloc_chrdev_region(&wasm_vgpu_base_devt, 0, WASM_VGPU_MAX_MINORS,
				  "wasm-drm");
	if (err)
		goto err_class;

	err = register_virtio_driver(&wasm_vgpu_driver);
	if (err)
		goto err_chrdev;

	return 0;

err_chrdev:
	unregister_chrdev_region(wasm_vgpu_base_devt, WASM_VGPU_MAX_MINORS);
err_class:
	class_unregister(&wasm_drm_class);
	return err;
}

static void __exit wasm_vgpu_exit(void)
{
	unregister_virtio_driver(&wasm_vgpu_driver);
	unregister_chrdev_region(wasm_vgpu_base_devt, WASM_VGPU_MAX_MINORS);
	class_unregister(&wasm_drm_class);
}

module_init(wasm_vgpu_init);
module_exit(wasm_vgpu_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("WebAssembly VirtIO GPU render node bridge");

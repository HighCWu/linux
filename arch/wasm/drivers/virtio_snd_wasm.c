// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <uapi/linux/virtio_snd.h>

#define WASM_VSND_TX_CHUNK_BYTES (32U * 1024U)
#define WASM_VSND_MAX_MINORS     4U

struct wasm_vsnd_dev {
	struct virtio_device *vdev;
	struct virtqueue *ctrl_vq;
	struct virtqueue *event_vq;
	struct virtqueue *tx_vq;
	struct virtqueue *rx_vq;
	bool removed;
	dev_t devt;
	struct cdev cdev;
	struct device *dev;
	struct mutex ctrl_lock;
	struct mutex tx_lock;
	struct completion ctrl_done;
	struct completion tx_done;
	unsigned int open_count;

	struct virtio_snd_pcm_set_params set_params;
	struct virtio_snd_pcm_hdr pcm_hdr;
	struct virtio_snd_hdr ctrl_resp;
	struct virtio_snd_pcm_xfer tx_xfer;
	struct virtio_snd_pcm_status tx_status;
	u8 *tx_buf;
};

static dev_t wasm_vsnd_base_devt;
static atomic_t wasm_vsnd_card = ATOMIC_INIT(0);

static char *wasm_snd_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return kasprintf(GFP_KERNEL, "snd/%s", dev_name(dev));
}

static const struct class wasm_snd_class = {
	.name = "sound",
	.devnode = wasm_snd_devnode,
};

static void wasm_vsnd_ctrl_cb(struct virtqueue *vq)
{
	struct wasm_vsnd_dev *vs = vq->vdev->priv;
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		complete(&vs->ctrl_done);
}

static void wasm_vsnd_event_cb(struct virtqueue *vq)
{
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		;
}

static void wasm_vsnd_tx_cb(struct virtqueue *vq)
{
	struct wasm_vsnd_dev *vs = vq->vdev->priv;
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		complete(&vs->tx_done);
}

static void wasm_vsnd_rx_cb(struct virtqueue *vq)
{
	unsigned int len;

	while (virtqueue_get_buf(vq, &len))
		;
}

static int wasm_vsnd_send_ctrl(struct wasm_vsnd_dev *vs, const void *req,
			       size_t req_len)
{
	struct scatterlist out_sg, in_sg;
	struct scatterlist *sgs[2] = { &out_sg, &in_sg };
	int err;

	memset(&vs->ctrl_resp, 0, sizeof(vs->ctrl_resp));
	sg_init_one(&out_sg, req, req_len);
	sg_init_one(&in_sg, &vs->ctrl_resp, sizeof(vs->ctrl_resp));

	reinit_completion(&vs->ctrl_done);
	err = virtqueue_add_sgs(vs->ctrl_vq, sgs, 1, 1, vs, GFP_KERNEL);
	if (err)
		return err;

	virtqueue_kick(vs->ctrl_vq);
	wait_for_completion(&vs->ctrl_done);

	return le32_to_cpu(vs->ctrl_resp.code) == VIRTIO_SND_S_OK ? 0 : -EIO;
}

static int wasm_vsnd_send_pcm_hdr(struct wasm_vsnd_dev *vs, u32 code)
{
	memset(&vs->pcm_hdr, 0, sizeof(vs->pcm_hdr));
	vs->pcm_hdr.hdr.code = cpu_to_le32(code);
	vs->pcm_hdr.stream_id = cpu_to_le32(0);
	return wasm_vsnd_send_ctrl(vs, &vs->pcm_hdr, sizeof(vs->pcm_hdr));
}

static int wasm_vsnd_open(struct inode *inode, struct file *filp)
{
	struct wasm_vsnd_dev *vs = container_of(inode->i_cdev,
						struct wasm_vsnd_dev, cdev);
	int err = 0;

	if (vs->removed)
		return -ENODEV;

	mutex_lock(&vs->ctrl_lock);
	if (vs->removed) {
		err = -ENODEV;
		goto out_unlock;
	}
	if (vs->open_count == 0) {
		memset(&vs->set_params, 0, sizeof(vs->set_params));
		vs->set_params.hdr.hdr.code = cpu_to_le32(VIRTIO_SND_R_PCM_SET_PARAMS);
		vs->set_params.hdr.stream_id = cpu_to_le32(0);
		vs->set_params.buffer_bytes = cpu_to_le32(65536);
		vs->set_params.period_bytes = cpu_to_le32(4096);
		vs->set_params.features = cpu_to_le32(0);
		vs->set_params.channels = 2;
		vs->set_params.format = VIRTIO_SND_PCM_FMT_S16;
		vs->set_params.rate = VIRTIO_SND_PCM_RATE_48000;
		err = wasm_vsnd_send_ctrl(vs, &vs->set_params,
					  sizeof(vs->set_params));
		if (err)
			goto out_unlock;

		err = wasm_vsnd_send_pcm_hdr(vs, VIRTIO_SND_R_PCM_PREPARE);
		if (err)
			goto out_unlock;

		err = wasm_vsnd_send_pcm_hdr(vs, VIRTIO_SND_R_PCM_START);
		if (err) {
			(void)wasm_vsnd_send_pcm_hdr(vs, VIRTIO_SND_R_PCM_RELEASE);
			goto out_unlock;
		}
	}
	++vs->open_count;
	filp->private_data = vs;

out_unlock:
	mutex_unlock(&vs->ctrl_lock);
	return err;
}

static ssize_t wasm_vsnd_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct wasm_vsnd_dev *vs = iocb->ki_filp->private_data;
	size_t count = iov_iter_count(from);
	size_t done = 0;

	if (count == 0)
		return 0;
	if (vs->removed)
		return -ENODEV;

	mutex_lock(&vs->tx_lock);
	while (done < count) {
		size_t chunk = min_t(size_t, count - done, WASM_VSND_TX_CHUNK_BYTES);
		size_t copied;
		struct scatterlist out_xfer, out_pcm, in_status;
		struct scatterlist *sgs[3] = { &out_xfer, &out_pcm, &in_status };
		int err;

		if (vs->removed) {
			mutex_unlock(&vs->tx_lock);
			return done ? (ssize_t)done : -ENODEV;
		}
		copied = copy_from_iter(vs->tx_buf, chunk, from);
		if (copied == 0) {
			mutex_unlock(&vs->tx_lock);
			return done ? (ssize_t)done : -EFAULT;
		}

		vs->tx_xfer.stream_id = cpu_to_le32(0);
		memset(&vs->tx_status, 0, sizeof(vs->tx_status));
		sg_init_one(&out_xfer, &vs->tx_xfer, sizeof(vs->tx_xfer));
		sg_init_one(&out_pcm, vs->tx_buf, copied);
		sg_init_one(&in_status, &vs->tx_status, sizeof(vs->tx_status));

		reinit_completion(&vs->tx_done);
		err = virtqueue_add_sgs(vs->tx_vq, sgs, 2, 1, vs, GFP_KERNEL);
		if (err) {
			mutex_unlock(&vs->tx_lock);
			return done ? (ssize_t)done : err;
		}

		virtqueue_kick(vs->tx_vq);
		wait_for_completion(&vs->tx_done);

		if (le32_to_cpu(vs->tx_status.status) != VIRTIO_SND_S_OK) {
			mutex_unlock(&vs->tx_lock);
			return done ? (ssize_t)done : -EIO;
		}
		done += copied;
	}
	mutex_unlock(&vs->tx_lock);

	return (ssize_t)done;
}

static int wasm_vsnd_release(struct inode *inode, struct file *filp)
{
	struct wasm_vsnd_dev *vs = filp->private_data;

	mutex_lock(&vs->ctrl_lock);
	if (vs->open_count > 0 && --vs->open_count == 0 && !vs->removed) {
		(void)wasm_vsnd_send_pcm_hdr(vs, VIRTIO_SND_R_PCM_STOP);
		(void)wasm_vsnd_send_pcm_hdr(vs, VIRTIO_SND_R_PCM_RELEASE);
	}
	mutex_unlock(&vs->ctrl_lock);
	return 0;
}

static const struct file_operations wasm_vsnd_fops = {
	.owner = THIS_MODULE,
	.open = wasm_vsnd_open,
	.write_iter = wasm_vsnd_write_iter,
	.release = wasm_vsnd_release,
	.llseek = noop_llseek,
};

static int wasm_vsnd_probe(struct virtio_device *vdev)
{
	struct virtqueue_info vqs_info[VIRTIO_SND_VQ_MAX] = {
		{ "control", wasm_vsnd_ctrl_cb },
		{ "event", wasm_vsnd_event_cb },
		{ "tx", wasm_vsnd_tx_cb },
		{ "rx", wasm_vsnd_rx_cb },
	};
	struct virtqueue *vqs[VIRTIO_SND_VQ_MAX] = {};
	struct wasm_vsnd_dev *vs;
	int card;
	int err;

	vs = kzalloc(sizeof(*vs), GFP_KERNEL);
	if (!vs)
		return -ENOMEM;

	vs->tx_buf = kmalloc(WASM_VSND_TX_CHUNK_BYTES, GFP_KERNEL);
	if (!vs->tx_buf) {
		kfree(vs);
		return -ENOMEM;
	}

	vs->vdev = vdev;
	mutex_init(&vs->ctrl_lock);
	mutex_init(&vs->tx_lock);
	init_completion(&vs->ctrl_done);
	init_completion(&vs->tx_done);
	vdev->priv = vs;

	err = virtio_find_vqs(vdev, VIRTIO_SND_VQ_MAX, vqs, vqs_info, NULL);
	if (err)
		goto err_free;

	vs->ctrl_vq = vqs[VIRTIO_SND_VQ_CONTROL];
	vs->event_vq = vqs[VIRTIO_SND_VQ_EVENT];
	vs->tx_vq = vqs[VIRTIO_SND_VQ_TX];
	vs->rx_vq = vqs[VIRTIO_SND_VQ_RX];

	virtio_device_ready(vdev);

	card = atomic_fetch_inc(&wasm_vsnd_card);
	if (card < 0 || card >= (int)WASM_VSND_MAX_MINORS) {
		err = -ENOSPC;
		goto err_del_vqs;
	}

	vs->devt = MKDEV(MAJOR(wasm_vsnd_base_devt), card);
	cdev_init(&vs->cdev, &wasm_vsnd_fops);
	vs->cdev.owner = THIS_MODULE;
	err = cdev_add(&vs->cdev, vs->devt, 1);
	if (err)
		goto err_del_vqs;

	vs->dev = device_create(&wasm_snd_class, &vdev->dev, vs->devt, vs,
				"pcmC%dD0p", card);
	if (IS_ERR(vs->dev)) {
		err = PTR_ERR(vs->dev);
		vs->dev = NULL;
		goto err_cdev;
	}

	return 0;

err_cdev:
	cdev_del(&vs->cdev);
err_del_vqs:
	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
err_free:
	kfree(vs->tx_buf);
	kfree(vs);
	return err;
}

static void wasm_vsnd_remove(struct virtio_device *vdev)
{
	struct wasm_vsnd_dev *vs = vdev->priv;

	vs->removed = true;
	if (vs->dev) {
		device_destroy(&wasm_snd_class, vs->devt);
		vs->dev = NULL;
	}
	cdev_del(&vs->cdev);
	virtio_reset_device(vdev);
	vdev->config->del_vqs(vdev);
	kfree(vs->tx_buf);
	kfree(vs);
}

static const struct virtio_device_id wasm_vsnd_id_table[] = {
	{ VIRTIO_ID_SOUND, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static struct virtio_driver wasm_vsnd_driver = {
	.driver.name = "virtio-snd-wasm",
	.driver.owner = THIS_MODULE,
	.id_table = wasm_vsnd_id_table,
	.probe = wasm_vsnd_probe,
	.remove = wasm_vsnd_remove,
};

static int __init wasm_vsnd_init(void)
{
	int err;

	err = class_register(&wasm_snd_class);
	if (err)
		return err;

	err = alloc_chrdev_region(&wasm_vsnd_base_devt, 0, WASM_VSND_MAX_MINORS,
				  "wasm-snd");
	if (err)
		goto err_class;

	err = register_virtio_driver(&wasm_vsnd_driver);
	if (err)
		goto err_chrdev;

	return 0;

err_chrdev:
	unregister_chrdev_region(wasm_vsnd_base_devt, WASM_VSND_MAX_MINORS);
err_class:
	class_unregister(&wasm_snd_class);
	return err;
}

static void __exit wasm_vsnd_exit(void)
{
	unregister_virtio_driver(&wasm_vsnd_driver);
	unregister_chrdev_region(wasm_vsnd_base_devt, WASM_VSND_MAX_MINORS);
	class_unregister(&wasm_snd_class);
}

module_init(wasm_vsnd_init);
module_exit(wasm_vsnd_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("WebAssembly VirtIO Sound PCM playback bridge");

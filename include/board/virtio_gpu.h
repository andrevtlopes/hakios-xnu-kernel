/*
 * A virtio GPU for QEMU: the display through the device, and (to come) the 3D contexts a guest Turnip hands the
 * host's GPU its work through. Only with boot-arg virtio_gpu=1.  See bsd/dev/board/virtio_gpu.c.
 */
#ifndef _SYS_HAKIOS_VIRTIO_GPU_H_
#define _SYS_HAKIOS_VIRTIO_GPU_H_

void hakios_virtio_gpu_init(void);

#endif /* _SYS_HAKIOS_VIRTIO_GPU_H_ */

/* SPDX-License-Identifier: MIT */
/* Mesa vdrm transport for /dev/hakios-virtgpu. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include "drm-uapi/msm_drm.h"
#include "util/os_time.h"
#include "vdrm.h"
#include "msm_proto.h"
#include "virtio_gpu_user.h"

struct vdrm_device *vdrm_hakios_connect(int fd, uint32_t context_type);

struct hakios_vdrm {
   struct vdrm_device base;
   int fd;
   uint32_t resources[33];
};

static struct hakios_vdrm *
hakios(struct vdrm_device *dev)
{
   return (struct hakios_vdrm *)dev;
}

static int
hakios_request(struct vdrm_device *dev, const struct vdrm_ccmd_req *req)
{
   struct hakios_vgpu_command command = { .command = req->cmd };
   struct vdrm_ccmd_rsp *rsp = NULL;

   if (req->len < sizeof(*req) || req->len % 4 ||
       (req->len - sizeof(*req)) / 4 > HAKIOS_VGPU_WORDS)
      return -EINVAL;
   command.words = (req->len - sizeof(*req)) / 4;
   memcpy(command.data, req + 1, req->len - sizeof(*req));

   switch (req->cmd) {
   case MSM_CCMD_IOCTL_SIMPLE:
   case MSM_CCMD_GEM_CPU_PREP:
   case MSM_CCMD_WAIT_FENCE:
   case MSM_CCMD_SUBMITQUEUE_QUERY:
      if (req->rsp_off > dev->rsp_mem_len - sizeof(*rsp))
         return -EINVAL;
      rsp = (void *)(dev->rsp_mem + req->rsp_off);
      if (rsp->len < 8 || rsp->len % 4 || rsp->len > dev->rsp_mem_len - req->rsp_off ||
          rsp->len / 4 > HAKIOS_VGPU_RSP_WORDS)
         return -EINVAL;
      command.response_words = rsp->len / 4;
      break;
   case MSM_CCMD_GEM_SUBMIT:
      /* The KGSL context records the caller's explicit fence sequence. */
      command.data[0] |= MSM_SUBMIT_FENCE_SN_IN;
      break;
   case MSM_CCMD_SET_DEBUGINFO:
      /* The XNU endpoint names its context at creation. */
      dev->shmem->seqno = req->seqno;
      return 0;
   }

   if (ioctl(hakios(dev)->fd, HAKIOS_VGPU_COMMAND, &command))
      return -errno;
   if (rsp)
      memcpy(rsp, command.response, command.response_words * 4);
   to_msm_shmem(dev->shmem)->async_error = command.async_error;
   dev->shmem->seqno = req->seqno;
   return 0;
}

static int
hakios_flush(struct vdrm_device *dev, uintptr_t *fence)
{
   unsigned offset = 0;
   if (fence)
      *fence = 0;

   while (offset < dev->reqbuf_len) {
      const struct vdrm_ccmd_req *req = (const void *)&dev->reqbuf[offset];
      if (dev->reqbuf_len - offset < sizeof(*req) ||
          req->len < sizeof(*req) || req->len > dev->reqbuf_len - offset)
         return -EINVAL;
      int ret = hakios_request(dev, req);
      if (ret) {
         memmove(dev->reqbuf, dev->reqbuf + offset, dev->reqbuf_len - offset);
         dev->reqbuf_len -= offset;
         return ret;
      }
      offset += req->len;
   }
   dev->reqbuf_len = 0;
   dev->reqbuf_cnt = 0;
   return 0;
}

static void
hakios_wait_fence(struct vdrm_device *dev, uintptr_t fence)
{
   (void)dev;
   (void)fence;
   /* Flush is synchronous with the renderer's protocol response. */
}

static int
hakios_exec(struct vdrm_device *dev, struct vdrm_execbuf_params *params,
            void *command, unsigned size)
{
   const struct msm_ccmd_gem_submit_req *submit = command;
   if (size < sizeof(*submit) || submit->hdr.cmd != MSM_CCMD_GEM_SUBMIT ||
       submit->hdr.len != size || params->num_in_syncobjs || params->num_out_syncobjs ||
       params->has_in_fence_fd || params->needs_out_fence_fd)
      return -ENOTSUP;

   int result = hakios_request(dev, &submit->hdr);
   if (result)
      return result;

   const uint64_t deadline = os_time_get_nano() + 5000000000ull;
   do {
      struct hakios_vgpu_command wait = {
         .command = MSM_CCMD_WAIT_FENCE, .words = 2, .response_words = 2,
         .data = { submit->queue_id, submit->fence },
      };
      if (ioctl(hakios(dev)->fd, HAKIOS_VGPU_COMMAND, &wait))
         return -errno;
      if ((int32_t)wait.response[1] != -110)
         return (int32_t)wait.response[1];
      os_time_sleep(1000);
   } while (os_time_get_nano() < deadline);
   return -ETIMEDOUT;
}

static uint32_t
hakios_import(struct vdrm_device *dev, int fd)
{
   (void)dev;
   (void)fd;
   return 0;
}

static uint32_t
hakios_resource(struct vdrm_device *dev, uint32_t handle)
{
   return handle < 33 ? hakios(dev)->resources[handle] : 0;
}

static uint32_t
hakios_create(struct vdrm_device *dev, size_t size, uint32_t flags,
              uint64_t blob, uint32_t hints, struct vdrm_ccmd_req *req)
{
   (void)flags;
   (void)blob;
   (void)hints;
   if (req->cmd != MSM_CCMD_GEM_NEW || req->len != sizeof(struct msm_ccmd_gem_new_req) ||
       size > UINT32_MAX)
      return 0;
   const struct msm_ccmd_gem_new_req *gem = to_msm_ccmd_gem_new_req(req);
   struct hakios_vgpu_create create = {
      .iova = gem->iova, .size = size, .flags = gem->flags,
   };
   if (ioctl(hakios(dev)->fd, HAKIOS_VGPU_CREATE, &create) || !create.handle ||
       create.handle >= 33)
      return 0;
   hakios(dev)->resources[create.handle] = create.resource;
   dev->shmem->seqno = req->seqno;
   return create.handle;
}

static int
hakios_bo_wait(struct vdrm_device *dev, uint32_t handle)
{
   return hakios_resource(dev, handle) ? 0 : -ENOENT;
}

static void *
hakios_map(struct vdrm_device *dev, uint32_t handle, size_t size, void *placed)
{
   (void)size;
   struct hakios_vgpu_map map = { .handle = handle };
   if (placed || ioctl(hakios(dev)->fd, HAKIOS_VGPU_MAP, &map))
      return MAP_FAILED;
   return (void *)(uintptr_t)map.address;
}

static int
hakios_export(struct vdrm_device *dev, uint32_t handle)
{
   (void)dev;
   (void)handle;
   return -ENOTSUP;
}

static void
hakios_bo_close(struct vdrm_device *dev, uint32_t handle)
{
   if (hakios_resource(dev, handle) && !vdrm_flush(dev) &&
       !ioctl(hakios(dev)->fd, HAKIOS_VGPU_CLOSE, &handle))
      hakios(dev)->resources[handle] = 0;
}

static void
hakios_close(struct vdrm_device *dev)
{
   free(dev->shmem);
}

static const struct vdrm_device_funcs funcs = {
   .execbuf_locked = hakios_exec,
   .flush_locked = hakios_flush,
   .wait_fence = hakios_wait_fence,
   .dmabuf_to_handle = hakios_import,
   .handle_to_res_id = hakios_resource,
   .bo_create = hakios_create,
   .bo_wait = hakios_bo_wait,
   .bo_map = hakios_map,
   .bo_export_dmabuf = hakios_export,
   .bo_close = hakios_bo_close,
   .close = hakios_close,
};

struct vdrm_device *
vdrm_hakios_connect(int fd, uint32_t context_type)
{
   struct hakios_vgpu_caps caps = { 0 };
   if (fd < 0 || ioctl(fd, HAKIOS_VGPU_CAPS, &caps) ||
       caps.size > sizeof(caps.data) || caps.size > sizeof(struct virgl_renderer_capset_drm))
      return NULL;

   struct hakios_vdrm *dev = calloc(1, sizeof(*dev));
   if (!dev)
      return NULL;
   memcpy(&dev->base.caps, caps.data, caps.size);
   if (dev->base.caps.context_type != context_type)
      goto failed;

   const unsigned shared_size = 16384;
   dev->base.shmem = calloc(1, shared_size);
   if (!dev->base.shmem)
      goto failed;
   dev->base.shmem->rsp_mem_offset = sizeof(struct msm_shmem);
   dev->base.rsp_mem = (uint8_t *)dev->base.shmem + dev->base.shmem->rsp_mem_offset;
   dev->base.rsp_mem_len = shared_size - dev->base.shmem->rsp_mem_offset;
   dev->base.funcs = &funcs;
   dev->fd = fd;
   return &dev->base;

failed:
   free(dev);
   return NULL;
}

/* SPDX-License-Identifier: MIT */
/* In-process fences and semaphores for the synchronous XNU submit path. */
#include "vk_sync.h"
#include "util/os_time.h"

struct hakios_sync {
   struct vk_sync base;
   uint64_t value;
};

static struct hakios_sync *
state(struct vk_sync *sync)
{
   return (struct hakios_sync *)sync;
}

static uint64_t
read_value(struct vk_sync *sync)
{
   return __atomic_load_n(&state(sync)->value, __ATOMIC_ACQUIRE);
}

static VkResult
init(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   (void)device;
   __atomic_store_n(&state(sync)->value, value, __ATOMIC_RELAXED);
   return VK_SUCCESS;
}

static void
finish(struct vk_device *device, struct vk_sync *sync)
{
   (void)device;
   (void)sync;
}

static VkResult
signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   (void)device;
   if (!(sync->flags & VK_SYNC_IS_TIMELINE))
      value = 1;
   uint64_t previous = read_value(sync);
   while (value > previous &&
          !__atomic_compare_exchange_n(&state(sync)->value, &previous, value,
                                       false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
   }
   return VK_SUCCESS;
}

static VkResult
get_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   (void)device;
   *value = read_value(sync);
   return VK_SUCCESS;
}

static VkResult
reset(struct vk_device *device, struct vk_sync *sync)
{
   return init(device, sync, 0);
}

static VkResult
move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   return init(device, dst, __atomic_exchange_n(&state(src)->value, 0, __ATOMIC_ACQ_REL));
}

static VkResult
wait_many(struct vk_device *device, uint32_t count, const struct vk_sync_wait *waits,
          enum vk_sync_wait_flags flags, uint64_t deadline)
{
   (void)device;
   bool any = (flags & VK_SYNC_WAIT_ANY) != 0;

   for (;;) {
      unsigned signaled = 0;
      for (unsigned i = 0; i < count; i++) {
         struct vk_sync *sync = waits[i].sync;
         uint64_t threshold = sync->flags & VK_SYNC_IS_TIMELINE ? waits[i].wait_value : 1;
         if (read_value(sync) >= threshold)
            signaled++;
      }
      if ((any && signaled) || (!any && signaled == count))
         return VK_SUCCESS;
      uint64_t now = os_time_get_nano();
      if (now >= deadline)
         return VK_TIMEOUT;
      os_time_sleep(deadline - now >= 1000000 ? 1000 : (deadline - now + 999) / 1000);
   }
}

const struct vk_sync_type vk_sync_hakios_type = {
   .size = sizeof(struct hakios_sync),
   .features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_TIMELINE |
               VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_WAIT_ANY |
               VK_SYNC_FEATURE_WAIT_PENDING,
   .init = init,
   .finish = finish,
   .signal = signal,
   .get_value = get_value,
   .reset = reset,
   .move = move,
   .wait_many = wait_many,
};

/* vkfill: the smallest end-to-end GPU check. vkCmdFillBuffer into one buffer, vkCmdCopyBuffer into a second,
 * a fence wait, then the CPU reads both back. N rounds with different patterns, so stale memory can't pass. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #x, r_); exit(1); } } while (0)

static uint32_t mem_type(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want)
{
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   fprintf(stderr, "no memory type\n");
   exit(1);
}

int main(int argc, char **argv)
{
   int rounds = argc > 1 ? atoi(argv[1]) : 4;
   VkDeviceSize size = argc > 2 ? strtoull(argv[2], NULL, 0) : 1 << 20;

   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));
   uint32_t n = 1;
   VkPhysicalDevice pd;
   VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !n) { fprintf(stderr, "no device (%d)\n", er); return 1; }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pd, &props);
   printf("device: %s\n", props.deviceName);
   if (strncmp(props.deviceName, "Turnip Adreno", 13) != 0) {
      fprintf(stderr, "expected a Turnip Adreno device\n");
      return 1;
   }

   float prio = 1;
   VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
   VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
   VkDevice dev;
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue q;
   vkGetDeviceQueue(dev, 0, 0, &q);

   VkBuffer buf[2];
   VkDeviceMemory mem[2];
   uint32_t *map[2];
   for (int i = 0; i < 2; i++) {
      VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
      CHECK(vkCreateBuffer(dev, &bci, NULL, &buf[i]));
      VkMemoryRequirements mr;
      vkGetBufferMemoryRequirements(dev, buf[i], &mr);
      VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                   .memoryTypeIndex = mem_type(pd, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
      CHECK(vkAllocateMemory(dev, &mai, NULL, &mem[i]));
      CHECK(vkBindBufferMemory(dev, buf[i], mem[i], 0));
      CHECK(vkMapMemory(dev, mem[i], 0, size, 0, (void **)&map[i]));
   }

   VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
   VkCommandBuffer cb;
   CHECK(vkAllocateCommandBuffers(dev, &cai, &cb));
   VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence;
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));

   int bad = 0;
   for (int r = 0; r < rounds; r++) {
      uint32_t pattern = 0x5a000000u | (uint32_t)(r * 0x10101 + 1);
      memset(map[0], 0, size);
      memset(map[1], 0xff, size);

      VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      CHECK(vkBeginCommandBuffer(cb, &bi));
      vkCmdFillBuffer(cb, buf[0], 0, size, pattern);
      VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT };
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      VkBufferCopy region = { .size = size };
      vkCmdCopyBuffer(cb, buf[0], buf[1], 1, &region);
      VkMemoryBarrier hb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cb));

      VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
      CHECK(vkQueueSubmit(q, 1, &si, fence));
      CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
      CHECK(vkResetFences(dev, 1, &fence));

      size_t words = size / 4, wrong[2] = { 0, 0 };
      for (int b = 0; b < 2; b++)
         for (size_t i = 0; i < words; i++)
            if (map[b][i] != pattern)
               wrong[b]++;
      printf("round %d: pattern %08x, fill %zu/%zu wrong (first %08x), copy %zu/%zu wrong (first %08x)\n", r, pattern,
             wrong[0], words, map[0][0], wrong[1], words, map[1][0]);
      bad |= wrong[0] || wrong[1];
   }
   printf(bad ? "vkfill: FAIL\n" : "vkfill: OK\n");
   for (int i = 0; i < 2; i++) {
      vkUnmapMemory(dev, mem[i]);
      vkDestroyBuffer(dev, buf[i], NULL);
      vkFreeMemory(dev, mem[i], NULL);
   }
   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   return bad;
}

/* SPDX-License-Identifier: MIT */
/* Probe the guest display through the Vulkan loader. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

static void
check(VkResult result, const char *operation)
{
   if (result != VK_SUCCESS) {
      fprintf(stderr, "vkdisplay: %s returned %d\n", operation, result);
      exit(1);
   }
}

#define CHECK(call) check((call), #call)

static void
require(int condition, const char *message)
{
   if (!condition) {
      fprintf(stderr, "vkdisplay: %s\n", message);
      exit(1);
   }
}

struct failed_allocation {
   unsigned calls;
   unsigned outstanding;
};

static VKAPI_ATTR void *VKAPI_CALL
allocate_once(void *data, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (void)scope;
   struct failed_allocation *state = data;
   void *address = NULL;
   if (state->calls++ || posix_memalign(&address, alignment < sizeof(void *) ? sizeof(void *) : alignment, size))
      return NULL;
   state->outstanding++;
   return address;
}

static VKAPI_ATTR void *VKAPI_CALL
reject_reallocation(void *data, void *old, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (void)data;
   (void)old;
   (void)size;
   (void)alignment;
   (void)scope;
   return NULL;
}

static VKAPI_ATTR void VKAPI_CALL
free_allocation(void *data, void *address)
{
   struct failed_allocation *state = data;
   if (address) {
      state->outstanding--;
      free(address);
   }
}

static void
check_allocation_failure(VkDevice device, const VkSwapchainCreateInfoKHR *info)
{
   struct failed_allocation state = {0};
   VkAllocationCallbacks allocator = {
      .pUserData = &state, .pfnAllocation = allocate_once,
      .pfnReallocation = reject_reallocation, .pfnFree = free_allocation,
   };
   VkSwapchainKHR rejected = VK_NULL_HANDLE;
   require(vkCreateSwapchainKHR(device, info, &allocator, &rejected) == VK_ERROR_OUT_OF_HOST_MEMORY &&
           state.calls >= 2 && state.outstanding == 0, "swapchain allocation failure leaked state");
   puts("vkdisplay: partial swapchain allocation failure cleaned up");
}

static uint64_t
nanos(void)
{
   struct timespec time;
   clock_gettime(CLOCK_MONOTONIC, &time);
   return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static void
present_frames(VkPhysicalDevice physical, VkSurfaceKHR surface, VkExtent2D extent, int preview)
{
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueCount = 1, .pQueuePriorities = &priority,
   };
   const char *extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension,
   };
   VkDevice device;
   CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);

   VkSemaphoreCreateInfo semaphore_info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   VkSemaphore ready, rendered;
   CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &ready));
   CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &rendered));
   VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
   VkCommandBufferAllocateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
   };
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &buffer_info, &cmd));

   VkSwapchainCreateInfoKHR chain_info = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
      .minImageCount = 2, .imageFormat = VK_FORMAT_R8G8B8A8_UNORM,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = extent, .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE,
   };
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   check_allocation_failure(device, &chain_info);
   for (unsigned cycle = 0; cycle < 2; cycle++) {
      chain_info.oldSwapchain = swapchain;
      CHECK(vkCreateSwapchainKHR(device, &chain_info, NULL, &swapchain));
      if (chain_info.oldSwapchain) {
         uint32_t retired_index;
         require(vkAcquireNextImageKHR(device, chain_info.oldSwapchain, 0, ready, VK_NULL_HANDLE,
                                      &retired_index) == VK_ERROR_OUT_OF_DATE_KHR,
                 "retired swapchain still acquired images");
      }

      VkImage images[3];
      uint32_t count = 3;
      CHECK(vkGetSwapchainImagesKHR(device, swapchain, &count, images));
      require(count >= 2, "swapchain returned fewer than two images");
      for (unsigned frame = 0; frame < (preview ? 24u : 4u); frame++) {
         uint32_t index;
         CHECK(vkAcquireNextImageKHR(device, swapchain, 5000000000ull, ready, VK_NULL_HANDLE, &index));
         require(index < count, "swapchain returned an invalid image index");
         CHECK(vkResetCommandPool(device, pool, 0));
         VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
         CHECK(vkBeginCommandBuffer(cmd, &begin));
         VkImageMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = images[index], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         };
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &barrier);
         VkClearColorValue color = { .float32 = { frame % 2 == 0, frame % 2 == 1, cycle != 0, 1.0f } };
         vkCmdClearColorImage(cmd, images[index], barrier.newLayout, &color, 1, &barrier.subresourceRange);
         barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
         barrier.dstAccessMask = 0;
         barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
         barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL, 0, NULL, 1, &barrier);
         CHECK(vkEndCommandBuffer(cmd));

         VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
         VkSubmitInfo submit = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &ready, .pWaitDstStageMask = &stage,
            .commandBufferCount = 1, .pCommandBuffers = &cmd,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &rendered,
         };
         uint64_t submitted = nanos();
         CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
         VkPresentInfoKHR present = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered,
            .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index,
         };
         CHECK(vkQueuePresentKHR(queue, &present));
         CHECK(vkQueueWaitIdle(queue));
         printf("vkdisplay: presented cycle %u frame %u, image %u, submit to present %.2f ms\n",
                cycle, frame, index, (nanos() - submitted) / 1000000.0);
         if (frame == 0 && chain_info.oldSwapchain)
            vkDestroySwapchainKHR(device, chain_info.oldSwapchain, NULL);
         if (preview)
            usleep(400000);
      }
   }

   vkDestroySwapchainKHR(device, swapchain, NULL);
   vkDestroyCommandPool(device, pool, NULL);
   vkDestroySemaphore(device, rendered, NULL);
   vkDestroySemaphore(device, ready, NULL);
   vkDestroyDevice(device, NULL);
}

int
main(int argc, char **argv)
{
   const char *extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1,
   };
   VkInstanceCreateInfo instance_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
      .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions,
   };
   VkInstance instance;
   CHECK(vkCreateInstance(&instance_info, NULL, &instance));

   uint32_t count = 1;
   VkPhysicalDevice physical;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical));
   require(count == 1, "expected one Vulkan physical device");

   VkDisplayPropertiesKHR display;
   CHECK(vkGetPhysicalDeviceDisplayPropertiesKHR(physical, &count, &display));
   require(count == 1, "expected one guest display");
   VkDisplayModePropertiesKHR mode;
   CHECK(vkGetDisplayModePropertiesKHR(physical, display.display, &count, &mode));
   require(count == 1 && mode.parameters.refreshRate, "expected one fixed display mode");
   VkDisplayPlanePropertiesKHR plane;
   CHECK(vkGetPhysicalDeviceDisplayPlanePropertiesKHR(physical, &count, &plane));
   require(count == 1 && plane.currentDisplay == display.display, "expected one active display plane");
   VkDisplayKHR supported;
   CHECK(vkGetDisplayPlaneSupportedDisplaysKHR(physical, 0, &count, &supported));
   require(count == 1 && supported == display.display, "display plane did not list the display");
   VkDisplayPlaneCapabilitiesKHR plane_caps;
   CHECK(vkGetDisplayPlaneCapabilitiesKHR(physical, mode.displayMode, 0, &plane_caps));
   require(plane_caps.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
           "display plane did not support opaque scanout");

   VkExtent2D extent = mode.parameters.visibleRegion;
   VkDisplaySurfaceCreateInfoKHR surface_info = {
      .sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
      .displayMode = mode.displayMode,
      .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
      .imageExtent = extent,
   };
   VkSurfaceKHR surface;
   CHECK(vkCreateDisplayPlaneSurfaceKHR(instance, &surface_info, NULL, &surface));

   VkBool32 present;
   CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(physical, 0, surface, &present));
   require(present, "graphics queue cannot present to the display");
   VkSurfaceCapabilitiesKHR caps;
   CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
   require(extent.width && extent.height && caps.currentExtent.width == extent.width &&
           caps.currentExtent.height == extent.height && caps.minImageCount >= 2 &&
           (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "surface capabilities did not match the display mode");
   CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, NULL));
   require(count > 0, "surface did not offer any formats");
   printf("vkdisplay: passed (%s, %ux%u, %u mHz, %u formats)\n",
          display.displayName, extent.width, extent.height, mode.parameters.refreshRate, count);

   if (argc == 2) {
      int preview = strcmp(argv[1], "--preview") == 0;
      require(preview || strcmp(argv[1], "--present") == 0, "unknown mode");
      present_frames(physical, surface, extent, preview);
   }
   vkDestroySurfaceKHR(instance, surface, NULL);
   vkDestroyInstance(instance, NULL);
   return 0;
}

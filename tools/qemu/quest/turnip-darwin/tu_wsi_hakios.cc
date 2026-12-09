/* SPDX-License-Identifier: MIT */
#include "tu_device.h"
#include "tu_entrypoints.h"
#include "vk_util.h"
#include "wsi_common.h"

extern "C" uint64_t hakios_turnip_display_period(VkPhysicalDevice physical);

extern "C" uint64_t
hakios_turnip_display_period(VkPhysicalDevice physical)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   return dev->hakios_display_refresh ? 1000000000000ull / dev->hakios_display_refresh : 0;
}

static VkDisplayKHR
display_handle(VkPhysicalDevice physical)
{
   return (VkDisplayKHR)(uintptr_t)physical;
}

static VkDisplayModeKHR
mode_handle(VkPhysicalDevice physical)
{
   return (VkDisplayModeKHR)(uintptr_t)physical;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetPhysicalDeviceDisplayPropertiesKHR(VkPhysicalDevice physical,
                                         uint32_t *count, VkDisplayPropertiesKHR *properties)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayPropertiesKHR, out, properties, count);
   if (dev->hakios_display_refresh) {
      vk_outarray_append_typed(VkDisplayPropertiesKHR, &out, entry) {
         *entry = {
            .display = display_handle(physical),
            .displayName = "HakiOS virtio GPU scanout 0",
            .physicalDimensions = {0, 0},
            .physicalResolution = dev->hakios_display_extent,
            .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
            .planeReorderPossible = VK_FALSE,
            .persistentContent = VK_TRUE,
         };
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetPhysicalDeviceDisplayPlanePropertiesKHR(VkPhysicalDevice physical,
                                              uint32_t *count, VkDisplayPlanePropertiesKHR *properties)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayPlanePropertiesKHR, out, properties, count);
   if (dev->hakios_display_refresh) {
      vk_outarray_append_typed(VkDisplayPlanePropertiesKHR, &out, entry) {
         *entry = {display_handle(physical), 0};
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetDisplayPlaneSupportedDisplaysKHR(VkPhysicalDevice physical, uint32_t plane,
                                       uint32_t *count, VkDisplayKHR *displays)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayKHR, out, displays, count);
   if (dev->hakios_display_refresh && plane == 0) {
      vk_outarray_append_typed(VkDisplayKHR, &out, entry) {
         *entry = display_handle(physical);
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetDisplayModePropertiesKHR(VkPhysicalDevice physical, VkDisplayKHR display,
                               uint32_t *count, VkDisplayModePropertiesKHR *properties)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayModePropertiesKHR, out, properties, count);
   if (dev->hakios_display_refresh && display == display_handle(physical)) {
      vk_outarray_append_typed(VkDisplayModePropertiesKHR, &out, entry) {
         *entry = {mode_handle(physical), {dev->hakios_display_extent, dev->hakios_display_refresh}};
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_CreateDisplayModeKHR(VkPhysicalDevice physical, VkDisplayKHR display,
                         const VkDisplayModeCreateInfoKHR *info,
                         const VkAllocationCallbacks *allocator, VkDisplayModeKHR *mode)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   if (display != display_handle(physical) || !dev->hakios_display_refresh ||
       info->parameters.visibleRegion.width != dev->hakios_display_extent.width ||
       info->parameters.visibleRegion.height != dev->hakios_display_extent.height ||
       info->parameters.refreshRate != dev->hakios_display_refresh)
      return VK_ERROR_INITIALIZATION_FAILED;
   *mode = mode_handle(physical);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetDisplayPlaneCapabilitiesKHR(VkPhysicalDevice physical, VkDisplayModeKHR mode,
                                  uint32_t plane, VkDisplayPlaneCapabilitiesKHR *caps)
{
   VK_FROM_HANDLE(tu_physical_device, dev, physical);
   if (plane != 0 || mode != mode_handle(physical) || !dev->hakios_display_refresh)
      return VK_ERROR_INITIALIZATION_FAILED;
   *caps = {};
   caps->supportedAlpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
   caps->minSrcExtent = caps->maxSrcExtent = dev->hakios_display_extent;
   caps->minDstExtent = caps->maxDstExtent = dev->hakios_display_extent;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_CreateDisplayPlaneSurfaceKHR(VkInstance instance_handle,
                                const VkDisplaySurfaceCreateInfoKHR *info,
                                const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
   VK_FROM_HANDLE(tu_instance, instance, instance_handle);
   VK_FROM_HANDLE(tu_physical_device, dev, (VkPhysicalDevice)(uintptr_t)info->displayMode);
   if (dev->instance != instance || !dev->hakios_display_refresh ||
       info->planeIndex != 0 || info->planeStackIndex != 0 ||
       info->transform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
       info->alphaMode != VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR ||
       info->imageExtent.width != dev->hakios_display_extent.width ||
       info->imageExtent.height != dev->hakios_display_extent.height)
      return VK_ERROR_INITIALIZATION_FAILED;

   auto *display = (VkIcdSurfaceDisplay *)vk_zalloc2(
      &instance->vk.alloc, allocator, sizeof(VkIcdSurfaceDisplay), 8,
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!display)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   display->base.platform = VK_ICD_WSI_PLATFORM_DISPLAY;
   display->displayMode = info->displayMode;
   display->transform = info->transform;
   display->alphaMode = info->alphaMode;
   display->imageExtent = info->imageExtent;
   *surface = VkIcdSurfaceBase_to_handle(&display->base);
   return VK_SUCCESS;
}

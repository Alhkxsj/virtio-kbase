#include <vulkan/vulkan.h>
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned total, multi, combos;

static void
check(VkPhysicalDevice gpu, VkFormat format)
{
   VkDrmFormatModifierProperties2EXT wide[64];
   VkDrmFormatModifierPropertiesEXT narrow[64];
   VkDrmFormatModifierPropertiesList2EXT l2 = {
      .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT,
   };
   VkDrmFormatModifierPropertiesListEXT l = {
      .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
   };
   VkFormatProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &l,
   };
   if (getenv("TRACE_CASES")) {
      printf("format %d\n", format);
      fflush(stdout);
   }
   vkGetPhysicalDeviceFormatProperties2(gpu, format, &props);
   props.pNext = &l2;
   vkGetPhysicalDeviceFormatProperties2(gpu, format, &props);
   const uint32_t n = l2.drmFormatModifierCount;
   assert(n == l.drmFormatModifierCount && n <= 64);
   if (format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ||
       format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16)
      assert(n == 1);
   l.pDrmFormatModifierProperties = narrow;
   l2.pDrmFormatModifierProperties = wide;
   props.pNext = &l;
   vkGetPhysicalDeviceFormatProperties2(gpu, format, &props);
   props.pNext = &l2;
   vkGetPhysicalDeviceFormatProperties2(gpu, format, &props);
   assert(n == l.drmFormatModifierCount && n == l2.drmFormatModifierCount);
   total++;
   for (unsigned i = 0; i < n; i++) {
      assert(wide[i].drmFormatModifier == narrow[i].drmFormatModifier);
      assert(wide[i].drmFormatModifierPlaneCount == narrow[i].drmFormatModifierPlaneCount);
      combos++;
      if (wide[i].drmFormatModifierPlaneCount < 2)
         continue;
      multi++;
      assert(wide[i].drmFormatModifier == 0);
      if (!(wide[i].drmFormatModifierTilingFeatures &
            VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT))
         continue;
      VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
         .drmFormatModifier = wide[i].drmFormatModifier,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      VkPhysicalDeviceImageFormatInfo2 info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
         .pNext = &mod, .format = format, .type = VK_IMAGE_TYPE_2D,
         .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
         .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
      };
      VkImageFormatProperties2 out = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
      assert(vkGetPhysicalDeviceImageFormatProperties2(gpu, &info, &out) == VK_SUCCESS);
   }
}

int
main(void)
{
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .apiVersion = VK_API_VERSION_1_3,
   };
   VkInstanceCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   VkInstance inst;
   assert(vkCreateInstance(&ci, NULL, &inst) == VK_SUCCESS);
   uint32_t count = 0;
   assert(vkEnumeratePhysicalDevices(inst, &count, NULL) == VK_SUCCESS && count);
   VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
   assert(devices && vkEnumeratePhysicalDevices(inst, &count, devices) == VK_SUCCESS);
   VkPhysicalDevice dev = VK_NULL_HANDLE;
   for (unsigned i = 0; i < count; i++) {
      VkPhysicalDeviceDriverProperties driver = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
      };
      VkPhysicalDeviceProperties2 props = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
         .pNext = &driver,
      };
      vkGetPhysicalDeviceProperties2(devices[i], &props);
      if (driver.driverID == VK_DRIVER_ID_MESA_PANVK) {
         dev = devices[i];
         break;
      }
   }
   free(devices);
   if (!dev) {
      fprintf(stderr, "PanVK unavailable\n");
      vkDestroyInstance(inst, NULL);
      return 77;
   }
   for (int n = 0; n <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; n++)
      check(dev, (VkFormat)n);
   for (int n = VK_FORMAT_G8B8G8R8_422_UNORM; n <= VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM; n++)
      check(dev, (VkFormat)n);
   for (int n = VK_FORMAT_G8_B8R8_2PLANE_444_UNORM; n <= VK_FORMAT_G16_B16R16_2PLANE_444_UNORM; n++)
      check(dev, (VkFormat)n);
   printf("formats=%u combinations=%u multiplanar=%u\n", total, combos, multi);
   assert(multi > 0);
   vkDestroyInstance(inst, NULL);
   return 0;
}

/* mnc: the Vulkan functions that AMD's backend calls by name. This runtime does not link libvulkan, it
 * loads it (rsx_vulkan_backend.c), so they are pointers here, set by rsx_fsr3_create. Force-included
 * before the SDK's own include of vulkan.h. */
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#define FSR3_VULKAN_CALLS(X) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkGetPhysicalDeviceFeatures2) \
    X(vkCreateBuffer) \
    X(vkGetDeviceProcAddr)

/* Under names of our own: another library in the program may have the plain ones. */
#define vkEnumerateDeviceExtensionProperties fsr3_vkEnumerateDeviceExtensionProperties
#define vkGetPhysicalDeviceMemoryProperties  fsr3_vkGetPhysicalDeviceMemoryProperties
#define vkGetPhysicalDeviceProperties        fsr3_vkGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceProperties2       fsr3_vkGetPhysicalDeviceProperties2
#define vkGetPhysicalDeviceFeatures          fsr3_vkGetPhysicalDeviceFeatures
#define vkGetPhysicalDeviceFeatures2         fsr3_vkGetPhysicalDeviceFeatures2
#define vkCreateBuffer                       fsr3_vkCreateBuffer
#define vkGetDeviceProcAddr                  fsr3_vkGetDeviceProcAddr

extern PFN_vkEnumerateDeviceExtensionProperties fsr3_vkEnumerateDeviceExtensionProperties;
extern PFN_vkGetPhysicalDeviceMemoryProperties  fsr3_vkGetPhysicalDeviceMemoryProperties;
extern PFN_vkGetPhysicalDeviceProperties        fsr3_vkGetPhysicalDeviceProperties;
extern PFN_vkGetPhysicalDeviceProperties2       fsr3_vkGetPhysicalDeviceProperties2;
extern PFN_vkGetPhysicalDeviceFeatures          fsr3_vkGetPhysicalDeviceFeatures;
extern PFN_vkGetPhysicalDeviceFeatures2         fsr3_vkGetPhysicalDeviceFeatures2;
extern PFN_vkCreateBuffer                       fsr3_vkCreateBuffer;
extern PFN_vkGetDeviceProcAddr                  fsr3_vkGetDeviceProcAddr;

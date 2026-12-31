#include "graphics_cards.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>

#include <cstdint>

std::vector<std::string>
GraphicsCards()
{
	std::vector<std::string> names;
	// Loaded here and not linked, so that the launcher also opens on a machine without Vulkan and can say so.
	void *const library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
	if (library == nullptr)
	{
		return names;
	}
	const auto find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
	const auto create = find != nullptr ? reinterpret_cast<PFN_vkCreateInstance>(find(nullptr, "vkCreateInstance")) : nullptr;
	VkApplicationInfo application{};
	application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	application.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo info{};
	info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	info.pApplicationInfo = &application;
	VkInstance instance = VK_NULL_HANDLE;
	if (create != nullptr && create(&info, nullptr, &instance) == VK_SUCCESS)
	{
		const auto list = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(find(instance, "vkEnumeratePhysicalDevices"));
		const auto describe = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(find(instance, "vkGetPhysicalDeviceProperties"));
		const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(find(instance, "vkDestroyInstance"));
		uint32_t count = 0;
		if (list(instance, &count, nullptr) == VK_SUCCESS && count != 0)
		{
			std::vector<VkPhysicalDevice> devices(count);
			if (list(instance, &count, devices.data()) == VK_SUCCESS)
			{
				devices.resize(count);
				for (const VkPhysicalDevice device : devices)
				{
					VkPhysicalDeviceProperties properties{};
					describe(device, &properties);
					names.emplace_back(properties.deviceName);
				}
			}
		}
		destroy(instance, nullptr);
	}
	dlclose(library);
	return names;
}

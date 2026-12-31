// The graphics cards that Vulkan finds, in its order: the game's PS3RECOMP_VK_DEVICE is a place in this list.

#pragma once

#include <string>
#include <vector>

// Empty when there is no Vulkan.
std::vector<std::string> GraphicsCards();

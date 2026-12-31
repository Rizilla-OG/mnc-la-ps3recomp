# AMD FidelityFX SDK 1.1.4: the FSR 3.1 upscaler (MIT, see LICENSE.txt)

From https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag v1.1.4. Only what the upscaler needs is kept, in the
SDK's own layout: the upscaler (`src/components/fsr3upscaler/`), the Vulkan backend (`src/backends/vk/ffx_vk.cpp`), the
tables of its shaders, the shared helpers, and the GPU headers that they include. `libs/video/rsx_fsr3.cpp` is the only
user; the CMake option `PS3RECOMP_FSR3` turns all of it on or off.

- `generated/`: the Vulkan shaders in all their variants, made from the SDK's sources with AMD's `FidelityFX_SC.exe`.
- `ffx_linux_compat.h` (not AMD's; written for this runtime, MIT): the Windows string functions and `_countof`, for GCC
  and Clang on Linux. Force-included into AMD's files.
- `ffx_vulkan_calls.h` (not AMD's): the Vulkan functions that the backend calls by name, as pointers. This runtime loads
  libvulkan while it runs and does not link it. Force-included too.

Changes to AMD's files. They were made for OpenTech2 and are marked `optech2`:

- `src/backends/vk/ffx_vk.cpp`
  - Its scratch arrays start on 32-byte steps: `EffectContext` is `alignas(32)` and GCC uses aligned stores on it.
  - Without the KHR name it uses `vkGetBufferMemoryRequirements2` of Vulkan 1.1.
  - A barrier on an image with depth and stencil names both.
  - The descriptor pool counts all six of its sizes. It said five and left out the storage buffers.
- `include/FidelityFX/host/ffx_fsr3upscaler.h`: twice the room for the context outside Windows, where `wchar_t` is 4 bytes.
- `src/shared/ffx_message.cpp`: includes `ffx_util.h` for `FFX_UNUSED`.

Known and left as AMD ships it: the validation layers warn that `rw_luma_history` is declared `rgba8` in
`ffx_fsr3upscaler_callbacks_glsl.h` while its image is RGBA16F. Correct pictures on RADV.

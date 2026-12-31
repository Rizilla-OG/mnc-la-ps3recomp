# What comes from others

Our own code, in `port/`, `launcher/`, `tools/` and `packaging/`, is under the GPL, version 2 or later ([LICENSE](LICENSE)).

| What | Where | From | License |
|---|---|---|---|
| ps3recomp, with our changes | `ps3recomp/` | [sp00nznet/ps3recomp](https://github.com/sp00nznet/ps3recomp) and its [contributors](ps3recomp/CONTRIBUTORS.md) | [MIT](ps3recomp/LICENSE) |
| FidelityFX SDK 1.1.4, the FSR 3.1 upscaler | `ps3recomp/third_party/fsr3/` | [AMD](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) | [MIT](ps3recomp/third_party/fsr3/LICENSE.txt) |
| SMAA | `ps3recomp/third_party/smaa/` | [Jorge Jimenez and others](https://github.com/iryoku/smaa) | [MIT](ps3recomp/third_party/smaa/LICENSE.txt) |
| Dear ImGui 1.93.1, for the launcher | `launcher/third_party/imgui/` | [Omar Cornut and others](https://github.com/ocornut/imgui) | [MIT](launcher/third_party/imgui/LICENSE.txt) |
| Karla, the launcher's font | `launcher/third_party/karla/` | [Jonathan Pinhorn](https://github.com/googlefonts/karla) | [SIL OFL 1.1](launcher/third_party/karla/OFL.txt) |
| stb_image, stb_image_write, stb_truetype | `ps3recomp/libs/codec/`, `ps3recomp/libs/font/` | [Sean Barrett and others](https://github.com/nothings/stb) | MIT or public domain, see the end of each file |

The build uses these libraries of your system: SDL2 (zlib), OpenSSL (Apache 2.0), Opus (BSD), glslang and SPIRV-Tools (BSD, Apache 2.0
and others), and the Vulkan headers (Apache 2.0). An AppImage that you make has copies of them inside, together with your system's C and
C++ libraries (LGPL, and GPL with the runtime exception).

`packaging/make_appimage.sh` downloads [appimagetool](https://github.com/AppImage/appimagetool) and the
[AppImage runtime](https://github.com/AppImage/type2-runtime), both MIT.

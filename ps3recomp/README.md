# ps3recomp, as this port uses it

This is a copy of [ps3recomp](https://github.com/sp00nznet/ps3recomp) by sp00nznet and contributors: a translator that turns a PS3
program into C and C++, and a runtime that stands in for the console. We changed a lot in it for Midnight Club: Los Angeles, mostly
to make it faster. Our changes are marked `mnc` in the comments. If you want to bring another game to the PC, please start from the
original.

What was left out, because this port doesn't need it: the tests, the documentation, the tools for other games, the ATRAC decoder, and
everything that carries the console's keys. `libs/filesystem/edat.c` and `runtime/ppu/sdata_decrypt.h` are short stand-ins that refuse
encrypted files.

License: MIT, see [LICENSE](LICENSE). Who wrote what is in [CONTRIBUTORS.md](CONTRIBUTORS.md).

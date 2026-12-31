#!/bin/sh
# convert.sh: builds ppu_registers and converts the game's translated PPU code with it. Has to run again
# after every new translation, and when a build file in port/ starts to replace another function (--wrap).
# usage: convert.sh <translated folder> <output folder> <folder for the program> [more options for ppu_registers]
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
"${CXX:-g++}" -std=c++20 -O2 -Wall -Wextra "$here/ppu_registers.cpp" "$here/register_contracts.cpp" -lpthread -o "$3/ppu_registers"
# --shown: port/mnc_edge_rings.cpp takes the geometry manager from r31 in the call that returns there
"$3/ppu_registers" "$1" "$2" --replaced "$root/port" --shown 005632AC:31 $4 $5 $6 $7

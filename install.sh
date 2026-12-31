#!/bin/bash
# Builds Midnight Club: Los Angeles for Linux out of your own PS3 copy, and installs it for your user.
#
#   ./install.sh [options] <folder of your game>
#
# <folder of your game> is the one that has PS3_GAME in it. It's only needed the first time. Without it, the script looks
# in the folder game/ next to it, and then at where the game was the last time.
#
#   --check             only look whether everything needed is there
#   --firmware <dir>    the PS3's firmware, unpacked (dev_flash). Without it: the one installed in RPCS3
#   --eboot <file>      the decrypted EBOOT.BIN. Without it, RPCS3 decrypts the one in your game's folder
#   --copy              copy the game's files (5.3 GB) instead of linking to your folder
#   --data <dir>        where the game goes. Without it: ~/.local/share/mnc-la-ps3recomp
#   --appimage          also pack an AppImage, for your other machines
#   --profile           build with a recording of how you play, which can make it a bit faster. Takes two builds
#   --jobs <n>          how many things to do at once. Without it: what your CPU and memory allow
#   --no-menu           no entry in the applications menu
#
# Nothing here needs root, and nothing of your game leaves your machine.
set -Eeuo pipefail
# Nothing may end this script without a word.
trap '[ "$BASH_SUBSHELL" != 0 ] || echo "install.sh stopped at line $LINENO, and that is a fault of ours. Please report it, with everything from above." >&2' ERR
name=mnc-la-ps3recomp
here="$(cd "$(dirname "$0")" && pwd)"
data="${XDG_DATA_HOME:-$HOME/.local/share}/$name"
game="" firmware="" eboot="" jobs=""
only_check=0 copy_game=0 appimage=0 menu=1 make_profile=0

Say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
Fail() { printf '\n%s\n' "$*" >&2; exit 1; }
Usage() { sed -n '2,/^set -/{/^set -/d;s/^# \{0,1\}//p}' "$here/install.sh"; }

while [ $# -gt 0 ]
do
	case "$1" in
		--firmware | --eboot | --data | --jobs)
			[ $# -ge 2 ] || Fail "$1 needs a value"
			case "$1" in
				--firmware) firmware="$2" ;;
				--eboot) eboot="$2" ;;
				--data) data="$2" ;;
				--jobs) jobs="$2" ;;
			esac
			shift ;;
		--check) only_check=1 ;;
		--copy) copy_game=1 ;;
		--appimage) appimage=1 ;;
		--profile) make_profile=1 ;;
		--no-menu) menu=0 ;;
		-h | --help) Usage; exit 0 ;;
		-*) Fail "I don't know the option $1. Try --help." ;;
		*) [ -z "$game" ] || Fail "Only one folder, please. If its name has spaces, put it in quotes."; game="$1" ;;
	esac
	shift
done
[ "$(id -u)" != 0 ] || Fail "Please run this as your normal user, not as root."
data="$(realpath -m "$data")"

# --- 1. Tools and libraries ----------------------------------------------------------------------------------------------
Say "Looking for what's needed"
missing=()
Need() { command -v "$1" > /dev/null || missing+=("$2"); }
Need clang "clang"
Need clang++ "clang (C++)"
Need ld.lld "lld"
Need llvm-ar "llvm (llvm-ar, llvm-ranlib)"
Need cmake "cmake"
Need ninja "ninja"
Need pkg-config "pkg-config"
Need python3 "python 3.10 or newer"
Need curl "curl"
if command -v python3 > /dev/null && ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 10))'
then
	missing+=("python 3.10 or newer")
fi
HasHeader() { echo "#include <$1>" | clang++ -std=c++20 ${2:-} -E -x c++ - > /dev/null 2>&1; }
if command -v clang++ > /dev/null && command -v pkg-config > /dev/null
then
	pkg-config --exists sdl2 || missing+=("SDL2 (development files)")
	pkg-config --exists opus || missing+=("opus (development files)")
	pkg-config --atleast-version=3.0 openssl || missing+=("OpenSSL 3 (development files)")
	HasHeader vulkan/vulkan.h || missing+=("Vulkan headers")
	HasHeader glslang/Public/ShaderLang.h || missing+=("glslang (development files)")
	HasHeader spirv-tools/libspirv.hpp || missing+=("SPIRV-Tools (development files)")
	# Older Clang can't promise the tail calls that the translated code is made of.
	[ "$(clang -dumpversion | cut -d. -f1)" -ge 17 ] || missing+=("clang 17 or newer (this is $(clang -dumpversion))")
fi
if [ "$make_profile" = 1 ]
then
	Need llvm-profdata "llvm (llvm-profdata, for --profile)"
	! command -v clang > /dev/null || [ "$(clang -dumpversion | cut -d. -f1)" -ge 20 ] || missing+=("clang 20 or newer, for --profile (this is $(clang -dumpversion))")
fi
grep -qw avx2 /proc/cpuinfo || Fail "This CPU has no AVX2. The port can't run on it."
if [ ${#missing[@]} -gt 0 ]
then
	printf '  missing: %s\n' "${missing[@]}"
	distribution="$(. /etc/os-release 2> /dev/null; echo "${ID:-} ${ID_LIKE:-}")"
	case " $distribution " in
		*" arch "*) hint="sudo pacman -S --needed clang lld llvm cmake ninja pkgconf python curl sdl2-compat opus openssl vulkan-headers glslang spirv-tools" ;;
		*" fedora "*) hint="sudo dnf install clang lld llvm cmake ninja-build pkgconf python3 curl SDL2-devel opus-devel openssl-devel vulkan-headers glslang-devel spirv-tools-devel" ;;
		*" debian "* | *" ubuntu "*) hint="sudo apt install clang lld llvm cmake ninja-build pkg-config python3 curl libsdl2-dev libopus-dev libssl-dev libvulkan-dev glslang-dev glslang-tools spirv-tools" ;;
		*) hint="" ;;
	esac
	[ -z "$hint" ] || printf '\nOn your distribution, this should get them:\n  %s\n' "$hint"
	Fail "Install these, then run the script again."
fi
echo "  all there (clang $(clang -dumpversion))"

# Linking needs the most memory: about 1.5 GB for each thing done at once.
memory_gb="$(awk '/^MemTotal/ {print int($2 / 1048576)}' /proc/meminfo)"
if [ -z "$jobs" ]
then
	jobs="$(nproc)"
	[ $((memory_gb * 2 / 3)) -ge "$jobs" ] || jobs=$((memory_gb * 2 / 3))
	[ "$jobs" -ge 1 ] || jobs=1
fi
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || Fail "--jobs needs a number"
[ "$memory_gb" -ge 7 ] || echo "  This machine has $memory_gb GB of memory. That's little for the build, so it may take long or run out."

# --- 2. Your game --------------------------------------------------------------------------------------------------------
Say "Your copy of the game"
if [ -z "$game" ]
then
	if [ -d "$here/game/PS3_GAME" ]
	then
		game="$here/game"
	elif [ -d "$data/game/PS3_GAME" ]
	then
		game="$data/game"
	elif [ -f "$here/build/game_folder" ]
	then
		game="$(cat "$here/build/game_folder")"
	fi
fi
if [ -z "$game" ]
then
	[ "$only_check" = 1 ] && { echo "  no folder given"; exit 0; }
	Fail "Where is your game? Call it like this: ./install.sh /path/to/your/game
or put the folder PS3_GAME of your copy into $here/game"
fi
# The folder PS3_GAME itself, or the one with the game's archives, will do as well.
game="$(realpath "$game")"
for _ in 1 2
do
	case "$(basename "$game")" in PS3_GAME | USRDIR) game="$(dirname "$game")" ;; esac
done
files="$game/PS3_GAME/USRDIR"
[ -d "$files" ] || Fail "There is no PS3_GAME/USRDIR in $game. If your copy is an .iso file, unpack it first."
for file in carchive_audio.rpf carchive_cache.rpf carchive_cache2.rpf carchive_music.rpf
do
	[ -f "$files/$file" ] || Fail "$files/$file is missing. This needs the Complete Edition, and a complete copy of it."
done
title="$(tr -d '\0' < "$game/PS3_GAME/PARAM.SFO" 2> /dev/null | grep -aoE 'BL(US|ES|JM|AS|KS)[0-9]{5}' | head -n 1 || true)"
echo "  $game (${title:-unknown release})"
mkdir -p "$here/build"
echo "$game" > "$here/build/game_folder"
[ "$title" = BLUS30442 ] || echo "  Careful: only BLUS30442 has been tried so far."

# The first program segments of the right EBOOT, whoever decrypted it.
RightEboot()
{
	python3 - "$1" <<'PYTHON'
import hashlib, struct, sys
data = open(sys.argv[1], "rb").read()
if data[:4] != b"\x7fELF":
    sys.exit(1)
table, count = struct.unpack(">Q", data[32:40])[0], struct.unpack(">H", data[56:58])[0]
loaded = hashlib.sha256()
for index in range(count):
    kind, _, offset, _, _, size = struct.unpack(">IIQQQQ", data[table + index * 56:table + index * 56 + 40])
    if kind == 1:
        loaded.update(data[offset:offset + size])
sys.exit(loaded.hexdigest() != "d81aca1e7237782a36ddea2ccbddd2f013d4a5c683efbc82ce0bdbea2d1e51d4")
PYTHON
}
if [ -z "$eboot" ]
then
	for candidate in "$files/EBOOT.elf" "$files/EBOOT.ELF" "$here/game/EBOOT.elf" "$data/EBOOT.elf" "$here/build/eboot/EBOOT.elf"
	do
		if [ -f "$candidate" ] && RightEboot "$candidate"
		then
			eboot="$candidate"
			break
		fi
	done
fi
if [ -z "$eboot" ]
then
	how="Decrypt $files/EBOOT.BIN with RPCS3 (menu Utilities, Decrypt PS3 Binaries), then call this script with
  --eboot /path/to/EBOOT.elf"
	command -v rpcs3 > /dev/null || Fail "The game's program is still encrypted, and there is no rpcs3 command to change that.
$how"
	echo "  RPCS3 decrypts EBOOT.BIN"
	mkdir -p "$here/build/eboot"
	cp -f "$files/EBOOT.BIN" "$here/build/eboot/EBOOT.BIN"
	env -u DISPLAY -u WAYLAND_DISPLAY QT_QPA_PLATFORM=offscreen timeout 120 rpcs3 --decrypt "$here/build/eboot/EBOOT.BIN" \
		> "$here/build/eboot/rpcs3.log" 2>&1 || true
	eboot="$here/build/eboot/EBOOT.elf"
	[ -f "$eboot" ] || Fail "RPCS3 didn't do it, see $here/build/eboot/rpcs3.log
$how"
fi
[ -f "$eboot" ] || Fail "There is no $eboot"
RightEboot "$eboot" || Fail "$eboot is not the program this port was made for. It has to be the decrypted EBOOT.BIN of the
Complete Edition (BLUS30442), without a patch or an update applied to it."
eboot="$(realpath "$eboot")"
echo "  program: $eboot"

# --- 3. The firmware ------------------------------------------------------------------------------------------------------
if [ -z "$firmware" ]
then
	for candidate in "$here/game/dev_flash" "${XDG_CONFIG_HOME:-$HOME/.config}/rpcs3/dev_flash" "$HOME/.var/app/net.rpcs3.RPCS3/config/rpcs3/dev_flash" "$data/dev_flash"
	do
		if [ -f "$candidate/sys/external/flashMP3.pic" ]
		then
			firmware="$candidate"
			break
		fi
	done
fi
[ -n "$firmware" ] || Fail "I can't find the PS3's firmware. Download it from playstation.com, install it in RPCS3 (menu File, Install Firmware),
and run this script again. If it's somewhere else already: --firmware /path/to/dev_flash"
firmware="$(realpath "$firmware")"
[ -f "$firmware/sys/external/flashMP3.pic" ] || Fail "There is no sys/external/flashMP3.pic in $firmware"
echo "  firmware: $firmware"
[ "$only_check" = 0 ] || { printf '\nEverything is there.\n'; exit 0; }

FreeGb() { df -BG --output=avail "$1" | tail -n 1 | tr -dc 0-9; }
[ -d "$here/build/port" ] || [ "$(FreeGb "$here")" -ge 3 ] || Fail "The build needs about 2 GB in $here, and there are only $(FreeGb "$here") GB free."

# --- 4. Translate ----------------------------------------------------------------------------------------------------------
# Only when something changed: the program, the translator, or our parts that it leaves room for.
translated="$here/build/translated"
stamp="$( (sha256sum < "$eboot"; cd "$here"; find tools ps3recomp/tools ps3recomp/libs port -name '*.sh' -o -name '*.py' -o -name '*.cmake' -o -path 'tools/*.cpp' -o -path 'ps3recomp/libs/*.c' |
	LC_ALL=C sort | xargs sha256sum) | sha256sum | cut -d' ' -f1)"
if [ "$(cat "$translated/STAMP" 2> /dev/null)" = "$stamp" ]
then
	Say "The game is translated already"
else
	Say "Translating the game to C++ (a minute or a few)"
	rm -rf "$translated"
	mkdir -p "$translated"
	started=$SECONDS
	JOBS="$jobs" CXX=clang++ "$here/tools/translate_game.sh" "$eboot" "$firmware" "$translated" > "$here/build/translate.log" 2>&1 ||
		{ tail -n 20 "$here/build/translate.log" >&2; Fail "The translation failed. The whole log is $here/build/translate.log"; }
	echo "$stamp" > "$translated/STAMP"
	echo "  done in $((SECONDS - started)) seconds"
fi

# --- 5. Build ----------------------------------------------------------------------------------------------------------------
# Builds the program in the folder build/$1. The other arguments are for cmake.
Build()
{
	local folder="$here/build/$1"
	shift
	local started=$SECONDS
	cmake -DMNC_TRANSLATED="$translated" -DPORT_SPU_INPUTS="$eboot" -DMNC_LINK_JOBS="$jobs" "$@" -C "$here/port/build_settings.cmake" \
		-G Ninja -S "$here/ps3recomp/templates/project" -B "$folder" > "$here/build/configure.log" 2>&1 ||
		{ tail -n 30 "$here/build/configure.log" >&2; Fail "The build could not be set up. The whole log is $here/build/configure.log"; }
	nice -n 10 ninja -C "$folder" -j "$jobs" "$name" 2>&1 | tee "$here/build/build.log" | {
		if [ -t 1 ]; then cat; else grep -E '^ninja|error|FAILED' || true; fi
	}
	echo "  done in $(((SECONDS - started) / 60)) min $(((SECONDS - started) % 60)) s"
}

# The profile of an earlier --profile is used again. Another version of the compiler can't be trusted to understand it.
profiles="$here/build/profile"
compiler="$(clang -dumpversion | cut -d. -f1)"
BuildForPlaying()
{
	local profile=""
	if [ -d "$profiles" ]
	then
		profile="$(find "$profiles" -maxdepth 1 -name "clang$compiler-*.profdata" | head -n 1)"
	fi
	if [ -n "$profile" ]
	then
		Say "Building with your profile ($jobs at once). This can take a while."
	else
		Say "Building ($jobs at once). This can take a while."
	fi
	Build port -DMNC_PROFILE_MAKE=OFF -DMNC_PROFILE_USE="$profile"
}
# The window with the settings. It is small, and has nothing of the game in it.
BuildLauncher()
{
	{ CXX=clang++ cmake -G Ninja -S "$here/launcher" -B "$here/build/launcher" && nice -n 10 ninja -C "$here/build/launcher" -j "$jobs" "$name-launcher"; } \
		> "$here/build/launcher.log" 2>&1 || { tail -n 30 "$here/build/launcher.log" >&2; Fail "The launcher could not be built. The whole log is $here/build/launcher.log"; }
}
Say "Building the launcher"
BuildLauncher
if [ "$make_profile" = 1 ]
then
	Say "Building the version that takes notes ($jobs at once). This can take a while."
	Build port_profile -DMNC_PROFILE_MAKE=ON
else
	BuildForPlaying
fi

# --- 6. Install -------------------------------------------------------------------------------------------------------------
Say "Installing to $data"
InstallProgram()
{
	strip --strip-debug -o "$data/bin/$name.new" "$here/build/port/$name"
	mv "$data/bin/$name.new" "$data/bin/$name"
}
mkdir -p "$data/bin" "$data/dev_flash/sys/external" "$data/saves"
[ "$make_profile" = 1 ] || InstallProgram
install -m 755 "$here/packaging/start.sh" "$data/start.sh"
install -m 755 "$here/build/launcher/$name-launcher" "$data/bin/$name-launcher"
cp "$here/packaging/launch.cfg" "$data/launch.cfg"
[ "$eboot" -ef "$data/EBOOT.elf" ] || cp "$eboot" "$data/EBOOT.elf"
for file in flashMP3.pic flashATRAC.pic
do
	if [ -f "$firmware/sys/external/$file" ] && ! [ "$firmware" -ef "$data/dev_flash" ]
	then
		cp "$firmware/sys/external/$file" "$data/dev_flash/sys/external/"
	fi
done
# The game's own files: a link to the user's folder, or a copy.
if ! [ "$game" -ef "$data/game" ] || { [ "$copy_game" = 1 ] && [ -L "$data/game" ]; }
then
	if [ -e "$data/game" ] && [ ! -L "$data/game" ]
	then
		echo "  $data/game is a folder already and stays as it is"
	elif [ "$copy_game" = 1 ]
	then
		[ "$(FreeGb "$data")" -ge 8 ] || Fail "Copying the game needs 8 GB in $data, and there are only $(FreeGb "$data") GB free."
		echo "  copying the game (5.3 GB)"
		rm -rf "$data/game.new"
		mkdir "$data/game.new"
		cp -r "$game/PS3_GAME" "$data/game.new/"
		[ ! -f "$game/PS3_DISC.SFB" ] || cp "$game/PS3_DISC.SFB" "$data/game.new/"
		rm -f "$data/game"
		mv "$data/game.new" "$data/game"
	else
		ln -sfn "$game" "$data/game"
		echo "  linked to $game. Don't move or delete that folder, or use --copy."
	fi
fi
if [ "$menu" = 1 ]
then
	applications="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
	icons="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/scalable/apps"
	mkdir -p "$applications" "$icons" "$HOME/.local/bin"
	cp "$here/packaging/$name.svg" "$icons/"
	sed "s|^Exec=$name|Exec=\"$data/start.sh\"|" "$here/packaging/$name.desktop" > "$applications/$name.desktop"
	ln -sfn "$data/start.sh" "$HOME/.local/bin/$name"
fi

# --- 7. The profile ----------------------------------------------------------------------------------------------------------
if [ "$make_profile" = 1 ]
then
	Say "Your turn: play a bit"
	cat << TEXT
  The game starts now, in a slower version that writes down which of its code runs how often. Please
    1. drive a whole race, and
    2. cruise through the city for two or three minutes,
  then quit with EXIT GAME in the pause menu, or with Shift+Esc. What you don't play now won't get faster, races most of all.
TEXT
	rm -rf "$profiles/raw"
	mkdir -p "$profiles/raw"
	MNC_PROGRAM="$here/build/port_profile/$name" LLVM_PROFILE_FILE="$profiles/raw/game%c.profraw" "$data/start.sh" --data "$data" ||
		echo "  The game ended with an error. What it wrote down until then is still good."
	llvm-profdata merge -o "$profiles/new.profdata" "$profiles"/raw/*.profraw > "$here/build/profile.log" 2>&1 ||
		{ cat "$here/build/profile.log" >&2; Fail "The game left no usable profile. Your installed version is as it was."; }
	# The name changes with the contents, so that everything is built again.
	find "$profiles" -maxdepth 1 -name 'clang*.profdata' -delete
	mv "$profiles/new.profdata" "$profiles/clang$compiler-$(sha256sum < "$profiles/new.profdata" | cut -c1-12).profdata"
	rm -rf "$profiles/raw"
	BuildForPlaying
	InstallProgram
fi

if [ "$appimage" = 1 ]
then
	Say "Packing the AppImage"
	"$here/packaging/make_appimage.sh" "$data" "$here/build/Midnight_Club_LA-x86_64.AppImage" "$here/downloads"
fi

Say "Done"
echo "Start it from your applications menu, or with $data/start.sh"
echo "The first start copies 1.9 GB inside the game's folder, as the console did, so give it a moment."
if [ "$appimage" = 1 ]
then
	cat <<TEXT

For another machine, copy these into one folder there:
  $here/build/Midnight_Club_LA-x86_64.AppImage
  $data/game  (the real folder, not the link)
  $data/EBOOT.elf
  $data/dev_flash
The AppImage has the translated game in it. Please keep it to your own machines.
TEXT
fi

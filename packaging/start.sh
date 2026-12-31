#!/bin/bash
# Starts the game. install.sh puts this file next to the program, and the AppImage has it as its AppRun.
#
#   start.sh [--launcher] [--data <folder>] [--log] [NAME=value ...]
#
#   --launcher        look through the settings in a window first
#   --data <folder>   where the game, your saves and the logs are
#   --log             show the log in the terminal while you play, as well as in the file
#   NAME=value        an option for this start only, for example MNC_TRAFFIC=200
#
# Options for every start go into launch.cfg, which this script makes on the first start:
#   ~/.config/mnc-la-ps3recomp/launch.cfg
# An option from the command line or the environment wins over the file. docs/OPTIONS.md explains them all.

name=mnc-la-ps3recomp
here="$(dirname "$(readlink -f "$0")")"
config="${XDG_CONFIG_HOME:-$HOME/.config}/$name"

# Says what is wrong, also when nobody sees a terminal.
Fail()
{
	printf '%s: %s\n' "$name" "$*" >&2
	if [ ! -t 2 ]
	then
		if command -v kdialog > /dev/null
		then
			kdialog --title "$name" --error "$*"
		elif command -v zenity > /dev/null
		then
			zenity --title="$name" --error --no-markup --text="$*"
		elif command -v notify-send > /dev/null
		then
			notify-send "$name" "$*"
		fi
	fi
	exit 1
}

# Takes an option over, if it is one of ours and nobody has set it before.
option_names='^(MNC|PS3|PS3RECOMP|PAD|SDL|SPU|SPURS|VK|RSX)_[A-Z0-9_]+$'
SetOption()
{
	[[ "$1" =~ $option_names ]] || { printf '%s: not an option: %s\n' "$name" "$1" >&2; return; }
	[ -n "${!1+set}" ] || export "$1=$2"
}

# --- the command line ---
data="${MNC_DATA:-}"
show_log=0
launcher=0
while [ $# -gt 0 ]
do
	case "$1" in
		--data)
			[ $# -ge 2 ] || Fail "--data needs a folder"
			data="$2"
			shift ;;
		--log) show_log=1 ;;
		--launcher) launcher=1 ;;
		-h | --help) sed -n '2,/^$/s/^# \{0,1\}//p' "$here/start.sh" 2> /dev/null || sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit 0 ;;
		*=*)
			[[ "${1%%=*}" =~ $option_names ]] || Fail "not an option: ${1%%=*}"
			export "${1%%=*}=${1#*=}" ;;
		*) Fail "I don't know '$1'. Try --help." ;;
	esac
	shift
done

# --- launch.cfg ---
mkdir -p "$config"
[ -e "$config/launch.cfg" ] || cp "$here/launch.cfg" "$config/launch.cfg"
data_is_fixed=()
[ -z "$data" ] || data_is_fixed=(--data-fixed)
while IFS= read -r line || [ -n "$line" ]
do
	line="${line%$'\r'}"
	[[ "$line" =~ ^[[:space:]]*(#|$) ]] && continue
	[[ "$line" == *=* ]] || { printf '%s: launch.cfg: no = in: %s\n' "$name" "$line" >&2; continue; }
	option="${line%%=*}"
	value="${line#*=}"
	option="${option//[[:space:]]/}"
	if [ "$option" = DATA ]
	then
		data="${data:-${value/#\~/$HOME}}"
	elif [ "$launcher" = 0 ]	# what the launcher changes would not count if it was in the environment already
	then
		SetOption "$option" "$value"
	fi
done < "$config/launch.cfg"

# --- the game's folder ---
# Without --data, MNC_DATA or DATA: the folder of this script or of the AppImage if the game is there, else the usual place.
if [ -z "$data" ]
then
	data="${XDG_DATA_HOME:-$HOME/.local/share}/$name"
	beside="$here"
	[ -z "${APPIMAGE:-}" ] || beside="$(dirname "$APPIMAGE")"
	[ ! -e "$beside/game/PS3_GAME" ] || data="$beside"
fi
data="$(realpath -m "$data")"

# --- the packed libraries ---
# Sets $program up to run with what the AppImage has in it. The C library and the C++ library are used only where they are newer
# than this system's: the graphics driver is the system's own, and needs at least the ones it was built for.
# Newer: true when version $1 is newer than version $2.
Newer() { [ "$1" != "$2" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -n 1)" = "$1" ]; }
UsePackedLibraries()
{
	[ -d "$here/lib" ] || return 0
	local libraries="$here/lib" system_cxx system_glibc
	# Some systems keep ldconfig out of a normal user's path.
	system_cxx="$(PATH="$PATH:/usr/sbin:/sbin" ldconfig -p 2> /dev/null | awk '/libstdc\+\+\.so\.6 .*x86-64/ {print $NF; exit}')"
	system_cxx="$(readlink -f "${system_cxx:-/usr/lib/libstdc++.so.6}")"
	if Newer "$(cat "$here/cxx/VERSION")" "${system_cxx##*.so.}"
	then
		libraries="$here/cxx:$libraries"
	fi
	system_glibc="$(getconf GNU_LIBC_VERSION 2> /dev/null)"
	if Newer "$(cat "$here/glibc/VERSION")" "${system_glibc##* }"
	then
		program=("$here/glibc/ld-linux-x86-64.so.2" --library-path "$here/glibc:$libraries" "${program[@]}")
	else
		export LD_LIBRARY_PATH="$libraries${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
	fi
}

# --- the launcher ---
if [ "$launcher" = 1 ]
then
	[ -x "$here/bin/$name-launcher" ] || Fail "The launcher is missing. Run install.sh again."
	program=("$here/bin/$name-launcher")
	library_path="${LD_LIBRARY_PATH:-}"	# for what the launcher starts
	UsePackedLibraries
	# Its Play button starts this script again, without --launcher.
	exec "${program[@]}" --start "$here/start.sh" --config "$config" --original "$here/launch.cfg" --data "$data" \
		--library-path "$library_path" "${data_is_fixed[@]}"
fi

# --- is all there? ---
[ -d "$data/game/PS3_GAME/USRDIR" ] || Fail "The game's files are missing. The folder PS3_GAME of your own copy belongs into $data/game"
[ -f "$data/EBOOT.elf" ] || Fail "$data/EBOOT.elf is missing. That is the game's decrypted EBOOT.BIN, see the README."
[ -f "$data/dev_flash/sys/external/flashMP3.pic" ] || Fail "$data/dev_flash/sys/external/flashMP3.pic is missing. It comes with the PS3's firmware, see the README."
grep -qw avx2 /proc/cpuinfo || Fail "This CPU has no AVX2. The port needs it."

mkdir -p "$data/saves" "$data/hdd0" "$data/hdd1" "$data/logs" || Fail "I can't write to $data"
export PS3_VFS_ROOT="$data/game" PS3_DEV_FLASH="$data/dev_flash"
export PS3_HDD0_ROOT="$data/hdd0" PS3_HDD1_ROOT="$data/hdd1" PS3_GAMEDATA_ROOT="$data/saves"
SetOption PS3RECOMP_VK_FPS 1

# If the game hangs: echo dump > logs/threads.txt writes down what every thread is doing, into logs/threads.txt.out.
: > "$data/logs/threads.txt"
SetOption MNC_THREAD_DUMP "$data/logs/threads.txt"

# The last ten logs are kept.
log="$data/logs/$(date +%Y%m%d-%H%M%S).log"
find "$data/logs" -maxdepth 1 -name '2*.log' -printf '%f\n' | sort -r | tail -n +10 | while read -r old
do
	rm -f -- "$data/logs/$old"
done
cd "$data" || exit 1

# --- the program ---
# MNC_PROGRAM: another build of the program, which install.sh --profile starts this way.
program=("${MNC_PROGRAM:-$here/bin/$name}")
UsePackedLibraries

echo "log: $log"
if [ "$show_log" = 1 ]
then
	"${program[@]}" "$data/EBOOT.elf" 2>&1 | tee "$log"
	exit "${PIPESTATUS[0]}"
fi
exec "${program[@]}" "$data/EBOOT.elf" > "$log" 2>&1

#!/bin/bash
# Packs the built game into one file that runs on other Linux systems, a Steam Deck for example. install.sh --appimage
# calls it.
#
#   make_appimage.sh <folder with bin/ and start.sh> <output.AppImage> <folder for downloads>
#
# The AppImage has the translated game inside. It is for your own machines: giving it to somebody else would be the same
# as giving them the game. The rest of the game's files are not in it, they stay in a folder of their own.
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: $0 <program folder> <output.AppImage> <downloads>" >&2; exit 2; }
name=mnc-la-ps3recomp
here="$(cd "$(dirname "$0")" && pwd)"
source="$(realpath "$1")"
output="$(realpath -m "$2")"
mkdir -p "$3"
downloads="$(realpath "$3")"

# Downloads a file unless it is there already, and checks it.
Fetch()
{
	local url="$1" sum="$2" file="$downloads/$3"
	if ! echo "$sum  $file" | sha256sum --check --status 2> /dev/null
	then
		curl -fsSL --retry 3 -o "$file.part" "$url"
		echo "$sum  $file.part" | sha256sum --check --status || { echo "$url is not the file it should be" >&2; exit 1; }
		mv "$file.part" "$file"
	fi
	chmod +x "$file"
}

# The two parts of the AppImage project that make such a file, in fixed versions.
Fetch https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage \
	ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0 appimagetool-1.9.1
Fetch https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64 \
	2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d runtime-20251108

work="$(mktemp -d -p "$(dirname "$output")" .appimage.XXXXXX)"
trap 'rm -rf "$work"' EXIT
app="$work/AppDir"
mkdir -p "$app/bin" "$app/lib" "$app/glibc" "$app/cxx"
cp "$source/bin/$name" "$source/bin/$name-launcher" "$app/bin/"
install -m 755 "$here/start.sh" "$app/AppRun"
cp "$here/start.sh" "$here/launch.cfg" "$here/$name.desktop" "$here/$name.svg" "$app/"

# --- the libraries ---
# Everything the two programs are linked with. The graphics driver and what belongs to the desktop are loaded later, from the
# system the game runs on.
ldd "$app/bin/$name" "$app/bin/$name-launcher" | awk '$2 == "=>" && $3 ~ /^\// {print $3}' | sort -u > "$work/libraries"
library_folder="$(dirname "$(awk '/\/libc\.so\.6$/' "$work/libraries")")"
while read -r library
do
	case "$(basename "$library")" in
		libc.so.6 | libm.so.6 | libmvec.so.1 | libpthread.so.0 | libdl.so.2 | librt.so.1 | libresolv.so.2) ;; # below
		libstdc++.so.6 | libgcc_s.so.1) cp -L "$library" "$app/cxx/" ;;
		*) cp -L "$library" "$app/lib/" ;;
	esac
done < "$work/libraries"
cxx_file="$(readlink -f "$(awk '/\/libstdc\+\+\.so\.6$/' "$work/libraries")")"
echo "${cxx_file##*.so.}" > "$app/cxx/VERSION"

# SDL2 is a thin layer on top of SDL3 on newer systems, and loads it while it runs.
if grep -qa 'libSDL3\.so\.0' "$app"/lib/libSDL2-2.0.so.0
then
	# Some systems keep ldconfig out of a normal user's path. awk reads to the end, or ldconfig would fail halfway.
	sdl3="$(PATH="$PATH:/usr/sbin:/sbin" ldconfig -p | awk '/libSDL3\.so\.0 .*x86-64/ && !found {print $NF; found = 1}')"
	[ -n "$sdl3" ] || { echo "SDL2 here needs SDL3, and I can't find that one" >&2; exit 1; }
	cp -L "$sdl3" "$app/lib/"
fi

# The C library with its own loader. Its parts have to be of the same version, so all of them are taken.
for part in ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libmvec.so.1 libpthread.so.0 libdl.so.2 librt.so.1 libresolv.so.2 \
	libutil.so.1 libanl.so.1 libnss_dns.so.2 libnss_files.so.2
do
	for folder in "$library_folder" /lib64 /usr/lib64
	do
		if [ -e "$folder/$part" ]
		then
			cp -L "$folder/$part" "$app/glibc/"
			break
		fi
	done
done
glibc_version="$(getconf GNU_LIBC_VERSION)"
echo "${glibc_version##* }" > "$app/glibc/VERSION"

# The licenses of what is packed
mkdir -p "$app/licenses"
cp "$here/../LICENSE" "$app/licenses/LICENSE"
cp "$here/../THIRD_PARTY.md" "$app/licenses/"
cp "$here/../launcher/third_party/imgui/LICENSE.txt" "$app/licenses/imgui.txt"
cp "$here/../launcher/third_party/karla/OFL.txt" "$app/licenses/karla.txt"

missing="$(for program in "$name" "$name-launcher"
do
	"$app/glibc/ld-linux-x86-64.so.2" --library-path "$app/glibc:$app/cxx:$app/lib" --list "$app/bin/$program" | grep -v -e linux-vdso -e "$app/" || true
done)"
[ -z "$missing" ] || { echo "not in the package: $missing" >&2; exit 1; }

# --- one file ---
# appimagetool is an AppImage itself. Unpacked, it also works where FUSE is missing.
(cd "$work" && "$downloads/appimagetool-1.9.1" --appimage-extract > /dev/null)
ARCH=x86_64 "$work/squashfs-root/AppRun" --no-appstream --comp zstd --runtime-file "$downloads/runtime-20251108" "$app" "$work/$name.AppImage" \
	> "$work/log" 2>&1 || { cat "$work/log" >&2; exit 1; }
mv "$work/$name.AppImage" "$output"
echo "$output ($(du -h "$output" | cut -f1))"

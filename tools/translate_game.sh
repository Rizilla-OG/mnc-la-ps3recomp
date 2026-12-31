#!/bin/bash
# mnc: makes everything the port is built from out of the user's own copy of the game: the PowerPC code of the EBOOT
# and the SPU programs, translated to C and C++. The result stays on that computer. It holds the game's code in another
# form, so it must never be given away.
#
# usage: translate_game.sh <EBOOT.elf> <dev_flash> <output folder>
#   EBOOT.elf      EBOOT.BIN of the Complete Edition, decrypted
#   dev_flash      the console's firmware, unpacked; only sys/external/flashMP3.pic is needed here
#   output folder  gets ppu/ (RECOMP_DIR), spu_jobs/lifted (MNC_SPU_JOBS_DIR), spu_sound/ (MNC_SPU_DSP_DIR) and
#                  spu_tasks/lifted (MNC_SPU_TASKS_DIR), for the build's CMake variables of these names
#
# PYTHON     python3, 3.10 or newer (default: python3)
# PS3RECOMP  folder of the toolkit (default: ps3recomp next to tools/)
# JOBS       how many processes at once (default: all threads)
set -euo pipefail

[ $# -eq 3 ] || { echo "usage: $0 <EBOOT.elf> <dev_flash> <output folder>" >&2; exit 2; }
here="$(cd "$(dirname "$0")" && pwd)"
eboot="$(realpath "$1")"
mp3_module="$(realpath "$2")/sys/external/flashMP3.pic"
mkdir -p "$3"
out="$(realpath "$3")"
lifter="$(realpath "${PS3RECOMP:-$here/../ps3recomp}")/tools"
python="${PYTHON:-python3}"
jobs="${JOBS:-$(nproc)}"
work="$out/work"
mkdir -p "$work" "$out/spu_jobs/images" "$out/spu_jobs/lifted" "$out/spu_sound/lifted" "$out/spu_tasks/lifted"

Say() { printf '\n== %s\n' "$*"; }

# The lifter writes include paths that only fit its own folder. The build has the folder in its search path.
UseBareIncludes() { sed -i 's|"\.\./\.\./runtime/spu/|"|' "$1"/spu_recomp.c "$1"/spu_recomp.h; }

# --- 1. The PowerPC code ---
Say "PowerPC code (a few minutes)"
code_end=0x9c4eec # what lies above is data
"$python" "$lifter/ppu_loader.py" "$eboot" --output "$work/loader"
# --hle-stubs: the short functions at the end of the code that call the console's libraries. Without the list they come out
# as one long function, over and over.
"$python" "$lifter/ppu_lifter.py" "$eboot" --output "$work/ppu" --functions "$work/loader/EBOOT.functions.json" \
	--hle-stubs "$work/loader/EBOOT.imports.json" --code-end "$code_end" --chunk-lines 150000 --jobs "$jobs"
"$python" "$lifter/gen_hle_nids.py" --all --out "$work/ppu/ppu_hle_nids.cpp"
Say "PowerPC code: registers into local variables"
mkdir -p "$out/ppu"
sh "$here/ppu_registers/convert.sh" "$work/ppu" "$out/ppu" "$work"

# --- 2. The SPU programs, cut out and made into ELF files ---
Say "SPU programs"
"${CXX:-c++}" -std=c++20 -O2 -o "$work/cut_spu_programs" "$here/spu_programs/cut_spu_programs.cpp"
"$work/cut_spu_programs" "$eboot" "$mp3_module" "$work/spu" > "$work/spu_programs.txt"
while read -r kind name base entry
do
	case "$kind" in
		job) image="$out/spu_jobs/images/$name.elf" ;;
		sound) image="$work/spu/$name.elf" ;;
		*) continue ;;
	esac
	"$python" "$lifter/wrap_spu_elf.py" "$work/spu/$name.bin" --base "$base" --entry "$entry" --out "$image"
done < "$work/spu_programs.txt"

# --- 3. The SPURS jobs ---
# --gpr-locals keeps the SPU's registers in local variables. --native-entry and --native-exit call the port's own code
# from the translated programs; what each does is told in the port/*.cmake file that adds it.
Lift()
{
	local image="$1" name="$2" folder="$3"
	shift 3
	"$python" "$lifter/spu_lifter.py" --auto-functions "$image" --symbol-prefix "${name}_" --gpr-locals "$@" -o "$folder/$name"
	UseBareIncludes "$folder/$name"
}

for image in "$out"/spu_jobs/images/*.elf
do
	name="$(basename "$image" .elf)"
	case "$name" in
		mcjob_7d4d | mcjob_5452 | mcjob_91db | mcjob_f8ed) ;; # below, with calls into the port's own code
		*) Lift "$image" "$name" "$out/spu_jobs/lifted" ;;
	esac
done
Lift "$out/spu_jobs/images/mcjob_7d4d.elf" mcjob_7d4d "$out/spu_jobs/lifted" --dec-delay-loops \
	--native-entry 0x8280=mnc_geometry_submit_entry,0x4BF8=mnc_load_material_entry,0x5EB8=mnc_load_effect_entry,0xA680=mnc_render_command_entry \
	--native-exit 0x8280-0x92DC=mnc_geometry_submit_exit,0x4BF8-0x4C64=mnc_load_material_exit,0x5EB8-0x5EFC=mnc_load_effect_exit \
	--native-loop "0x7C78=mnc_ring_wait:3+4>3,0x6C28=mnc_ring_wait:3+4>3"
Lift "$out/spu_jobs/images/mcjob_5452.elf" mcjob_5452 "$out/spu_jobs/lifted" \
	--native-entry 0x16B0=mnc_object_views_entry --native-exit 0x16B0-0x2050=mnc_object_views_exit
Lift "$out/spu_jobs/images/mcjob_91db.elf" mcjob_91db "$out/spu_jobs/lifted" \
	--native-entry 0x83E0=mnc_edge_cull_entry --native-exit 0x83E0-0x92F4=mnc_edge_cull_exit
Lift "$out/spu_jobs/images/mcjob_f8ed.elf" mcjob_f8ed "$out/spu_jobs/lifted" \
	--native-entry 0x7F20=mnc_driver_planner_begin,0x8078=mnc_driver_planner_step,0x1280=mnc_driver_speeds_backward,0x1680=mnc_driver_speeds_forward,0x2BF8-0x31B0=mnc_driver_pass_obstacles,0x3D20=mnc_driver_road_curves,0x46D0=mnc_driver_road_measure
# The table that tells the runtime which of them belongs to which program
"$python" "$lifter/build_spu_workloads.py" --images "$out/spu_jobs/images" --lifted "$out/spu_jobs/lifted" --skip-lift \
	--out "$out/spu_jobs/lifted/spu_workloads.c" --register-fn mnc_spu_jobs_register --constructor --title mnc

# --- 4. The physics task and the unzip task ---
# These two are ELF files that name their code and their data, so the list of functions comes from the same tool that the
# build uses for the ELF files in the EBOOT. It leaves its input for the lifter, code.bin and functions.json, in a folder.
ListFunctions()
{
	"$python" "$lifter/build_spu_workloads.py" --input "$work/spu/$1.bin" --lifted "$work/$1" --out "$work/$1/spu_workloads.c"
	task_code="$(echo "$work/$1"/spu_*/code.bin)"
	task_functions="${task_code%code.bin}functions.json"
}

ListFunctions mctask_5061
"$python" "$lifter/spu_lifter.py" "$task_code" --base 0x3000 --functions "$task_functions" \
	--symbol-prefix mctask_5061_ --gpr-locals --replace 0x7A88=0x14FF1CD3:0x04001D53 \
	--native-entry 0x19D0C=mnc_collision_mesh_entry,0x1A198=mnc_collision_mesh_kept -o "$out/spu_tasks/lifted/mctask_5061"
UseBareIncludes "$out/spu_tasks/lifted/mctask_5061"

# The unzip task, for port/mnc_inflate.cpp
ListFunctions mctask_0ef3
"$python" "$lifter/spu_lifter.py" "$task_code" --base 0x3000 --functions "$task_functions" \
	--symbol-prefix mctask_0ef3_ --gpr-locals --native-entry 0x5A40=mnc_inflate_entry -o "$out/spu_tasks/lifted/mctask_0ef3"
UseBareIncludes "$out/spu_tasks/lifted/mctask_0ef3"

# --- 5. The sound mixer's plugins ---
# They call each other's functions by address, so each is told where the others are entered as well. Three of these places
# are its own (seeds). In the other plugins they are the middle of some function, which must not be cut in two there.
plugin_entries=0x36030,0x36038,0x36080,0x36088,0x36128,0x36130,0x36240,0x367B0,0x36928,0x36D90,0x36DE8,0x37070,0x37538,0x37B28
for name in msdsp_4298f802 msdsp_42c61c02 msdsp_42fc7c02 msdsp_43a8fe02
do
	# Their loops over the samples have native versions (port/mnc_sound_effects.cpp). The numbers are registers.
	case "$name" in
		msdsp_42fc7c02)
			seeds=0x36DE8,0x36D90,0x37070
			loops=0x372B8-0x370E0=mnc_sound_filter_ramp:3+4+81+82+83+84
			loops="$loops,0x37628-0x370E0=mnc_sound_volume:6+81+82+83+84,0x37698-0x370E0=mnc_sound_volume:6+81+82+83+84" ;;
		msdsp_42c61c02)
			seeds=0x36130,0x36128,0x37B28
			loops=0x38308-0x382C8=mnc_sound_shaper:12+13+14+15+29+83+84+85+86+87+89 ;;
		msdsp_4298f802)
			seeds=0x36088,0x36080,0x37538
			loops="0x37870-0x378E0=mnc_sound_filter_steep:11+13+14+15+16+17+18+19+20+21+80+81+82>14+15+18+21"
			loops="$loops,0x37980-0x378E0=mnc_sound_filter_soft:9+13+14+15+16+17+19+20+80+81+82>14+15"
			loops="$loops,0x37768-0x375E8=mnc_sound_copy:6+80+81" ;;
		msdsp_43a8fe02)
			seeds=0x36038,0x36030,0x36240
			loops="0x365B8=mnc_sound_reverb_combs:1+30+32+38+80+81+85+86+87+88+89>30"
			loops="$loops,0x368D0=mnc_sound_reverb_spread:15+16+20+80+81+88+91+92>15" ;;
	esac
	Lift "$work/spu/$name.elf" "$name" "$out/spu_sound/lifted" --merge-chunks --merge-entries --extra-funcs "$plugin_entries" \
		--group-seeds "$seeds" \
		--native-loop "$loops"
done
Lift "$work/spu/mscode_43831202.elf" mscode_43831202 "$out/spu_sound/lifted" --merge-chunks --merge-entries \
	--extra-funcs 0x20C20 --code-end 0x22BB0 --native-entry 0x221A0=mnc_mp3_transform,0x21C00=mnc_mp3_dct,0x1C140=mnc_mp3_window,0x1AE30=mnc_mp3_smooth \
	--native-loop "0x1BF50-0x1BFD0=mnc_mp3_empty_bands:9+80+81+82,0x20D14-0x20D28=mnc_mp3_clear_work:3+4+5+85,0x1D0BC-0x1D0D8=mnc_mp3_clear_lines:4+15+17,0x1D2B8=mnc_mp3_pairs:15+19+20+22+23+24+25+26+27+32+33+34+36+62+63+66+68+71+72+77>15+20+22+23+24+25+26+27+32+33+36+62+63,0x1C9F0=mnc_mp3_long_pairs:16+19+20+21+23+24+25+26+27+32+33+34+36+55+62+63+66+68+70+73+75>16+20+21+23+24+25+26+27+32+33+36+62+63"

# The mixer loads each of them to the same place while it runs, so the runtime tells them apart by their first 16 bytes.
# The MP3 decoder's length here is that of its code: loads into the data behind it must not count as another plugin.
register="$out/spu_sound/msdsp_register.c"
{
	echo '/* Made by tools/translate_game.sh. Tells the runtime which translated sound plugin belongs to which program. */'
	echo '#include <stdint.h>'
	echo 'extern void spu_begin_image(int image_id);'
	echo 'extern void spu_overlay_register_sig_span(const uint8_t sig[16], uint32_t load_lsa, uint32_t span, int image_id);'
	image=70
	calls=""
	while read -r kind name base entry
	do
		[ "$kind" = sound ] || continue
		span=0x3000
		[ "$name" = mscode_43831202 ] && span=0x93B0
		head_bytes="$(od -An -v -tx1 -N16 "$work/spu/$name.bin" | sed 's/ /,0x/g; s/^,//' | tr -d '\n')"
		echo "extern void ${name}_spu_recomp_register(void);"
		echo "static const uint8_t head_$name[16] = {$head_bytes};"
		calls+="	spu_begin_image($image); ${name}_spu_recomp_register();"$'\n'
		calls+="	spu_overlay_register_sig_span(head_$name, ${base}u, ${span}u, $image);"$'\n'
		image=$((image + 1))
	done < "$work/spu_programs.txt"
	echo '__attribute__((constructor)) static void'
	echo 'register_sound_plugins(void)'
	printf '{\n%s	spu_begin_image(0);\n}\n' "$calls"
} > "$register"

Say "Done: $out"

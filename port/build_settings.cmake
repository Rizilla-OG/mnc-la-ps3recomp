# The settings this port is built with, for cmake -C. install.sh uses this file; the wiki's page on building explains them.
#
#   cmake -DMNC_TRANSLATED=<folder> -DPORT_SPU_INPUTS=<EBOOT.elf> -C port/build_settings.cmake -G Ninja \
#         -S ps3recomp/templates/project -B build/port
#
# MNC_TRANSLATED is the output folder of tools/translate_game.sh. The -D options have to come before -C.
# FORCE: a build folder that is there already takes over what has changed in this file.

get_filename_component(MNC_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT DEFINED MNC_TRANSLATED)
	set(MNC_TRANSLATED "${MNC_ROOT}/build/translated")
endif()

# ---- the compiler ----
# Clang with lld and thin link time optimisation. The translated code needs guaranteed tail calls, which GCC lacks in C++.
# AVX2 and FMA are part of x86-64-v3. No contraction: the compiler must not join a multiply and an add that the console
# rounds one after the other.
set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "")
set(CMAKE_C_COMPILER clang CACHE STRING "")
set(CMAKE_CXX_COMPILER clang++ CACHE STRING "")
set(CMAKE_AR llvm-ar CACHE FILEPATH "")
set(CMAKE_RANLIB llvm-ranlib CACHE FILEPATH "")
set(MNC_CODE_FLAGS "-march=x86-64-v3 -ffp-contract=off -fdirect-access-external-data")
# A profile tells the compiler which code runs often. "install.sh --profile" makes one, in two steps:
#   MNC_PROFILE_MAKE=ON      a slower program that counts while you play (LLVM_PROFILE_FILE says where, with %c in the name)
#   MNC_PROFILE_USE=<file>   the program for playing, built with those counts
# The counts are kept in the file at all times, so the program may end in any way. That works only without the profile of
# values (call targets, sizes), which is written at a normal end and is missed by llvm-profdata otherwise.
set(MNC_LTO_FLAGS "-flto=thin")
set(MNC_PROFILE_LINK_FLAGS "")
if(MNC_PROFILE_MAKE)
	set(MNC_LTO_FLAGS "")
	set(MNC_PROFILE_LINK_FLAGS " -fprofile-generate -fprofile-continuous")
	string(APPEND MNC_CODE_FLAGS "${MNC_PROFILE_LINK_FLAGS} -mllvm -disable-vp=true")
elseif(MNC_PROFILE_USE)
	string(APPEND MNC_CODE_FLAGS " -fprofile-use=${MNC_PROFILE_USE}"
		" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin")
endif()
set(CMAKE_CXX_FLAGS "${MNC_CODE_FLAGS}" CACHE STRING "" FORCE)
set(CMAKE_C_FLAGS "${MNC_CODE_FLAGS} ${MNC_LTO_FLAGS}" CACHE STRING "" FORCE)
# MNC_LINK_JOBS: how many threads the link may use, each of which needs memory. Without it: one for each core.
set(MNC_LINK_FLAGS "-fuse-ld=lld ${MNC_LTO_FLAGS} -march=x86-64-v3${MNC_PROFILE_LINK_FLAGS}")
if(DEFINED MNC_LINK_JOBS)
	string(APPEND MNC_LINK_FLAGS " -Wl,--thinlto-jobs=${MNC_LINK_JOBS}")
endif()
set(CMAKE_EXE_LINKER_FLAGS "${MNC_LINK_FLAGS}" CACHE STRING "" FORCE)
# Line tables only: a crash can still be read, and the build needs far less disk space than with full debug info.
set(CMAKE_C_FLAGS_RELWITHDEBINFO "-O2 -g1 -DNDEBUG" CACHE STRING "" FORCE)
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g1 -DNDEBUG" CACHE STRING "" FORCE)

# ---- the runtime ----
set(PS3RECOMP_RSX_VULKAN ON CACHE BOOL "" FORCE)
set(PS3RECOMP_FSR3 ON CACHE BOOL "" FORCE)
# The game plays neither ATRAC sound nor video through the console's libraries, so no decoders for those.
set(PS3RECOMP_ATRAC_LGPL OFF CACHE BOOL "" FORCE)
set(PS3RECOMP_FFMPEG_RUNTIME OFF CACHE BOOL "" FORCE)

# ---- the translated game ----
set(RECOMP_DIR "${MNC_TRANSLATED}/ppu" CACHE PATH "" FORCE)
set(MNC_SPU_JOBS_DIR "${MNC_TRANSLATED}/spu_jobs/lifted" CACHE PATH "" FORCE)
set(MNC_SPU_DSP_DIR "${MNC_TRANSLATED}/spu_sound" CACHE PATH "" FORCE)
set(MNC_SPU_TASKS_DIR "${MNC_TRANSLATED}/spu_tasks/lifted" CACHE PATH "" FORCE)
set(PORT_ENABLE_SPU ON CACHE BOOL "" FORCE)

# The sound mixer, one of the SPU programs in the EBOOT: its registers in local variables, and our own code for its loops.
set(MNC_MIXER spu_0e193327f9cedb5cf569b211535978c6145d5f0d2d2e845d0f1e116f668d2dcd)
set(PS3RECOMP_SPU_GPR_LOCALS ${MNC_MIXER} CACHE STRING "" FORCE)
set(PS3RECOMP_SPU_NATIVE_ENTRY
	"${MNC_MIXER}=0xCDCC=mnc_mixer_resample_entry,0xE890=mnc_mixer_add_entry,0xECF8=mnc_mixer_add_entry,0xE4A8=mnc_mixer_fade_entry"
	CACHE STRING "" FORCE)

# The SPU rounds towards zero. These let the CPU do that itself where it was checked to give the same results.
set(MNC_SPU_DSP_RZ_INRANGE ON CACHE BOOL "" FORCE)
set(MNC_SPU_RENDER_RZ_FLOAT ON CACHE BOOL "" FORCE)

# ---- our own parts, in the order they are added ----
set(MNC_PARTS
	spu_jobs thread_dump runtime_defaults render_cache edge_rings edge_cull game_clock geometry_submit spu_tasks audio_pacing
	mp3_decoder render_loaders render_commands ppu_registers physics_steps frame_trace driver_planner sound_occlusion task_wait
	menu_repeat graphics_menu collision_mesh shadow_bias world_options hud_rate script_timers race_clock focus_pause upscaling
	traffic_pace traffic_placing collision_tasks probe_split shadow_pace full_repair screen_shape hud_place traffic_limit
	trophy_popup sound_effects inflate sound_mixer driver_line ring_wait object_views tree_pictures online online_account
	voice_chat online_steering distance)
list(TRANSFORM MNC_PARTS PREPEND "${MNC_ROOT}/port/mnc_")
list(TRANSFORM MNC_PARTS APPEND ".cmake")
set(PORT_EXTENSIONS "${MNC_PARTS}" CACHE STRING "" FORCE)

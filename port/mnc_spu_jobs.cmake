# mnc: adds the SPURS job programs we lifted ourselves to the ps3recomp game target.
#
# The project template only lifts SPU programs stored as ELF files inside the EBOOT.
# Midnight Club also streams raw SPURS job binaries (Sony "job_elf-to-bin" images) that
# exist only at run time. We capture them with SPU_DUMP_MISS, wrap and lift them with
# ps3recomp's build_spu_workloads.py, and this file compiles the result into the game.
#
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# MNC_SPU_JOBS_DIR points at the lifted output (generated, never committed).

if(NOT DEFINED MNC_SPU_JOBS_DIR)
	message(FATAL_ERROR "mnc: set MNC_SPU_JOBS_DIR to the lifted SPURS job folder")
endif()

# Each lifted job lives in its own sub folder; spu_workloads.c registers them all by fingerprint.
file(GLOB MNC_SPU_JOB_SOURCES CONFIGURE_DEPENDS "${MNC_SPU_JOBS_DIR}/*/spu_recomp.c")
list(APPEND MNC_SPU_JOB_SOURCES "${MNC_SPU_JOBS_DIR}/spu_workloads.c")
list(LENGTH MNC_SPU_JOB_SOURCES MNC_SPU_JOB_COUNT)
message(STATUS "mnc: ${MNC_SPU_JOB_COUNT} lifted SPURS job source(s) from ${MNC_SPU_JOBS_DIR}")

# mnc: MultiStream DSP plugins (the audio mixer streams them into its SPU thread
# at run time). Optional: MNC_SPU_DSP_DIR holds one lifted folder per plugin plus
# msdsp_register.c, which registers each by its content signature.
if(DEFINED MNC_SPU_DSP_DIR AND EXISTS "${MNC_SPU_DSP_DIR}/msdsp_register.c")
	file(GLOB MNC_SPU_DSP_SOURCES CONFIGURE_DEPENDS "${MNC_SPU_DSP_DIR}/lifted/*/spu_recomp.c")
	list(APPEND MNC_SPU_DSP_SOURCES "${MNC_SPU_DSP_DIR}/msdsp_register.c")
	message(STATUS "mnc: MultiStream DSP plugins from ${MNC_SPU_DSP_DIR}")
endif()

target_sources(${PORT_TARGET} PRIVATE ${MNC_SPU_JOB_SOURCES})

# Same settings the template gives its own lifted SPU sources: the bare include of
# spu_context.h, the musttail dispatch path, and full optimization (small, hot code).
set_source_files_properties(${MNC_SPU_JOB_SOURCES} PROPERTIES
	INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
	COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT
	COMPILE_OPTIONS "-O2")

# mnc: the Edge geometry job (0x91DB) is the gameplay bottleneck and is mostly SPU float math
# (fa, fm, fma). spu_helpers.h has an AVX2 version of those helpers that keeps the SPU's
# rounding rules exactly, lane for lane, and falls back to the exact per-lane path wherever the
# fast result could differ. MNC_SPU_JOBS_AVX2 builds the lifted jobs with it. FMA stays off
# and contraction stays off, so the compiler cannot fuse a separate SPU multiply and add into
# one rounding. Needs an x86-64 CPU with AVX2 (Haswell, Zen and later); turn it off for older
# ones or other targets.
option(MNC_SPU_JOBS_AVX2 "Build the lifted SPURS jobs with the AVX2 SPU float helpers" ON)
if(MNC_SPU_JOBS_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set_property(SOURCE ${MNC_SPU_JOB_SOURCES} APPEND PROPERTY
		COMPILE_OPTIONS "-mavx2;-mno-fma;-ffp-contract=off")
	message(STATUS "mnc: lifted SPURS jobs use the AVX2 SPU float helpers")
endif()

# mnc: the Edge geometry job's float math is vertex transforms, where the SPU's last-bit rounding
# is invisible; MNC_SPU_GEOMETRY_FAST_FLOAT builds just that job with the approximate helpers
# (SPU_FAST_FLOAT in spu_helpers.h, AVX2 only).
# Tried 2026-12-22: it breaks the geometry (cars and trees torn apart), so it stays off. Edge's
# vertex decompression leans on the SPU's exact float behaviour.
option(MNC_SPU_GEOMETRY_FAST_FLOAT "Build the Edge geometry job (0x91DB) with the fast approximate SPU float helpers" OFF)
if(MNC_SPU_GEOMETRY_FAST_FLOAT AND MNC_SPU_JOBS_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(MNC_SPU_GEOMETRY_SOURCE ${MNC_SPU_JOB_SOURCES})
	list(FILTER MNC_SPU_GEOMETRY_SOURCE INCLUDE REGEX "mcjob_91db/spu_recomp\\.c$")
	set_property(SOURCE ${MNC_SPU_GEOMETRY_SOURCE} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_FAST_FLOAT)
	message(STATUS "mnc: geometry job 0x91DB uses the fast approximate SPU float helpers")
endif()

# mnc: MNC_SPU_GEOMETRY_RZ_FLOAT is the exact way to the same speed-up (SPU_RZ_FLOAT in
# spu_helpers.h). The job's thread runs with the x86 rounding mode set to the SPU's rules (round
# toward zero, no denormals), so fa, fs, fm and the fused fma, fms, fnms are each one native
# instruction; the rare lanes where x86 and the SPU still differ (overflow, extended range) are
# redone by the exact helpers. Bit for bit the same results, about twice the float throughput.
# Needs FMA3 next to AVX2 (Haswell, Zen and later): the fused forms round once, like the SPU.
# -mfma applies to this one source; contraction stays off, so the compiler still cannot fuse a
# separate SPU multiply and add. Run with SPU_FLOAT_RZ=0 to compare against the exact path.
option(MNC_SPU_GEOMETRY_RZ_FLOAT "Build the Edge geometry job (0x91DB) with the native round-toward-zero SPU float helpers" ON)
if(MNC_SPU_GEOMETRY_RZ_FLOAT AND NOT MNC_SPU_GEOMETRY_FAST_FLOAT AND MNC_SPU_JOBS_AVX2
		AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(MNC_SPU_GEOMETRY_RZ_SOURCE ${MNC_SPU_JOB_SOURCES})
	list(FILTER MNC_SPU_GEOMETRY_RZ_SOURCE INCLUDE REGEX "mcjob_91db/spu_recomp\\.c$")
	set_property(SOURCE ${MNC_SPU_GEOMETRY_RZ_SOURCE} APPEND PROPERTY
		COMPILE_OPTIONS "-mfma")
	set_property(SOURCE ${MNC_SPU_GEOMETRY_RZ_SOURCE} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
	message(STATUS "mnc: geometry job 0x91DB uses the native round-toward-zero SPU float helpers")
endif()

# mnc: MNC_SPU_RENDER_RZ_FLOAT gives the render job (0x7D4D) the same native helpers. That job
# builds the frame's draw commands on one thread of its own and is at a full core in a heavy
# scene; its float math (matrices, bounds, level of detail) went through the exact AVX2 helpers,
# which widen every operand to double and narrow the result.
option(MNC_SPU_RENDER_RZ_FLOAT "Build the render job (0x7D4D) with the native round-toward-zero SPU float helpers" OFF)
if(MNC_SPU_RENDER_RZ_FLOAT AND MNC_SPU_JOBS_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(MNC_SPU_RENDER_RZ_SOURCE ${MNC_SPU_JOB_SOURCES})
	list(FILTER MNC_SPU_RENDER_RZ_SOURCE INCLUDE REGEX "mcjob_7d4d/spu_recomp\\.c$")
	set_property(SOURCE ${MNC_SPU_RENDER_RZ_SOURCE} APPEND PROPERTY
		COMPILE_OPTIONS "-mfma")
	set_property(SOURCE ${MNC_SPU_RENDER_RZ_SOURCE} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
	message(STATUS "mnc: render job 0x7D4D uses the native round-toward-zero SPU float helpers")
endif()

# mnc: MNC_SPU_RACE_RZ_FLOAT does it for the job that runs only in races (0xF8ED), three times a
# frame. The main thread waits for all three.
# mnc: guess, what the job works out is not known yet, only that the main thread needs it.
# Measured 2026-12-27 in a race together with a lift of the job that keeps SPU registers in C locals
# (spu_lifter.py --gpr-locals), switched every two seconds within one run (SPURS_AB=alt): geometry
# jobs a second +11.5% +-0.4.
option(MNC_SPU_RACE_RZ_FLOAT "Build the race job (0xF8ED) with the native round-toward-zero SPU float helpers" ON)
if(MNC_SPU_RACE_RZ_FLOAT AND MNC_SPU_JOBS_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(MNC_SPU_RACE_RZ_SOURCE ${MNC_SPU_JOB_SOURCES})
	list(FILTER MNC_SPU_RACE_RZ_SOURCE INCLUDE REGEX "mcjob_f8ed/spu_recomp\\.c$")
	set_property(SOURCE ${MNC_SPU_RACE_RZ_SOURCE} APPEND PROPERTY
		COMPILE_OPTIONS "-mfma")
	set_property(SOURCE ${MNC_SPU_RACE_RZ_SOURCE} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
	message(STATUS "mnc: race job 0xF8ED uses the native round-toward-zero SPU float helpers")
endif()

# mnc: and for all the others: traffic, probes for the drivers, animation, culling. They are small, but
# the main thread and the render thread wait for them many times a frame.
option(MNC_SPU_OTHER_RZ_FLOAT "Build the other lifted jobs with the native round-toward-zero SPU float helpers" ON)
if(MNC_SPU_OTHER_RZ_FLOAT AND MNC_SPU_JOBS_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set(MNC_SPU_OTHER_RZ_SOURCES ${MNC_SPU_JOB_SOURCES})
	list(FILTER MNC_SPU_OTHER_RZ_SOURCES EXCLUDE REGEX "(mcjob_91db|mcjob_7d4d|mcjob_f8ed)/|spu_workloads\\.c$")
	set_property(SOURCE ${MNC_SPU_OTHER_RZ_SOURCES} APPEND PROPERTY
		COMPILE_OPTIONS "-mfma")
	set_property(SOURCE ${MNC_SPU_OTHER_RZ_SOURCES} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
	message(STATUS "mnc: the other lifted jobs use the native round-toward-zero SPU float helpers")
endif()

# mnc: the DSP plugins build with the same base settings as the jobs. The AVX2
# float helpers are optional for them: MNC_SPU_DSP_AVX2.
if(MNC_SPU_DSP_SOURCES)
	target_sources(${PORT_TARGET} PRIVATE ${MNC_SPU_DSP_SOURCES})
	set_source_files_properties(${MNC_SPU_DSP_SOURCES} PROPERTIES
		INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
		COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT
		COMPILE_OPTIONS "-O2")
	# mnc: the audio mixer runs on one SPU thread, and in a race that thread is CPU-bound
	# (about 94% of a core while mixing only ~43% of real time). The plugins, the
	# mixer's runtime code overlay and the mixer task itself are all float-heavy, so
	# all three get the exact AVX2 helpers. The mixer task is lifted by the template
	# from the EBOOT, under generated_spu/ in the build tree.
	option(MNC_SPU_DSP_AVX2 "Build the lifted MultiStream DSP plugins and mixer with the AVX2 SPU float helpers" ON)
	if(MNC_SPU_DSP_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
		# The MultiStream mixer task image (SPURS taskset image 0x10E19332).
		file(GLOB MNC_SPU_MIXER_SOURCE
			"${CMAKE_BINARY_DIR}/generated_spu/spu_0e193327f9cedb5cf569b211535978c6145d5f0d2d2e845d0f1e116f668d2dcd/spu_recomp.c")
		set_property(SOURCE ${MNC_SPU_DSP_SOURCES} ${MNC_SPU_MIXER_SOURCE} APPEND PROPERTY
			COMPILE_OPTIONS "-mavx2;-mno-fma;-ffp-contract=off")
		message(STATUS "mnc: DSP plugins and mixer use the AVX2 SPU float helpers")
		# mnc: even with AVX2 the mixer thread stays near a full core in a race. Audio does not
		# need the SPU's exact float results (an ulp is far below hearing), so these sources
		# may use the fast approximate helpers (SPU_FAST_FLOAT in spu_helpers.h).
		option(MNC_SPU_DSP_FAST_FLOAT "Build the DSP plugins and mixer with the fast approximate SPU float helpers" ON)
		# mnc: MNC_SPU_DSP_RZ_FLOAT builds them with the exact native helpers instead (SPU_RZ_FLOAT
		# in spu_helpers.h, as for the geometry job above): the mixer's thread runs in the SPU's
		# own rounding mode and the results are the SPU's bit for bit. The mode is the thread's,
		# so all three kinds of source that run on the mixer's SPU get it together: the plugins,
		# the code overlay and the mixer task.
		# Measured 2026-12-23 in free roam. At first no faster than the approximate helpers (silent
		# blocks while driving 12-29% against 14-28%): the result check and store after each op
		# cost what the widening and narrowing did. Once the out-of-line paths of those ops took
		# and returned vectors (spu_helpers.h), silent blocks while driving fell from 16-31% to
		# 0-15%. On since then. While it is on, MNC_SPU_DSP_FAST_FLOAT has no effect.
		option(MNC_SPU_DSP_RZ_FLOAT "Build the DSP plugins and mixer with the native round-toward-zero SPU float helpers" ON)
		if(MNC_SPU_DSP_RZ_FLOAT)
			set_property(SOURCE ${MNC_SPU_DSP_SOURCES} ${MNC_SPU_MIXER_SOURCE} APPEND PROPERTY
				COMPILE_OPTIONS "-mfma")
			set_property(SOURCE ${MNC_SPU_DSP_SOURCES} ${MNC_SPU_MIXER_SOURCE} APPEND PROPERTY
				COMPILE_DEFINITIONS SPU_RZ_FLOAT)
			message(STATUS "mnc: DSP plugins and mixer use the native round-toward-zero SPU float helpers")
			# mnc: MNC_SPU_DSP_RZ_INRANGE drops the range check after each of those ops
			# (SPU_RZ_FLOAT_INRANGE in spu_helpers.h): same bits while the values stay inside
			# the IEEE single range, saturation at the largest single past it.
			option(MNC_SPU_DSP_RZ_INRANGE "DSP plugins and mixer: native SPU float ops without the per-op range check" OFF)
			if(MNC_SPU_DSP_RZ_INRANGE)
				set_property(SOURCE ${MNC_SPU_DSP_SOURCES} ${MNC_SPU_MIXER_SOURCE} APPEND PROPERTY
					COMPILE_DEFINITIONS SPU_RZ_FLOAT_INRANGE)
				message(STATUS "mnc: DSP plugins and mixer skip the range check of the native float ops")
			endif()
		elseif(MNC_SPU_DSP_FAST_FLOAT)
			set_property(SOURCE ${MNC_SPU_DSP_SOURCES} ${MNC_SPU_MIXER_SOURCE} APPEND PROPERTY
				COMPILE_DEFINITIONS SPU_FAST_FLOAT)
			message(STATUS "mnc: DSP plugins and mixer use the fast approximate SPU float helpers")
		endif()
	endif()
endif()

cmake_minimum_required(VERSION 3.20)
project(hardtruck2_recomp C)

# Hard Truck 2 (king.exe), statically recompiled with pcrecomp lift32 and
# hosted on pcrecomp's win32hle (Win32 on libc/POSIX/SDL2, no Wine).
#
#   cmake -B build -G Ninja && cmake --build build      # 64-bit, based memory
#   cmake -B build32 -G Ninja -DHT2_FLAT32=ON           # gcc -m32, flat memory
#
# gen/ must exist first: scripts/run_lift.py all (AGENTS.md, "Pipeline").

set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(PCRECOMP "${CMAKE_CURRENT_SOURCE_DIR}/../pcrecomp" CACHE PATH "pcrecomp checkout")
option(HT2_FLAT32 "32-bit host, guest VA == host VA (gcc -m32)" OFF)
# 64-bit: the guest's 4 GB is one mapping at this fixed host address, and the
# lift's ADDR(va) adds it as a constant (win32hle README, "flat or based").
# aarch64 handheld kernels are often built with 39-bit user addresses
# (512 GB), where 0x100000000000 (16 TB) cannot be mapped at all; 256 GB sits
# under that, and under where those kernels load a PIE (2/3 of the space).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  set(_ht2_base_default "0x4000000000ull")
else()
  set(_ht2_base_default "0x100000000000ull")
endif()
set(HT2_MEM_BASE "${_ht2_base_default}" CACHE STRING "host address of guest VA 0 (64-bit)")
# Everything here was written for x86, where char is signed; on ARM it is not.
add_compile_options(-fsigned-char)
# In-order ARM cores (the RK3326's Cortex-A35, the A53/A55 of most
# handhelds) run instructions in the order the compiler wrote them: a load
# followed straight away by its use stalls the pipe for the load's latency.
# GCC's -O1 does no instruction scheduling at all, which an out-of-order x86
# shrugs off (-O2 measured no faster on the PC) and an A35 does not:
# llvm-mca's A35 model runs the lifted dot product and matrix multiply 1.7x
# faster at -O2 -mcpu=cortex-a35. The A35 code runs on any ARMv8-A core.
# And no PIE there: aarch64 PIE code reaches every global it does not define
# (the guest registers g_eax..g_ebp, g_cur_func, the call-trace ring) through
# the GOT, one more dependent load per access; 16% of the instructions of a
# call-heavy lifted function (0x005F1190) were those.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  set(HT2_CPU "cortex-a35" CACHE STRING "aarch64 -mcpu (empty: the compiler's default)")
  if(HT2_CPU)
    add_compile_options(-mcpu=${HT2_CPU})
  endif()
  set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
  add_compile_options(-fno-pie)
  add_link_options(-no-pie)
  set(_ht2_gen_opt_default "-O2")
  set(_ht2_icall_trace_default OFF)
else()
  set(_ht2_gen_opt_default "-O1")
  set(_ht2_icall_trace_default ON)
endif()
set(HT2_GEN_OPT "${_ht2_gen_opt_default}" CACHE STRING "optimisation for the 3.7M lines of lifted C")
# The ring of recent indirect-call targets a crash report prints: about
# twenty instructions on every indirect call, and the scene walks are made of
# them. Kept for desktop builds, where crashes get debugged.
option(HT2_ICALL_TRACE "record recent indirect calls for crash reports" ${_ht2_icall_trace_default})
# For the profiler's call chains (HT2_PROFILE): every function keeps a frame
# record, and no lifted function disappears into its caller or a tail call,
# so a sample's chain of return addresses names each guest function on it.
# A few percent slower; off for builds that ship.
option(HT2_FRAME_POINTERS "frame pointers everywhere, for profiler call chains" OFF)
if(HT2_FRAME_POINTERS)
  add_compile_options(-fno-omit-frame-pointer -fno-optimize-sibling-calls
                      -fno-inline-functions-called-once -fno-inline-small-functions)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|i.86)$")
    add_compile_options(-mno-omit-leaf-frame-pointer)
  endif()
endif()

set(RT32 "${PCRECOMP}/runtime/recomp32")
set(HLE  "${PCRECOMP}/runtime/win32hle")
if(NOT EXISTS "${HLE}/win32hle.h")
  message(FATAL_ERROR "pcrecomp not found at ${PCRECOMP} (-DPCRECOMP=...)")
endif()

if(HT2_FLAT32)
  add_compile_options(-m32)
  add_link_options(-m32)
  set(MEM_DEFS RECOMP_FLAT_MEMORY)
  # Gentoo multilib: the 32-bit .pc files live under /usr/lib (LongRoad2 does the same)
  if(NOT DEFINED ENV{PKG_CONFIG_LIBDIR})
    foreach(_d /usr/lib/pkgconfig /usr/lib32/pkgconfig /usr/lib/i386-linux-gnu/pkgconfig)
      if(EXISTS "${_d}")
        set(ENV{PKG_CONFIG_LIBDIR} "${_d}:/usr/share/pkgconfig")
        break()
      endif()
    endforeach()
  endif()
else()
  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "the based build is 64-bit; use -DHT2_FLAT32=ON for 32-bit")
  endif()
  set(MEM_DEFS RECOMP_MEM_BASE=${HT2_MEM_BASE})
endif()
# The x87 stack as a sliding window (pcrecomp patch 0006): O(1) push and pop.
# The lifted code and win32hle must agree on it, so it rides with MEM_DEFS.
option(HT2_X87_WINDOW "x87 stack as a sliding window (fast), not a shifted array" ON)
if(HT2_X87_WINDOW)
  list(APPEND MEM_DEFS RECOMP_X87_WINDOW)
endif()
# Guest threads run lifted code at the same time, each with its own
# registers (thread-local), as on a multi-core CPU. win32hle's lock then
# guards only its own state (the shims), not the machine: no handing the
# machine over at every import while another thread waits, which cost the
# main thread ~15% of its time on the RK3326. Lifted code, win32hle and the
# shims must agree, so it rides with MEM_DEFS too.
option(HT2_PARALLEL "guest threads run in parallel (pcrecomp RECOMP_PARALLEL)" OFF)
if(HT2_PARALLEL)
  list(APPEND MEM_DEFS RECOMP_PARALLEL)
  # Every thread-local is defined in the executable itself, so the cheapest
  # model applies: an offset from the thread pointer. GCC's default for an
  # extern one in non-PIC code goes through the GOT first, a load more on
  # every guest-register access.
  add_compile_options(-ftls-model=local-exec)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(SDL2TTF REQUIRED SDL2_ttf)
pkg_check_modules(GLES REQUIRED glesv2)
pkg_check_modules(MPG123 REQUIRED libmpg123)
find_package(Threads REQUIRED)

# ---- the lifted program ----------------------------------------------------
file(GLOB GEN_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/gen/recomp_[0-9]*.c")
if(NOT GEN_SOURCES)
  message(FATAL_ERROR "gen/ is empty: run scripts/run_lift.py all first")
endif()
add_library(ht2_gen STATIC ${GEN_SOURCES}
            gen/recomp_dispatch.c gen/recomp_imports.c)
target_include_directories(ht2_gen PRIVATE gen "${RT32}")
target_compile_definitions(ht2_gen PRIVATE ${MEM_DEFS})
# Each lifted function holds the eight registers in C locals, so they can live
# in host registers instead of being reloaded from the globals after every
# guest memory store (pcrecomp RECOMP_LOCAL_REGS; run_lift.py emits the
# load and write-backs, which are empty without it).
option(HT2_LOCAL_REGS "lifted code keeps the x86 registers in locals" ON)
if(HT2_LOCAL_REGS)
  target_compile_definitions(ht2_gen PRIVATE RECOMP_LOCAL_REGS)
endif()
# Generated code: warnings are noise, and -O2 over 3.7M lines buys little at
# bring-up for a lot of build time. -fno-strict-aliasing: guest memory is
# accessed through every width at once.
target_compile_options(ht2_gen PRIVATE -w ${HT2_GEN_OPT} -fno-strict-aliasing -fwrapv)
# config/overrides.txt is reached through the dispatch table (run_lift.py
# makes the overridden sub_X itself call the replacement), and win32hle's
# recomp_lookup_manual answers NULL for every VA: the out-of-line call to it
# before every indirect call only spilled the caller's live values.
target_compile_definitions(ht2_gen PRIVATE RECOMP_NO_MANUAL_LOOKUP)
if(NOT HT2_ICALL_TRACE)
  target_compile_definitions(ht2_gen PRIVATE RECOMP_NO_ICALL_TRACE)
endif()
# Each lifted function writes back only the registers it assigns
# (run_lift.py regs_written, pcrecomp RECOMP_REGS_W). HT2_REGS_CHECK verifies
# those sets instead: every write-back happens, and each one that would have
# been skipped is compared first (src/host/regcheck.c prints a mismatch).
option(HT2_REGS_CHECK "lifted code: check the register write-back masks" OFF)
if(HT2_REGS_CHECK)
  target_compile_definitions(ht2_gen PRIVATE RECOMP_REGS_CHECK)
endif()
set_target_properties(ht2_gen PROPERTIES UNITY_BUILD OFF)

# Hand-written fronts for lifted functions (config/hooks.txt): they work on
# the guest registers and memory as the lifted code does.
# An object library: the lifted code calls the hooks and they call it back,
# which two archives would need in a careful order.
add_library(ht2_hooks OBJECT src/hooks/collide.c)
target_include_directories(ht2_hooks PRIVATE "${RT32}")
target_compile_definitions(ht2_hooks PRIVATE ${MEM_DEFS})
target_compile_options(ht2_hooks PRIVATE -O2 -Wall -Wextra -fno-strict-aliasing)

# ---- pcrecomp win32hle -----------------------------------------------------
file(GLOB HLE_SOURCES "${HLE}/*.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "_selftest\\.c$")
add_library(win32hle STATIC ${HLE_SOURCES})
target_include_directories(win32hle PUBLIC "${HLE}" "${RT32}" ${SDL2_INCLUDE_DIRS} ${SDL2TTF_INCLUDE_DIRS})
target_compile_definitions(win32hle PUBLIC ${MEM_DEFS})
target_compile_options(win32hle PRIVATE -O1 -Wno-unused-function -Wno-unused-but-set-variable
                       -fno-strict-aliasing)

# ---- LongRoad2's DirectDraw 7 / Direct3D 7 over GLES (src/gfx/README.md) ---
# ddraw.c and d3d7.c are not listed: src/shims/ddraw7.c and d3d7.c include
# them, to call their static COM methods with the real prototypes.
add_library(ht2_gfx STATIC
  src/gfx/d3d7_cmdbuf.c
  src/gfx/d3d7_shader.c
  src/gfx/d3d7_d3d3_bridge.c
  src/gfx/render.c
  src/gfx/gl_thread.c
  src/gfx/gl_state_cache.c
  src/gfx/activity_sampler.c
)
target_include_directories(ht2_gfx PUBLIC src/gfx ${SDL2_INCLUDE_DIRS} ${GLES_INCLUDE_DIRS})
target_compile_options(ht2_gfx PRIVATE -O2 -Wno-cast-function-type -fno-strict-aliasing)

# ---- this project ----------------------------------------------------------
add_executable(ht2
  src/host/main.c
  src/host/profiler.c
  src/host/counters.c src/host/regcheck.c
  src/shims/misc.c
  src/shims/com_bridge.c
  src/shims/ddraw7.c
  src/shims/d3d7.c
  src/shims/gfx_host.c
  src/shims/pad.c
  src/shims/dinput.c
  src/shims/dplay.c
  src/shims/quartz.c
)
target_include_directories(ht2 PRIVATE src/shims ${MPG123_INCLUDE_DIRS})
target_compile_options(ht2 PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing)
if(HT2_FRAME_POINTERS)
  set_property(SOURCE src/host/profiler.c APPEND PROPERTY COMPILE_DEFINITIONS HT2_FRAME_POINTERS)
endif()
# the included LongRoad2 sources build as they do in LongRoad2
set_source_files_properties(src/shims/ddraw7.c src/shims/d3d7.c PROPERTIES
                            COMPILE_OPTIONS "-Wno-cast-function-type;-Wno-unused-function;-Wno-comment;-O2")
target_link_directories(ht2 PRIVATE ${SDL2_LIBRARY_DIRS} ${SDL2TTF_LIBRARY_DIRS} ${GLES_LIBRARY_DIRS}
                        ${MPG123_LIBRARY_DIRS})
target_sources(ht2 PRIVATE $<TARGET_OBJECTS:ht2_hooks>)
target_link_libraries(ht2 PRIVATE ht2_gfx win32hle ht2_gen win32hle
                      ${SDL2_LIBRARIES} ${SDL2TTF_LIBRARIES} ${GLES_LIBRARIES} ${MPG123_LIBRARIES}
                      Threads::Threads m dl rt)



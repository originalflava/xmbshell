# psp2xmb: SceShell plugin + its RCO. Needs the ScePaf C++ headers/stubs and
# psp2cxml-tool (tools/setup_paf.sh). Build setup follows Vita JP Overlay.
cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
endif()
project(psp2xmb C CXX ASM)
# taihen's TAI_CONTINUE needs K&R-style casts, which C23 rejects.
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_EXTENSIONS ON)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

add_executable(psp2xmb boot.c main.cpp png.cpp wave.cpp sfx.cpp paf_wave_stub.S libc_shim.c)
target_compile_options(psp2xmb PRIVATE -Os -Wall -Wno-unused-parameter -fno-builtin -fshort-wchar
  "$<$<COMPILE_LANGUAGE:CXX>:-fno-rtti;-fno-exceptions;-Wno-sign-compare;-Wno-unused-function>"
  "-D__declspec(x)=")
# -Tdata: data segment at a fixed address far past .text, so vita-elf-create always has room
# for its SCE data at the end of segment 0 (it failed when .text ended < 2 KB below the next page).
# Segments load into separate memblocks on the Vita, so the gap costs nothing.
target_link_options(psp2xmb PRIVATE -nostdlib -nostartfiles -Wl,-q -Wl,--no-wchar-size-warning -Wl,-Tdata=0x81100000)
target_link_libraries(psp2xmb
  taihen_stub
  ScePaf_stub_weak  # bound once SceShell loads paf (after *main plugins start)
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceIofilemgr_stub
  SceCtrl_stub
  SceTouch_stub     # front panel swipe/tap (approved new library)
  SceRegistryMgr_stub
  SceAppMgr_stub
  SceDriverUser_stub
  SceAudio_stub     # XMB sound effects (user-requested)
  ScePower_stub     # battery % next to the clock (user-approved)
  SceKernelModulemgr_stub # wave.cpp: ScePaf text base (Step 4)
  SceSysmodule_stub_weak     # app delete: loads the promoter (user-requested)
  ScePromoterUtil_stub_weak  # app delete: scePromoterUtilityDeletePkg, as VitaShell
  gcc)
vita_create_self(psp2xmb.suprx psp2xmb UNSAFE CONFIG ${CMAKE_CURRENT_SOURCE_DIR}/psp2xmb.yml)

find_program(PSP2CXML psp2cxml-tool REQUIRED)
file(GLOB RCO_TEXTURES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/rco/texture/*.png) # a changed texture rebuilds the rco
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/psp2xmb.rco
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/rco/psp2xmb.xml ${CMAKE_CURRENT_BINARY_DIR}/psp2xmb.xml
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/rco/texture ${CMAKE_CURRENT_BINARY_DIR}/texture
  COMMAND ${PSP2CXML} ${CMAKE_CURRENT_BINARY_DIR}/psp2xmb.xml
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/rco/psp2xmb.xml ${RCO_TEXTURES}
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_custom_target(psp2xmb_rco ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/psp2xmb.rco)
# the selected category's 96 px PS3 icon (main.cpp cat_hd_update): copy build/shell/icons to ur0:data/psp2xmb/icons
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/icons DESTINATION ${CMAKE_CURRENT_BINARY_DIR} PATTERN "*.log" EXCLUDE)
# PS3 sound effects (sfx.cpp): copy build/shell/sounds to ur0:data/psp2xmb/sounds
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/sounds DESTINATION ${CMAKE_CURRENT_BINARY_DIR})

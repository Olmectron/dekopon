# deko3d 0.5.0 (devkitPro, zlib licence; https://github.com/devkitPro/deko3d tag v0.5.0, 5cc144d), built
# from source instead of devkitPro's libdeko3d.a for the two fixes in README-toronja.md. Same flags as
# upstream's Makefile release build (libdeko3d). generated/ holds what devkitPro's dekotools write from
# source/maxwell/*.def and *.mme, which the build image does not ship.
file(GLOB DEKO3D_SOURCES CONFIGURE_DEPENDS source/*.cpp source/maxwell/*.cpp)
add_library(deko3d STATIC ${DEKO3D_SOURCES})
target_include_directories(deko3d BEFORE PUBLIC include)
target_include_directories(deko3d PRIVATE generated source source/maxwell)
target_compile_definitions(deko3d PRIVATE __DK_INTERNAL__ NDEBUG=1)
target_compile_options(deko3d PRIVATE -O2 -fno-rtti -fno-exceptions -w -fno-lto -fno-strict-aliasing
                       $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
# Built like upstream's Makefile and 3ds-nx: no LTO. deko3d reads its public structs (DkImage,
# DkImageLayout, makers...) through its internal classes; with LTO across Toronja's code that type
# punning is visible to the optimiser, and the first build crashed in swapchain creation.
set_target_properties(deko3d PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)

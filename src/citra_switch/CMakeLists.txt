# The replacement __libnx_exception_entry is hand-written AArch64.
# And yes, this took as long as you'd expect it to.
enable_language(ASM)

# Dekopon frontend
add_executable(citra_switch
    amiibo_convert.cpp
    amiibo_convert.h
    amiibo_reader.cpp
    amiibo_reader.h
    amiibo_session.cpp
    amiibo_session.h
    applets/swkbd.cpp
    applets/swkbd.h
    applets/swkbd_horizon.cpp
    applets/swkbd_horizon.h
    camera/image_decode.cpp
    camera/image_decode.h
    camera/still_image_camera.cpp
    camera/still_image_camera.h
    citra_switch.cpp
    config.cpp
    config.h
    cover_share.cpp
    cover_share.h
    cover_share_hooks.h
    banner3d.h
    covers.cpp
    covers.h
    emu_window.cpp
    emu_window.h
    emulation.cpp
    game_share.cpp
    game_share.h
    game_share_ldn.cpp
    game_share_ldn.h
    game_share_usb.cpp
    game_share_usb.h
    harfbuzz_stubs.cpp
    # The exception entry stub must be a strong symbol in the executable itself so the linker picks
    # it over libnx's weak __libnx_exception_entry.
    horizon_exception.cpp
    horizon_exception_entry.S
    horizon_exception_entry.h
    horizon_sys_stubs.cpp
    input.cpp
    input.h
    direct_launch.cpp
    direct_launch.h
    launch_screen.cpp
    launch_screen.h
    menu.cpp
    menu.h
    menu_data.cpp
    menu_data.h
    overlay_menu.cpp
    overlay_menu.h
    pc_storage.cpp
    pc_storage.h
    rail_icons.h
    readonly_devoptab.cpp
    readonly_devoptab.h
    save_manager.cpp
    save_manager.h
    settings_menu.cpp
    settings_menu.h
    settings_registry.cpp
    settings_registry.h
    ui_canvas.h
    ui_sound.cpp
    ui_sound.h
    ui_views.h
    updater.cpp
    updater.h
    usb_storage.h
)

# The frontend does not link input_common, whose battery hook the 3DS's PTM and MCU ask.
target_sources(citra_switch PRIVATE battery_state.cpp)

# USB drives: libusbhsfs on Switch 1. It does not know Switch 2's usb:hs, so there the drive is
# read with usb/ (usbms from nx2-flow: usb:hs in its Switch 2 form, SCSI Bulk-Only, FatFs
# read-only). usb_storage_stub.cpp is kept for a build without either.
if (OUNCE)
    add_library(toronja_usbms STATIC
        usb/usbms.c
        usb/usbms.h
        usb/usbms_hs.c
        usb/usbms_hs.h
        usb/ffconf.h
        usb/fatfs/ff.c
        usb/fatfs/ff.h
        usb/fatfs/ffunicode.c
        usb/fatfs/diskio.h
    )
    # ff.h finds ffconf.h one folder up.
    target_include_directories(toronja_usbms PUBLIC usb)
    # FatFs is ChaN's, unchanged: its warnings are not ours to fix.
    set_source_files_properties(usb/fatfs/ff.c usb/fatfs/ffunicode.c PROPERTIES COMPILE_OPTIONS -w)
    target_sources(citra_switch PRIVATE usb_storage_switch2.cpp)
    target_link_libraries(citra_switch PRIVATE toronja_usbms)
else()
    target_sources(citra_switch PRIVATE usb_storage.cpp)
    target_link_libraries(citra_switch PRIVATE usbhsfs)
endif()

if (NOT ENABLE_VULKAN)
    target_sources(citra_switch PRIVATE horizon_libc_compat.cpp)
endif()

# oaknut_horizon_jit is pulled in transitively via oaknut
target_link_libraries(citra_switch PRIVATE citra_core citra_common inih)

if (ENABLE_LSFG)
    target_link_libraries(citra_switch PRIVATE vulkan-headers)
endif()

# The launcher draws with a libnx software framebuffer and renders text with FreeType
find_path(SWITCH_FREETYPE_INCLUDE_DIR ft2build.h PATH_SUFFIXES freetype2 REQUIRED)
find_library(SWITCH_FREETYPE freetype REQUIRED)
find_library(SWITCH_PNG png REQUIRED)
find_library(SWITCH_BZ2 bz2 REQUIRED)
find_library(SWITCH_ZLIB z REQUIRED)
find_path(SWITCH_CURL_INCLUDE_DIR curl/curl.h REQUIRED)
find_library(SWITCH_CURL curl REQUIRED)
target_include_directories(citra_switch PRIVATE ${SWITCH_FREETYPE_INCLUDE_DIR})
target_include_directories(citra_switch PRIVATE ${SWITCH_CURL_INCLUDE_DIR})
target_compile_definitions(citra_switch PRIVATE CURL_STATICLIB DEKOPON_VERSION="${DEKOPON_VERSION}")
# The release notes the app shows are CHANGELOG.md, compiled in: a console that is not
# online has nowhere else to get them from.
file(READ "${CMAKE_SOURCE_DIR}/CHANGELOG.md" TORONJA_CHANGELOG)
configure_file(changelog_data.h.in "${CMAKE_CURRENT_BINARY_DIR}/changelog_data.h" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/CHANGELOG.md")
target_include_directories(citra_switch PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if (DEFINED DEKOPON_UPSTREAM_VERSION)
    target_compile_definitions(citra_switch PRIVATE
        DEKOPON_UPSTREAM_VERSION="${DEKOPON_UPSTREAM_VERSION}")
endif()
# Order matters for the static newlib link: freetype -> png -> bz2 -> z.
target_link_libraries(citra_switch PRIVATE
    ${SWITCH_FREETYPE} ${SWITCH_PNG} ${SWITCH_BZ2} ${SWITCH_ZLIB}
    ${SWITCH_CURL} ${SWITCH_ZLIB} json-headers cryptopp)

find_path(SWITCH_JPEG_INCLUDE_DIR jpeglib.h REQUIRED)
find_library(SWITCH_JPEG jpeg REQUIRED)
target_include_directories(citra_switch PRIVATE ${SWITCH_JPEG_INCLUDE_DIR})
target_link_libraries(citra_switch PRIVATE ${SWITCH_JPEG})

# The GLES bring-up path pulls the switch-mesa EGL/GLES driver.
if (ENABLE_OPENGL)
    # EGL provided by switch-mesa
    find_path(SWITCH_GL_INCLUDE_DIR EGL/egl.h REQUIRED)
    find_library(SWITCH_EGL EGL REQUIRED)
    find_library(SWITCH_GLESV2 GLESv2 REQUIRED)
    find_library(SWITCH_GLAPI glapi REQUIRED)
    find_library(SWITCH_DRM_NOUVEAU drm_nouveau REQUIRED)

    target_include_directories(citra_switch PRIVATE ${SWITCH_GL_INCLUDE_DIR})
    # Prepend our externals/glad so the GLES2 loader is found
    target_include_directories(citra_switch BEFORE PRIVATE
        $<TARGET_PROPERTY:glad,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(citra_switch PRIVATE glad
        ${SWITCH_EGL} ${SWITCH_GLESV2} ${SWITCH_GLAPI} ${SWITCH_DRM_NOUVEAU})
endif()

# Vulkan driver: OunceVK (-lvulkan) on Switch 2, NXVK archives on Switch 1.
# Both are exposed through the INTERFACE target `nxvk` (see externals/CMakeLists.txt).
if (ENABLE_VULKAN)
    target_link_libraries(citra_switch PRIVATE nxvk)
endif()

# NOTE (switch2 bring-up): the custom __libnx_exception_entry is kept ENABLED so
# that a crash in a global constructor is caught and written to log/crash.txt
# with the faulting pc. It was briefly disabled to rule it out; it was not the
# cause (startup now reaches the constructor phase either way).

# The title hbmenu shows. The Switch 2 port is told apart from upstream's Switch 1 build.
if (NINTENDO_SWITCH2)
    set(DEKOPON_NACP_NAME "Toronja for SW2")
else()
    set(DEKOPON_NACP_NAME "Toronja")
endif()

nx_generate_nacp(OUTPUT toronja.nacp
    NAME "${DEKOPON_NACP_NAME}"
    AUTHOR "Olmectron (based on Azahar, Dekopon)"
    VERSION "${DEKOPON_VERSION}"
)

# Compile deko3d shaders with uam and pack them into the romfs.
# The deko3d backend is the hybrid build's default on Switch 1, with Vulkan and software kept as
# fallbacks in the same NRO (see docs/hybrid.md for what it does and doesn't do yet).
if (ENABLE_DEKO3D)
    find_program(UAM_EXE NAMES uam
        PATHS "$ENV{DEVKITPRO}/tools/bin" "${DEVKITPRO}/tools/bin" "/opt/devkitpro/tools/bin"
        REQUIRED)

    set(DK_SHADER_SRC_DIR "${CMAKE_SOURCE_DIR}/src/video_core/renderer_deko3d/shaders")
    set(DK_ROMFS_DIR "${CMAKE_CURRENT_BINARY_DIR}/romfs")
    set(DK_ROMFS_SHADER_DIR "${DK_ROMFS_DIR}/shaders")
    file(MAKE_DIRECTORY "${DK_ROMFS_SHADER_DIR}")

    set(DK_DKSH_FILES "")
    # Compile one glsl shader to dksh.
    function(dk_add_shader NAME STAGE)
        add_custom_command(
            OUTPUT "${DK_ROMFS_SHADER_DIR}/${NAME}.dksh"
            COMMAND "${UAM_EXE}" -s ${STAGE}
                -o "${DK_ROMFS_SHADER_DIR}/${NAME}.dksh" "${DK_SHADER_SRC_DIR}/${NAME}.glsl"
            DEPENDS "${DK_SHADER_SRC_DIR}/${NAME}.glsl"
            COMMENT "uam ${STAGE}: ${NAME}.glsl -> ${NAME}.dksh"
            VERBATIM
        )
        set(DK_DKSH_FILES ${DK_DKSH_FILES} "${DK_ROMFS_SHADER_DIR}/${NAME}.dksh" PARENT_SCOPE)
    endfunction()

    dk_add_shader(present_vsh vert)
    dk_add_shader(present_fsh frag)
    dk_add_shader(present_anaglyph_fsh frag)
    dk_add_shader(present_interlaced_fsh frag)
    dk_add_shader(ubershader_vsh vert)
    dk_add_shader(ubershader_fsh frag)
    dk_add_shader(overlay_vsh vert)
    dk_add_shader(overlay_fsh frag)

    add_custom_target(dekopon_shaders DEPENDS ${DK_DKSH_FILES})
    dkp_add_asset_target(dekopon_romfs "${DK_ROMFS_DIR}")
    add_dependencies(dekopon_romfs dekopon_shaders)
    set_property(TARGET dekopon_romfs APPEND PROPERTY DKP_ASSET_FILES ${DK_DKSH_FILES})

    nx_create_nro(citra_switch
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/toronja.nro"
        NACP "${CMAKE_CURRENT_BINARY_DIR}/toronja.nacp"
        ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
        ROMFS dekopon_romfs
    )
else()
    nx_create_nro(citra_switch
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/toronja.nro"
        NACP "${CMAKE_CURRENT_BINARY_DIR}/toronja.nacp"
        ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
    )
endif()

# A game's own entry (game_entry/game_entry.c): toronja-game-entry.nro, the template
# tools/hybrid/make_game_entry.py turns into one NRO per game.
add_executable(toronja_game_entry game_entry/game_entry.c)
set_target_properties(toronja_game_entry PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
target_compile_options(toronja_game_entry PRIVATE -w)
nx_generate_nacp(OUTPUT toronja_game_entry.nacp
    NAME "Toronja game"
    AUTHOR "Toronja"
    VERSION "${DEKOPON_VERSION}"
)
nx_create_nro(toronja_game_entry
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/toronja-game-entry.nro"
    NACP "${CMAKE_CURRENT_BINARY_DIR}/toronja_game_entry.nacp"
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
)

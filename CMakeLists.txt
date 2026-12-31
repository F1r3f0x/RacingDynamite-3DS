cmake_minimum_required(VERSION 3.22)
project(racing_dynamite_3ds LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NINTENDO_3DS)
    set(RD_SOFT_EXT80 OFF CACHE BOOL "Use portable software IEEE-754 binary80 extended precision")
    set(RD_ALLOW_NON_X86_NATIVE_DOUBLE ON CACHE BOOL "Allow native double on 3DS ARM11 VFPv2")
else()
    enable_testing()
endif()

add_subdirectory(upstream/port)

if(NINTENDO_3DS)
    if(NOT RD_SOFT_EXT80)
        target_compile_definitions(rd_core PUBLIC RD_USE_SOFT_EXT80=0)
    endif()
    target_compile_options(rd_core PRIVATE -O3 -flto=auto)
    # Upstream exports its host optimization level after the consuming target's flags.
    # Keep its ABI and math options without overriding the 3DS application's -O3.
    get_target_property(rd_core_options rd_core INTERFACE_COMPILE_OPTIONS)
    list(REMOVE_ITEM rd_core_options -O2)
    set_property(TARGET rd_core PROPERTY INTERFACE_COMPILE_OPTIONS "${rd_core_options}")

    execute_process(
        COMMAND git -c safe.directory=* rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE RD_GIT_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(NOT RD_GIT_COMMIT)
        set(RD_GIT_COMMIT "unknown")
    endif()

    ctr_add_shader_library(rd_pica_race3d_vsh src/shaders/race3d.v.pica)
    dkp_add_embedded_binary_library(rd_pica_shaders rd_pica_race3d_vsh)

    ctr_add_graphics_target(rd_ui_icon IMAGE
        INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon64.png"
        OPTIONS -f rgba8888 -z auto
    )
    ctr_add_graphics_target(rd_ui_logo IMAGE
        INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/logo_banner.png"
        OPTIONS -f rgba8888 -z auto
    )
    dkp_add_embedded_binary_library(rd_ui_assets rd_ui_icon rd_ui_logo)

    add_executable(RacingDynamite
        src/app/autotest.cpp
        src/app/main.cpp
        src/backend/ctr_audio.cpp
        src/backend/ctr_backend.cpp
        src/backend/ctr_bottom_ui.cpp
        src/backend/ctr_cd_audio.cpp
        src/backend/ctr_controls.cpp
        src/backend/ctr_log.cpp
        src/backend/ctr_menu_pica.cpp
        src/backend/ctr_net_mux.cpp
        src/backend/ctr_network.cpp
        src/backend/ctr_network_cfg.cpp
        src/backend/ctr_profile.cpp
        src/backend/ctr_race_pica.cpp
        src/backend/ctr_save.cpp
        src/backend/ctr_soc.cpp
        src/backend/ctr_swkbd.cpp
        src/backend/ctr_uds.cpp
        src/backend/ctr_vfs.cpp
        src/backend/ctr_video_c3d.cpp
        upstream/port/enhanced/src/enhanced_clock.cpp
        upstream/port/enhanced/src/interpolation.cpp
        upstream/port/enhanced/src/lut_blend.cpp
        upstream/port/enhanced/src/track_seam_stitcher.cpp
    )
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(VORBISIDEC REQUIRED IMPORTED_TARGET vorbisidec)

    target_include_directories(RacingDynamite PRIVATE src upstream/port/enhanced/include)
    target_compile_definitions(RacingDynamite PRIVATE RD_GIT_COMMIT="${RD_GIT_COMMIT}")
    target_compile_options(RacingDynamite PRIVATE -O3 -flto=auto)
    set_source_files_properties(
        src/backend/ctr_race_pica.cpp
        src/backend/ctr_menu_pica.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-math-errno;-fno-trapping-math;-ffp-contract=fast"
    )
    target_link_options(RacingDynamite PRIVATE
        -O3 -flto=auto
        -fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing
    )
    target_link_libraries(RacingDynamite PRIVATE rd_core rd_pica_shaders rd_ui_assets citro2d citro3d PkgConfig::VORBISIDEC ctru m)

    ctr_generate_smdh(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/RacingDynamite.smdh"
        NAME "Racing Dynamite"
        DESCRIPTION "Ignition (1997) port for Nintendo 3DS"
        AUTHOR "F1r3f0x"
        ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon48.png"
    )
    ctr_create_3dsx(RacingDynamite
        SMDH "${CMAKE_CURRENT_BINARY_DIR}/RacingDynamite.smdh"
    )
else()
    add_subdirectory(tests)
endif()

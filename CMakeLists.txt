cmake_minimum_required(VERSION 3.22)
project(racing_dynamite_3ds LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NINTENDO_3DS)
    set(RD_SOFT_EXT80 OFF CACHE BOOL "Use portable software IEEE-754 binary80 extended precision")
endif()

add_subdirectory(upstream/port)

if(NINTENDO_3DS)
    if(NOT RD_SOFT_EXT80)
        target_compile_definitions(rd_core PUBLIC RD_USE_SOFT_EXT80=0)
    endif()
    target_compile_options(rd_core PRIVATE -O3 -flto=auto)

    add_executable(RacingDynamite
        src/app/autotest.cpp
        src/app/main.cpp
        src/backend/ctr_audio.cpp
        src/backend/ctr_backend.cpp
        src/backend/ctr_bottom_ui.cpp
        src/backend/ctr_cd_audio.cpp
        src/backend/ctr_profile.cpp
        src/backend/ctr_swkbd.cpp
        src/backend/ctr_vfs.cpp
        src/backend/ctr_video_c3d.cpp
    )
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(VORBISIDEC REQUIRED IMPORTED_TARGET vorbisidec)

    target_include_directories(RacingDynamite PRIVATE src)
    target_compile_options(RacingDynamite PRIVATE -O3 -flto=auto)
    target_link_options(RacingDynamite PRIVATE
        -O3 -flto=auto
        -fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing
    )
    target_link_libraries(RacingDynamite PRIVATE rd_core citro2d citro3d PkgConfig::VORBISIDEC ctru m)

    ctr_generate_smdh(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/RacingDynamite.smdh"
        NAME "Racing Dynamite"
        DESCRIPTION "Ignition (1997) port for Nintendo 3DS"
        AUTHOR "F1r3f0x"
    )
    ctr_create_3dsx(RacingDynamite
        SMDH "${CMAKE_CURRENT_BINARY_DIR}/RacingDynamite.smdh"
    )
endif()

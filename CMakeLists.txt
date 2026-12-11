cmake_minimum_required(VERSION 3.13)
project(CGSS_Script)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
option(CGSS_STATIC "静态链接 MinGW 运行库（libgcc/libstdc++）" ON)
add_executable(CGSS_Script
    dev/src/main.c
    dev/src/check_update.c
    dev/src/CLI.c
    dev/src/lookup_common.c dev/src/lookup_3d.c dev/src/lookup_spine.c dev/src/lookup_song.c dev/src/lookup_action.c
    dev/src/lookup_chart.c dev/src/lookup_card.c dev/src/lookup_voice.c dev/src/lookup_stage.c dev/src/lookup_main.c
    dev/src/download.c dev/src/net.c dev/src/acb.c dev/src/util.c
    dev/src/unpack.c dev/src/unpack_fbx.c dev/src/unpack_res.c
    dev/src/sticker.c
    dev/src/paper.c
    dev/src/stage_map.c
    dev/src/browse.c
    dev/src/cg.c
    dev/src/spine_convert.c dev/src/preview.c dev/src/spine_catalog.c dev/src/texture_merge.cpp
    dev/src/GBKswapUTF8.c dev/src/sqlite3.c dev/src/cysp_convert.c
    dev/src/auto_updata.c
    dev/lib/miniz/miniz.h
    dev/lib/miniz/miniz.c)

target_include_directories(CGSS_Script PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/dev/lib")
target_link_libraries(CGSS_Script winhttp gdiplus pathcch ws2_32)
target_compile_definitions(CGSS_Script PRIVATE CGSS_EMBED_CHECK_UPDATE)

if(DEFINED ENV{VisualStudioVersion})
    message(STATUS "当前正在VS环境中编译(版本: $ENV{VisualStudioVersion})")
endif()

if(MSVC)
    target_compile_options(CGSS_Script PRIVATE /utf-8)
else()
    target_compile_options(CGSS_Script PRIVATE -fexec-charset=UTF-8)
endif()

# 可手动运行的资源清单/主库更新工具。
add_executable(check_update dev/src/check_update.c dev/src/sqlite3.c)
target_link_libraries(check_update winhttp)
if(MSVC)
    target_compile_options(check_update PRIVATE /utf-8)
else()
    target_compile_options(check_update PRIVATE -fexec-charset=UTF-8)
endif()
add_dependencies(CGSS_Script check_update)

if(CGSS_STATIC AND NOT MSVC)
    target_link_options(CGSS_Script PRIVATE -static)
    target_link_options(check_update PRIVATE -static)
endif()
# usm解包工具
add_executable(usm dev/src/usm.c)
if(MSVC)
    target_compile_options(usm PRIVATE /utf-8)
else()
    target_compile_options(usm PRIVATE -fexec-charset=UTF-8)
endif()
add_dependencies(CGSS_Script usm)

# Optional third-party runtime tools and libraries (DLLs, x86/x64, dotnet, etc.).
set(CGSS_DEPENDENCY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/dev/lib/dependencies" CACHE PATH
    "Directory containing CGSS runtime dependency files")
if(EXISTS "${CGSS_DEPENDENCY_DIR}")
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CGSS_DEPENDENCY_DIR}"
            "$<TARGET_FILE_DIR:CGSS_Script>"
        COMMENT "Copying CGSS runtime dependencies")
endif()

# 构建后把 spine_preview 网页资源拷到 exe 同目录（主菜单 4 预览用）
add_custom_command(TARGET CGSS_Script POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/dev/src/spine_preview
        $<TARGET_FILE_DIR:CGSS_Script>/spine_preview
    COMMENT "Copying spine_preview assets next to CGSS_Script.exe")

# Runtime assets used by unpacking and the resource browser.
if(EXISTS "${CMAKE_SOURCE_DIR}/dev/lib/AssetStudio")
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/dev/lib/AssetStudio"
            "$<TARGET_FILE_DIR:CGSS_Script>/AssetStudio"
        COMMENT "Copying AssetStudio next to CGSS_Script.exe")
endif()

foreach(runtime_file IN ITEMS master.mdb master.mdb.sync stage_live_map.csv)
    if(EXISTS "${CMAKE_SOURCE_DIR}/dev/lib/${runtime_file}")
        add_custom_command(TARGET CGSS_Script POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/dev/lib/${runtime_file}"
                "$<TARGET_FILE_DIR:CGSS_Script>/${runtime_file}")
    endif()
endforeach()

file(GLOB manifest_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/dev/lib/manifest_*.db")
foreach(manifest_file IN LISTS manifest_files)
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${manifest_file}"
            "$<TARGET_FILE_DIR:CGSS_Script>")
endforeach()

foreach(blender_script IN ITEMS cgss_apply_textures.py cgss_anim_to_shapekeys.py)
    if(EXISTS "${CMAKE_SOURCE_DIR}/dev/script/PY/${blender_script}")
        add_custom_command(TARGET CGSS_Script POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/dev/script/PY/${blender_script}"
                "$<TARGET_FILE_DIR:CGSS_Script>/${blender_script}")
    endif()
endforeach()

if(EXISTS "${CMAKE_SOURCE_DIR}/dev/Md/README.txt")
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/dev/Md/README.txt"
            "$<TARGET_FILE_DIR:CGSS_Script>/README.txt")
endif()

add_custom_command(TARGET CGSS_Script POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:usm>"
        "$<TARGET_FILE_DIR:CGSS_Script>/usm.exe"
    COMMENT "Copying usm.exe next to CGSS_Script.exe")

add_custom_command(TARGET CGSS_Script POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:check_update>"
        "$<TARGET_FILE_DIR:CGSS_Script>/check_update.exe"
    COMMENT "Copying check_update.exe next to CGSS_Script.exe")

# 工程根目录有 ffmpeg.exe 就一起拷到 exe 旁边（CG/USM 解包转 mp4 用）
if(EXISTS "${CMAKE_SOURCE_DIR}/dev/lib/ffmpeg/ffmpeg.exe")
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/dev/lib/ffmpeg/ffmpeg.exe
            $<TARGET_FILE_DIR:CGSS_Script>/ffmpeg.exe
        COMMENT "Copying ffmpeg.exe next to CGSS_Script.exe")
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/dev/lib/stage_live_map.csv")
    add_custom_command(TARGET CGSS_Script POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/dev/lib/stage_live_map.csv
            $<TARGET_FILE_DIR:CGSS_Script>/stage_live_map.csv
        COMMENT "Copying Master3dLive stage mapping next to CGSS_Script")
endif()

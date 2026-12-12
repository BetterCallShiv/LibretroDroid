cmake_minimum_required(VERSION 3.13.2)

# now build app's shared lib
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++17 -Wall")

add_definitions("-DVFS_FRONTEND -DHAVE_STRL -DHAVE_CHD -DHAVE_ZLIB -DHAVE_7ZIP -DWANT_RAW_DATA_SECTOR")

# Let's include oboe
set (OBOE_DIR oboe)
add_subdirectory (${OBOE_DIR} oboe)
include_directories (${OBOE_DIR}/include)
include_directories (${OBOE_DIR}/src)

include_directories("libretro/deps/libchdr-override")
include_directories("libretro/libretro-common/include")
include_directories("libretro/deps/lzma")
include_directories("rcheevos/include")
include_directories("rcheevos/src")

set (LIBRETRO_COMMON
        libretro/deps/lzma/7zAlloc.c
        libretro/deps/lzma/7zArcIn.c
        libretro/deps/lzma/7zBuf.c
        libretro/deps/lzma/7zCrc.c
        libretro/deps/lzma/7zCrcOpt.c
        libretro/deps/lzma/7zDec.c
        libretro/deps/lzma/7zStream.c
        libretro/deps/lzma/Bcj2.c
        libretro/deps/lzma/Bra.c
        libretro/deps/lzma/Bra86.c
        libretro/deps/lzma/CpuArch.c
        libretro/deps/lzma/Delta.c
        libretro/deps/lzma/Lzma2Dec.c
        libretro/deps/lzma/LzmaDec.c
        libretro/libretro-common/vfs/vfs_implementation.c
        libretro/libretro-common/string/stdstring.c
        libretro/libretro-common/encodings/encoding_utf.c
        libretro/libretro-common/encodings/encoding_crc32.c
        libretro/libretro-common/file/file_path.c
        libretro/libretro-common/file/file_path_io.c
        libretro/libretro-common/streams/file_stream.c
        libretro/libretro-common/streams/interface_stream.c
        libretro/libretro-common/streams/memory_stream.c
        libretro/libretro-common/streams/trans_stream.c
        libretro/libretro-common/streams/trans_stream_pipe.c
        libretro/libretro-common/streams/trans_stream_zlib.c
        libretro/libretro-common/streams/rzip_stream.c
        libretro/libretro-common/streams/chd_stream.c
        libretro/libretro-common/formats/cdfs/cdfs.c
        libretro/libretro-common/formats/libchdr/libchdr_bitstream.c
        libretro/libretro-common/formats/libchdr/libchdr_cdrom.c
        libretro/libretro-common/formats/libchdr/libchdr_chd.c
        libretro/libretro-common/formats/libchdr/libchdr_huffman.c
        libretro/deps/libchdr/libchdr_lzma.c
        libretro/libretro-common/formats/libchdr/libchdr_zlib.c
        libretro/libretro-common/time/rtime.c
)

file(GLOB_RECURSE RCHEEVOS_SRC
        rcheevos/src/api/*.c
        rcheevos/src/client/*.c
        rcheevos/src/hash/*.c
        rcheevos/src/libretro/*.c
        rcheevos/src/runtime/*.c
        rcheevos/src/util/*.c
)

add_library(libretrodroid SHARED
        libretrodroidjni.h
        libretrodroidjni.cpp
        libretrodroid.h
        libretrodroid.cpp
        log.h
        core.h
        core.cpp
        video.h
        video.cpp
        immersivemode.h
        immersivemode.cpp
        videolayout.h
        videolayout.cpp
        renderers/renderer.h
        renderers/renderer.cpp
        renderers/es3/es3utils.h
        renderers/es3/es3utils.cpp
        renderers/es3/framebufferrenderer.h
        renderers/es3/framebufferrenderer.cpp
        renderers/es2/imagerendereres2.h
        renderers/es2/imagerendereres2.cpp
        renderers/es3/imagerendereres3.h
        renderers/es3/imagerendereres3.cpp
        audio.h
        audio.cpp
        resamplers/resampler.h
        resamplers/linearresampler.h
        resamplers/linearresampler.cpp
        resamplers/sincresampler.h
        resamplers/sincresampler.cpp
        fpssync.h
        fpssync.cpp
        rewindbuffer.h
        rewindbuffer.cpp
        environment.h
        environment.cpp
        input.h
        input.cpp
        shadermanager.h
        shadermanager.cpp
        rumble.h
        rumble.cpp
        rumblestate.h
        rumblestate.cpp
        utils/javautils.h
        utils/javautils.cpp
        utils/utils.cpp
        utils/utils.h
        utils/jnistring.h
        utils/jnistring.cpp
        utils/libretrodroidexception.h
        utils/libretrodroidexception.cpp
        utils/rect.h
        utils/rect.cpp
        utils/glstateguard.h
        errorcodes.h
        errorcodes.cpp
        vfs/vfs.h
        vfs/vfs.cpp
        vfs/vfsinterfacenegotiation.h
        vfs/vfsfile.h
        vfs/vfsfile.cpp
        vfs/fdwrapper.h
        vfs/fdwrapper.cpp
        microphone/microphone.h
        microphone/microphone.cpp
        microphone/microphoneinterface.h
        microphone/microphoneinterface.cpp
        retroachievements.h
        retroachievements.cpp
        sevenzip.h
        sevenzip.cpp
        vulkan/vkloader.h
        vulkan/vkloader.cpp
        vulkan/vkprobe.h
        vulkan/vkprobe.cpp
        vulkan/vkcontext.h
        vulkan/vkcontext.cpp
        vulkan/vkpresenter.h
        vulkan/vkpresenter.cpp
        vulkan/vkvideo.h
        vulkan/vkvideo.cpp
        ${LIBRETRO_COMMON}
        ${RCHEEVOS_SRC}
)

target_compile_definitions(libretrodroid PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)

# Support 16k pages for Android 15
target_link_options(libretrodroid PRIVATE "-Wl,-z,max-page-size=16384")

# add lib dependencies
target_link_libraries(libretrodroid
                      android
                      log 
                      EGL
                      oboe
                      GLESv3
                      z
)

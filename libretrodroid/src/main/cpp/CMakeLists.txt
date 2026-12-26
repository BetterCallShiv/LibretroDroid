cmake_minimum_required(VERSION 3.14)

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

set (ZSTD_DECODER
        libretro/deps/zstd/common/debug.c
        libretro/deps/zstd/common/entropy_common.c
        libretro/deps/zstd/common/error_private.c
        libretro/deps/zstd/common/fse_decompress.c
        libretro/deps/zstd/common/xxhash.c
        libretro/deps/zstd/common/zstd_common.c
        libretro/deps/zstd/decompress/huf_decompress.c
        libretro/deps/zstd/decompress/zstd_ddict.c
        libretro/deps/zstd/decompress/zstd_decompress.c
        libretro/deps/zstd/decompress/zstd_decompress_block.c
)
set_source_files_properties(${ZSTD_DECODER} PROPERTIES COMPILE_DEFINITIONS "ZSTD_DISABLE_ASM")

file(GLOB_RECURSE RCHEEVOS_SRC
        rcheevos/src/api/*.c
        rcheevos/src/client/*.c
        rcheevos/src/hash/*.c
        rcheevos/src/libretro/*.c
        rcheevos/src/runtime/*.c
        rcheevos/src/util/*.c
)

set(GLSLANG_DIR ${ANDROID_NDK}/sources/third_party/shaderc/third_party/glslang)
set(GLSLANG_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/glslang-generated)
file(READ ${GLSLANG_DIR}/CHANGES.md GLSLANG_CHANGES)
string(REGEX MATCH "## ([0-9]+)\\.([0-9]+)\\.([0-9]+)" GLSLANG_VERSION_LINE "${GLSLANG_CHANGES}")
set(major ${CMAKE_MATCH_1})
set(minor ${CMAKE_MATCH_2})
set(patch ${CMAKE_MATCH_3})
set(flavor "")
configure_file(${GLSLANG_DIR}/build_info.h.tmpl ${GLSLANG_GENERATED_DIR}/glslang/build_info.h @ONLY)

add_library(lrd_glslang STATIC
        ${GLSLANG_DIR}/glslang/OSDependent/Unix/ossource.cpp
        ${GLSLANG_DIR}/OGLCompilersDLL/InitializeDll.cpp
        ${GLSLANG_DIR}/glslang/GenericCodeGen/CodeGen.cpp
        ${GLSLANG_DIR}/glslang/GenericCodeGen/Link.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/attribute.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/Constant.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/glslang_tab.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/InfoSink.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/Initialize.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/Intermediate.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/intermOut.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/IntermTraverse.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/iomapper.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/limits.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/linkValidate.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/parseConst.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/ParseContextBase.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/ParseHelper.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/PoolAlloc.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/propagateNoContraction.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/reflection.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/RemoveTree.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/Scan.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/ShaderLang.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/SpirvIntrinsics.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/SymbolTable.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/Versions.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/preprocessor/PpAtom.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/preprocessor/PpContext.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/preprocessor/Pp.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/preprocessor/PpScanner.cpp
        ${GLSLANG_DIR}/glslang/MachineIndependent/preprocessor/PpTokens.cpp
        ${GLSLANG_DIR}/SPIRV/GlslangToSpv.cpp
        ${GLSLANG_DIR}/SPIRV/InReadableOrder.cpp
        ${GLSLANG_DIR}/SPIRV/Logger.cpp
        ${GLSLANG_DIR}/SPIRV/SpvBuilder.cpp
        ${GLSLANG_DIR}/SPIRV/SpvPostProcess.cpp
        ${GLSLANG_DIR}/SPIRV/SpvTools.cpp
        ${GLSLANG_DIR}/SPIRV/disassemble.cpp
        ${GLSLANG_DIR}/SPIRV/doc.cpp
)
target_include_directories(lrd_glslang
        PUBLIC ${GLSLANG_DIR}
        PRIVATE ${GLSLANG_DIR}/glslang/MachineIndependent ${GLSLANG_GENERATED_DIR}
)
target_compile_definitions(lrd_glslang PRIVATE GLSLANG_OSINCLUDE_UNIX)
target_compile_options(lrd_glslang PRIVATE -fno-exceptions -fno-rtti -w -Os -ffunction-sections -fdata-sections)

add_library(libretrodroid SHARED
        libretrodroidjni.h
        libretrodroidjni.cpp
        libretrodroid.h
        libretrodroid.cpp
        log.h
        log.cpp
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
        sensors/sensorinterface.h
        sensors/sensorinterface.cpp
        retroachievements.h
        retroachievements.cpp
        discimage.h
        discimage.cpp
        sevenzip.h
        sevenzip.cpp
        chdreader.h
        chdreader.cpp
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
        vulkan/vkshadercompiler.h
        vulkan/vkshadercompiler.cpp
        vulkan/vkfilterchain.h
        vulkan/vkfilterchain.cpp
        vulkan/vkimmersive.h
        vulkan/vkimmersive.cpp
        ${LIBRETRO_COMMON}
        ${ZSTD_DECODER}
        ${RCHEEVOS_SRC}
)

target_compile_definitions(libretrodroid PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR)

# Support 16k pages for Android 15
target_link_options(libretrodroid PRIVATE "-Wl,-z,max-page-size=16384")

if(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    add_subdirectory(adrenotools)
    foreach(hook_target hook_impl main_hook file_redirect_hook gsl_alloc_hook)
        target_link_options(${hook_target} PRIVATE "-Wl,-z,max-page-size=16384")
    endforeach()
    target_compile_definitions(libretrodroid PRIVATE LIBRETRODROID_HAS_ADRENOTOOLS=1)
    set(ADRENOTOOLS_LIB adrenotools)
else()
    target_compile_definitions(libretrodroid PRIVATE LIBRETRODROID_HAS_ADRENOTOOLS=0)
    set(ADRENOTOOLS_LIB)
endif()

# add lib dependencies
target_link_libraries(libretrodroid
                      android
                      log 
                      EGL
                      oboe
                      GLESv3
                      z
                      lrd_glslang
                      ${ADRENOTOOLS_LIB}
)

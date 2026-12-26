// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <errno.h>
#include <dlfcn.h>
#include <mutex>
#include <unistd.h>
#include <fcntl.h>
#include <android/dlext.h>
#include <android/log.h>
#include <android/api-level.h>
#include <sys/mman.h>
#include "elf_soname_patcher.h"
#include "android_linker_ns.h"

using loader_android_create_namespace_t = android_namespace_t *(*)(const char *, const char *, const char *, uint64_t, const char *, android_namespace_t *, const void *);
static loader_android_create_namespace_t loader_android_create_namespace;

static std::once_flag resolve_once;
static bool lib_loaded;

static void resolve_linker_symbols();

static void ensure_linker_symbols_resolved() {
    std::call_once(resolve_once, resolve_linker_symbols);
}


/* Public API */
bool linkernsbypass_load_status() {
    ensure_linker_symbols_resolved();
    return lib_loaded;
}

struct android_namespace_t *android_create_namespace(const char *name,
                                                     const char *ld_library_path,
                                                     const char *default_library_path,
                                                     uint64_t type,
                                                     const char *permitted_when_isolated_path,
                                                     android_namespace_t *parent_namespace) {
    ensure_linker_symbols_resolved();
    if (!loader_android_create_namespace)
        return nullptr;
    auto caller{__builtin_return_address(0)};
    return loader_android_create_namespace(name, ld_library_path, default_library_path, type,
                                           permitted_when_isolated_path, parent_namespace, caller);
}

struct android_namespace_t *android_create_namespace_escape(const char *name,
                                                            const char *ld_library_path,
                                                            const char *default_library_path,
                                                            uint64_t type,
                                                            const char *permitted_when_isolated_path,
                                                            android_namespace_t *parent_namespace) {
    ensure_linker_symbols_resolved();
    if (!loader_android_create_namespace)
        return nullptr;
    auto caller{reinterpret_cast<void *>(&dlopen)};
    return loader_android_create_namespace(name, ld_library_path, default_library_path, type,
                                           permitted_when_isolated_path, parent_namespace, caller);
}

android_get_exported_namespace_t android_get_exported_namespace;

android_link_namespaces_all_libs_t android_link_namespaces_all_libs;

android_link_namespaces_t android_link_namespaces;

bool linkernsbypass_link_namespace_to_default_all_libs(android_namespace_t *to) {
    ensure_linker_symbols_resolved();
    if (!android_link_namespaces_all_libs || !loader_android_create_namespace)
        return false;
    // Creating a shared namespace with the default parent will give a copy of the default namespace that we can actually access
    // This is needed since there is no way to access a direct handle to the default namespace as it's not exported
    static auto defaultNs{android_create_namespace_escape("default_copy", nullptr, nullptr, ANDROID_NAMESPACE_TYPE_SHARED, nullptr, nullptr)};
    if (!defaultNs)
        return false;
    return android_link_namespaces_all_libs(to, defaultNs);
}

void *linkernsbypass_namespace_dlopen(const char *filename, int flags, android_namespace_t *ns) {
    android_dlextinfo extInfo{
        .flags = ANDROID_DLEXT_USE_NAMESPACE,
        .library_namespace = ns
    };

    return android_dlopen_ext(filename, flags, &extInfo);
}

#ifndef __NR_memfd_create
    #if defined(__aarch64__)
        #define __NR_memfd_create 279
    #else
        #error Unsupported target architecture!
    #endif
#endif

void *linkernsbypass_namespace_dlopen_unique(const char *libPath, const char *libTargetDir, int flags, android_namespace_t *ns) {
    std::array<char, PATH_MAX> pathBuf{};

    // Used as a unique ID for overwriting soname and creating target lib files
    static std::atomic<uint16_t> nextTargetId{0};
    const uint16_t targetId = nextTargetId.fetch_add(1, std::memory_order_relaxed);

    int libTargetFd{[&] () {
        if (libTargetDir) {
            snprintf(pathBuf.data(), pathBuf.size(), "%s/%d_%u_patched.so", libTargetDir, getpid(), targetId);
            unlink(pathBuf.data());
            return open(pathBuf.data(), O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
        } else {
            // If memfd isn't supported errno will contain ENOSYS after calling
            errno = 0;
            int fd{static_cast<int>(syscall(__NR_memfd_create, libPath, 0))};
            if (errno == ENOSYS || fd < 0)
                return -1;
            else
                return fd;
        }
    }()};
    if (libTargetFd == -1)
        return nullptr;

    // Partially overwrite soname with 3 digits (replacing lib...) to make sure a cached so isn't loaded
    std::array<char, 4> sonameOverwrite{};
    snprintf(sonameOverwrite.data(), sonameOverwrite.size(), "%03u", static_cast<unsigned>(targetId % 1000u));

    if (!elf_soname_patch(libPath, libTargetFd, sonameOverwrite.data())) {
        close(libTargetFd);
        if (libTargetDir)
            unlink(pathBuf.data());
        return nullptr;
    }

    // Load our patched library into the hook namespace
    android_dlextinfo hookExtInfo{
        .flags = ANDROID_DLEXT_USE_NAMESPACE | ANDROID_DLEXT_USE_LIBRARY_FD,
        .library_fd = libTargetFd,
        .library_namespace = ns
    };

    // Make a path that looks about right
    std::array<char, 32> fdPath{};
    snprintf(fdPath.data(), fdPath.size(), "/proc/self/fd/%d", libTargetFd);

    void *handle = android_dlopen_ext(fdPath.data(), flags, &hookExtInfo);
    close(libTargetFd);
    if (libTargetDir)
        unlink(pathBuf.data());
    return handle;
}

static void *align_ptr(void *ptr) {
    const uintptr_t pageMask = static_cast<uintptr_t>(getpagesize()) - 1;
    return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(ptr) & ~pageMask);
}

/* Private */
static void resolve_linker_symbols() {
    using loader_dlopen_t = void *(*)(const char *, int, const void *);
    constexpr size_t MAX_SCAN_INSTRUCTIONS = 32;

    if (android_get_device_api_level() < 28)
        return;

    const size_t pageSize = static_cast<size_t>(getpagesize());

    // ARM64 specific function walking to locate the internal dlopen handler
    auto loader_dlopen{[pageSize]() -> loader_dlopen_t {
        union BranchLinked {
            uint32_t raw;

            struct {
                int32_t offset : 26; //!< 26-bit branch offset
                uint8_t sig : 6;  //!< 6-bit signature
            };

            bool Verify() const {
                return sig == 0x25;
            }
        };
        static_assert(sizeof(BranchLinked) == 4, "BranchLinked is wrong size");

        void *dlopenAddr = reinterpret_cast<void *>(&dlopen);
        uintptr_t startPage = reinterpret_cast<uintptr_t>(align_ptr(dlopenAddr));
        uintptr_t endAddr = reinterpret_cast<uintptr_t>(dlopenAddr) + MAX_SCAN_INSTRUCTIONS * sizeof(uint32_t);
        uintptr_t endPage = reinterpret_cast<uintptr_t>(align_ptr(reinterpret_cast<void *>(endAddr - 1)));
        size_t protectLen = (endPage - startPage) + pageSize;

        // Some devices ship with --X mapping for executables so ensure read access without PROT_WRITE
        mprotect(reinterpret_cast<void *>(startPage), protectLen, PROT_READ | PROT_EXEC);

        // dlopen is just a wrapper for __loader_dlopen that passes the return address as the third arg
        auto blInstr{reinterpret_cast<const BranchLinked *>(dlopenAddr)};
        for (size_t i = 0; i < MAX_SCAN_INSTRUCTIONS; i++) {
            if (blInstr[i].Verify()) {
                return reinterpret_cast<loader_dlopen_t>(
                    reinterpret_cast<uintptr_t>(&blInstr[i]) + static_cast<intptr_t>(blInstr[i].offset) * 4
                );
            }
        }
        return nullptr;
    }()};

    if (!loader_dlopen)
        return;

    // Clear BTI protection on __loader_dlopen's code page (not the stack variable) without requesting PROT_WRITE
    mprotect(align_ptr(reinterpret_cast<void *>(loader_dlopen)), pageSize, PROT_READ | PROT_EXEC);

    // Passing dlopen as a caller address tricks the linker into using the internal unrestricted namespace letting us access libraries that are normally forbidden in the classloader namespace imposed on apps
    auto ldHandle{loader_dlopen("ld-android.so", RTLD_LAZY, reinterpret_cast<void *>(&dlopen))};
    if (!ldHandle)
        return;

    android_link_namespaces_all_libs = reinterpret_cast<android_link_namespaces_all_libs_t>(dlsym(ldHandle, "__loader_android_link_namespaces_all_libs"));
    if (!android_link_namespaces_all_libs)
        return;

    android_link_namespaces = reinterpret_cast<android_link_namespaces_t>(dlsym(ldHandle, "__loader_android_link_namespaces"));
    if (!android_link_namespaces)
        return;

    auto libdlAndroidHandle{loader_dlopen("libdl_android.so", RTLD_LAZY, reinterpret_cast<void *>(&dlopen))};
    if (!libdlAndroidHandle)
        return;

    loader_android_create_namespace = reinterpret_cast<loader_android_create_namespace_t>(dlsym(libdlAndroidHandle, "__loader_android_create_namespace"));
    if (!loader_android_create_namespace)
        return;

    android_get_exported_namespace = reinterpret_cast<android_get_exported_namespace_t>(dlsym(libdlAndroidHandle, "__loader_android_get_exported_namespace"));
    if (!android_get_exported_namespace)
        return;

    // Lib is now safe to use
    lib_loaded = true;
}

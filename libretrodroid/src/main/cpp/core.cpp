/*
 *     Copyright (C) 2019  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include "core.h"
#include "environment.h"

#include "log.h"

namespace libretrodroid {

namespace {

#if defined(__LP64__)
#define LRD_R_SYM(info) ELF64_R_SYM(info)
#define LRD_R_TYPE(info) ELF64_R_TYPE(info)
#else
#define LRD_R_SYM(info) ELF32_R_SYM(info)
#define LRD_R_TYPE(info) ELF32_R_TYPE(info)
#endif

std::string findWritableTempDir() {
    const char* envTmp = std::getenv("TMPDIR");
    if (envTmp != nullptr && envTmp[0] != '\0') {
        return std::string(envTmp);
    }
    const auto& savesDir = Environment::getInstance().getSavesDirectory();
    if (!savesDir.empty()) {
        return savesDir;
    }
    return Environment::getInstance().getSystemDirectory();
}

FILE* androidSafeTmpfile() {
    FILE* fp = ::tmpfile();
    if (fp != nullptr) {
        return fp;
    }

    std::string dir = findWritableTempDir();
    if (dir.empty()) {
        return nullptr;
    }
    if (dir.back() != '/') {
        dir.push_back('/');
    }
    std::string tmpl = dir + "libretrodroid_tmp_XXXXXX";
    std::vector<char> path(tmpl.begin(), tmpl.end());
    path.push_back('\0');

    int fd = ::mkstemp(path.data());
    if (fd < 0) {
        LOGE("androidSafeTmpfile mkstemp failed in %s: errno=%d", dir.c_str(), errno);
        return nullptr;
    }
    ::unlink(path.data());

    FILE* stream = ::fdopen(fd, "w+b");
    if (stream == nullptr) {
        ::close(fd);
    }
    return stream;
}

bool isPatchableRelocType(unsigned long type, bool isPltTable) {
    if (isPltTable) {
        return true;
    }
#if defined(__aarch64__)
    return type == R_AARCH64_JUMP_SLOT || type == R_AARCH64_GLOB_DAT || type == R_AARCH64_ABS64;
#elif defined(__arm__)
    return type == R_ARM_JUMP_SLOT || type == R_ARM_GLOB_DAT || type == R_ARM_ABS32;
#elif defined(__x86_64__)
    return type == R_X86_64_JUMP_SLOT || type == R_X86_64_GLOB_DAT || type == R_X86_64_64;
#elif defined(__i386__)
    return type == R_386_JMP_SLOT || type == R_386_GLOB_DAT || type == R_386_32;
#else
    return false;
#endif
}

template <typename RelT>
int patchRelocEntries(
    uintptr_t baseAddr,
    const RelT* entries,
    size_t byteSize,
    const ElfW(Sym)* symtab,
    const char* strtab,
    bool isPltTable,
    uintptr_t relroPageStart,
    uintptr_t relroPageEnd,
    bool hasRelro
) {
    if (entries == nullptr || symtab == nullptr || strtab == nullptr || byteSize == 0) {
        return 0;
    }
    const size_t pageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    const size_t count = byteSize / sizeof(RelT);
    int patched = 0;

    for (size_t i = 0; i < count; ++i) {
        const auto symIdx = LRD_R_SYM(entries[i].r_info);
        const auto rType = LRD_R_TYPE(entries[i].r_info);
        if (symIdx == 0 || !isPatchableRelocType(rType, isPltTable)) {
            continue;
        }
        const char* symName = strtab + symtab[symIdx].st_name;
        if (std::strcmp(symName, "tmpfile") != 0 && std::strcmp(symName, "tmpfile64") != 0) {
            continue;
        }

        const uintptr_t slotAddr = baseAddr + static_cast<uintptr_t>(entries[i].r_offset);
        const uintptr_t pageStart = slotAddr & ~(pageSize - 1);
        const uintptr_t pageEnd = pageStart + pageSize;

        if (::mprotect(reinterpret_cast<void*>(pageStart), pageSize, PROT_READ | PROT_WRITE) != 0) {
            LOGE("Failed to mprotect tmpfile GOT slot: errno=%d", errno);
            continue;
        }

        auto* slot = reinterpret_cast<uintptr_t*>(slotAddr);
        *slot = reinterpret_cast<uintptr_t>(&androidSafeTmpfile);
        patched++;

        if (hasRelro && pageStart >= relroPageStart && pageEnd <= relroPageEnd) {
            ::mprotect(reinterpret_cast<void*>(pageStart), pageSize, PROT_READ);
        }
    }
    return patched;
}

struct PatchContext {
    uintptr_t targetAddr;
    int patchedCount;
};

int dlIteratePatchTmpfileCallback(struct dl_phdr_info* info, size_t /*size*/, void* data) {
    auto* ctx = static_cast<PatchContext*>(data);
    bool containsTarget = false;
    ElfW(Addr) minVaddr = ~static_cast<ElfW(Addr)>(0);
    ElfW(Addr) maxVaddr = 0;
    const ElfW(Dyn)* dyn = nullptr;
    bool hasRelro = false;
    uintptr_t relroStart = 0;
    uintptr_t relroEnd = 0;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) {
            if (ph.p_vaddr < minVaddr) {
                minVaddr = ph.p_vaddr;
            }
            if (ph.p_vaddr + ph.p_memsz > maxVaddr) {
                maxVaddr = ph.p_vaddr + ph.p_memsz;
            }
            const uintptr_t segStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            const uintptr_t segEnd = segStart + static_cast<uintptr_t>(ph.p_memsz);
            if (ctx->targetAddr >= segStart && ctx->targetAddr < segEnd) {
                containsTarget = true;
            }
        } else if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn)*>(info->dlpi_addr + ph.p_vaddr);
        } else if (ph.p_type == PT_GNU_RELRO) {
            hasRelro = true;
            relroStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            relroEnd = relroStart + static_cast<uintptr_t>(ph.p_memsz);
        }
    }

    if (!containsTarget || dyn == nullptr) {
        return 0;
    }

    auto resolveDynAddr = [&](ElfW(Addr) val) -> uintptr_t {
        if (val >= minVaddr && val < maxVaddr) {
            return static_cast<uintptr_t>(info->dlpi_addr + val);
        }
        return static_cast<uintptr_t>(val);
    };

    const ElfW(Sym)* symtab = nullptr;
    const char* strtab = nullptr;
    uintptr_t jmprel = 0;
    size_t pltrelsz = 0;
    ElfW(Sword) pltrel = 0;
    uintptr_t rela = 0;
    size_t relasz = 0;
    uintptr_t rel = 0;
    size_t relsz = 0;

    for (const ElfW(Dyn)* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = reinterpret_cast<const ElfW(Sym)*>(resolveDynAddr(d->d_un.d_ptr)); break;
            case DT_STRTAB: strtab = reinterpret_cast<const char*>(resolveDynAddr(d->d_un.d_ptr)); break;
            case DT_JMPREL: jmprel = resolveDynAddr(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltrelsz = static_cast<size_t>(d->d_un.d_val); break;
            case DT_PLTREL: pltrel = static_cast<ElfW(Sword)>(d->d_un.d_val); break;
            case DT_RELA: rela = resolveDynAddr(d->d_un.d_ptr); break;
            case DT_RELASZ: relasz = static_cast<size_t>(d->d_un.d_val); break;
            case DT_REL: rel = resolveDynAddr(d->d_un.d_ptr); break;
            case DT_RELSZ: relsz = static_cast<size_t>(d->d_un.d_val); break;
            default: break;
        }
    }

    const size_t pageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    const uintptr_t relroPageStart = hasRelro ? ((relroStart + pageSize - 1) & ~(pageSize - 1)) : 0;
    const uintptr_t relroPageEnd = hasRelro ? (relroEnd & ~(pageSize - 1)) : 0;
    const uintptr_t baseAddr = static_cast<uintptr_t>(info->dlpi_addr);

    if (pltrel == DT_RELA) {
        ctx->patchedCount += patchRelocEntries(
            baseAddr, reinterpret_cast<const ElfW(Rela)*>(jmprel), pltrelsz,
            symtab, strtab, true, relroPageStart, relroPageEnd, hasRelro
        );
    } else if (pltrel == DT_REL) {
        ctx->patchedCount += patchRelocEntries(
            baseAddr, reinterpret_cast<const ElfW(Rel)*>(jmprel), pltrelsz,
            symtab, strtab, true, relroPageStart, relroPageEnd, hasRelro
        );
    }

    ctx->patchedCount += patchRelocEntries(
        baseAddr, reinterpret_cast<const ElfW(Rela)*>(rela), relasz,
        symtab, strtab, false, relroPageStart, relroPageEnd, hasRelro
    );
    ctx->patchedCount += patchRelocEntries(
        baseAddr, reinterpret_cast<const ElfW(Rel)*>(rel), relsz,
        symtab, strtab, false, relroPageStart, relroPageEnd, hasRelro
    );

    return 1;
}

void patchCoreTmpfile(void* retroRunSymbol) {
    if (retroRunSymbol == nullptr) {
        return;
    }
    PatchContext ctx { reinterpret_cast<uintptr_t>(retroRunSymbol), 0 };
    dl_iterate_phdr(dlIteratePatchTmpfileCallback, &ctx);
    if (ctx.patchedCount > 0) {
        LOGI("Patched %d tmpfile slot(s) in loaded libretro core", ctx.patchedCount);
    }
}

} // namespace

Core::Core(const std::string& soCorePath) {
    open(soCorePath);
}

void* get_symbol(void* handle, const char* symbol) {
    ::dlerror();
    void* result = dlsym(handle, symbol);
    if (!result) {
        const char* err = ::dlerror();
        LOGE("Cannot get symbol %s (%s)... Quitting", symbol, err ? err : "unknown error");
        throw std::runtime_error("Missing libretro core symbol");
    }
    return result;
}

void* Core::findSymbol(const char* symbol) const {
    if (libHandle == nullptr) {
        return nullptr;
    }
    return dlsym(libHandle, symbol);
}

void Core::open(const std::string& soCorePath) {
    ::dlerror();
    libHandle = dlopen(soCorePath.c_str(), RTLD_LOCAL | RTLD_LAZY);
    if (!libHandle) {
        const char* err = ::dlerror();
        LOGE("Cannot dlopen library %s: %s", soCorePath.c_str(), err ? err : "unknown error");
        throw std::runtime_error("Cannot dlopen library");
    }
    retro_cheat_reset = (void (*)()) get_symbol(libHandle, "retro_cheat_reset");
    retro_cheat_set = (void (*)(unsigned, bool, const char*)) get_symbol(libHandle, "retro_cheat_set");
    retro_init = (void (*)()) get_symbol(libHandle, "retro_init");
    retro_deinit = (void (*)()) get_symbol(libHandle, "retro_deinit");
    retro_api_version = (unsigned (*)()) get_symbol(libHandle, "retro_api_version");
    retro_get_system_info = (void (*)(struct retro_system_info*)) get_symbol(libHandle, "retro_get_system_info");
    retro_get_system_av_info = (void (*)(struct retro_system_av_info*)) get_symbol(libHandle, "retro_get_system_av_info");
    retro_set_controller_port_device = (void (*)(unsigned, unsigned)) get_symbol(libHandle, "retro_set_controller_port_device");
    retro_reset = (void (*)()) get_symbol(libHandle, "retro_reset");
    retro_run = (void (*)()) get_symbol(libHandle, "retro_run");
    retro_serialize_size = (size_t (*)()) get_symbol(libHandle, "retro_serialize_size");
    retro_serialize = (bool (*)(void*, size_t)) get_symbol(libHandle, "retro_serialize");
    retro_unserialize = (bool (*)(const void*, size_t)) get_symbol(libHandle, "retro_unserialize");
    retro_get_memory_size = (size_t (*)(unsigned)) get_symbol(libHandle, "retro_get_memory_size");
    retro_get_memory_data = (void* (*)(unsigned)) get_symbol(libHandle, "retro_get_memory_data");
    retro_load_game = (bool (*)(const struct retro_game_info*)) get_symbol(libHandle, "retro_load_game");
    retro_unload_game = (void (*)()) get_symbol(libHandle, "retro_unload_game");
    retro_set_video_refresh = (void (*)(retro_video_refresh_t)) get_symbol(libHandle, "retro_set_video_refresh");
    retro_set_environment = (void (*)(retro_environment_t)) get_symbol(libHandle, "retro_set_environment");
    retro_set_audio_sample = (void (*)(retro_audio_sample_t)) get_symbol(libHandle, "retro_set_audio_sample");
    retro_set_audio_sample_batch = (void (*)(retro_audio_sample_batch_t)) get_symbol(libHandle, "retro_set_audio_sample_batch");
    retro_set_input_poll = (void (*)(retro_input_poll_t)) get_symbol(libHandle, "retro_set_input_poll");
    retro_set_input_state = (void (*)(retro_input_state_t)) get_symbol(libHandle, "retro_set_input_state");
    patchCoreTmpfile(reinterpret_cast<void*>(retro_run));
}

void Core::close() {
    if (libHandle) {
        dlclose(libHandle);
        libHandle = nullptr;
    }
}

Core::~Core() {
    close();
}

} //namespace libretrodroid

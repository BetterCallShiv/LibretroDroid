// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws

#include <initializer_list>
#include <cstdint>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <link.h>
#include <elf.h>
#include "elf_soname_patcher.h"

bool elf_soname_patch(const char *libPath, int targetFd, const char *sonamePatch) {
    if (!libPath || !sonamePatch || targetFd < 0)
        return false;

    struct stat libStat{};
    if (stat(libPath, &libStat) != 0 || libStat.st_size <= 0)
        return false;

    const size_t fileSize = static_cast<size_t>(libStat.st_size);
    if (fileSize < sizeof(ElfW(Ehdr)))
        return false;

    if (ftruncate(targetFd, libStat.st_size) == -1)
        return false;

    // Map the memory so we can read our elf into it
    void *mappedRaw = mmap(nullptr, fileSize, PROT_READ | PROT_WRITE, MAP_SHARED, targetFd, 0);
    if (mappedRaw == MAP_FAILED)
        return false;
    auto *mappedLib = reinterpret_cast<uint8_t *>(mappedRaw);

    bool patched = false;
    int libFd{open(libPath, O_RDONLY)};
    if (libFd >= 0) {
        size_t totalRead = 0;
        bool readOk = true;
        while (totalRead < fileSize) {
            ssize_t n = read(libFd, mappedLib + totalRead, fileSize - totalRead);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                readOk = false;
                break;
            }
            if (n == 0) {
                readOk = false;
                break;
            }
            totalRead += static_cast<size_t>(n);
        }
        close(libFd);

        if (readOk) {
            auto *eHdr{reinterpret_cast<ElfW(Ehdr) *>(mappedLib)};
            const size_t shTableBytes = static_cast<size_t>(eHdr->e_shnum) * sizeof(ElfW(Shdr));
            if (eHdr->e_shoff <= fileSize && shTableBytes <= fileSize - eHdr->e_shoff) {
                auto *sHdrEntries{reinterpret_cast<ElfW(Shdr) *>(mappedLib + eHdr->e_shoff)};

                // Iterate over section headers to find the .dynamic section
                for (ElfW(Half) i{}; i < eHdr->e_shnum && !patched; i++) {
                    auto &sHdr{sHdrEntries[i]};
                    if (sHdr.sh_type != SHT_DYNAMIC)
                        continue;
                    if (sHdr.sh_link >= eHdr->e_shnum || sHdr.sh_entsize < sizeof(ElfW(Dyn)))
                        continue;
                    if (sHdr.sh_offset > fileSize || sHdr.sh_size > fileSize - sHdr.sh_offset)
                        continue;

                    auto &strHdr{sHdrEntries[sHdr.sh_link]};
                    if (strHdr.sh_offset > fileSize || strHdr.sh_size > fileSize - strHdr.sh_offset)
                        continue;

                    char *strTab{reinterpret_cast<char *>(mappedLib + strHdr.sh_offset)};
                    const size_t strTabSize = static_cast<size_t>(strHdr.sh_size);
                    auto *dynHdrEntries{reinterpret_cast<ElfW(Dyn) *>(mappedLib + sHdr.sh_offset)};
                    const size_t dynCount = static_cast<size_t>(sHdr.sh_size / sHdr.sh_entsize);

                    // Iterate over .dynamic entries to find DT_SONAME
                    for (size_t k = 0; k < dynCount; k++) {
                        auto &dynHdrEntry{dynHdrEntries[k]};
                        if (dynHdrEntry.d_tag == DT_SONAME && dynHdrEntry.d_un.d_val < strTabSize) {
                            char *soname{strTab + dynHdrEntry.d_un.d_val};
                            const size_t maxLen = strTabSize - static_cast<size_t>(dynHdrEntry.d_un.d_val);

                            // Partially replace the old soname with the soname patch
                            for (size_t charIdx = 0; charIdx < maxLen && soname[charIdx] != 0 && sonamePatch[charIdx] != 0; charIdx++) {
                                soname[charIdx] = sonamePatch[charIdx];
                            }

                            patched = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    munmap(mappedRaw, fileSize);
    return patched;
}

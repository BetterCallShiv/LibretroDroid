/*
 *     Copyright (C) 2026  AlphaLemuroid / LibretroDroid
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 */

#include "sevenzip.h"
#include "log.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

extern "C" {
#include "libretro/deps/lzma/7z.h"
#include "libretro/deps/lzma/7zAlloc.h"
#include "libretro/deps/lzma/7zCrc.h"
#include "libretro/deps/lzma/Bra.h"
#include "libretro/deps/lzma/CpuArch.h"
#include "libretro/deps/lzma/Delta.h"
#include "libretro/deps/lzma/Lzma2Dec.h"
#include "libretro/deps/lzma/LzmaDec.h"
}

namespace libretrodroid {

namespace {

constexpr size_t kLookToReadBufSize = 64 * 1024;
constexpr size_t kStreamInBufSize = 256 * 1024;
constexpr size_t kStreamOutBufSize = 256 * 1024; // Must stay a multiple of 16 for IA64/ARM/ARM64/BCJ alignment.
constexpr size_t kFilterTailScratch = 64;
constexpr UInt64 kMaxFallbackFolderBytes = 128ull * 1024ull * 1024ull;

constexpr UInt32 kMethodCopy = 0x0;
constexpr UInt32 kMethodDelta = 0x3;
constexpr UInt32 kMethodARM64 = 0xa;
constexpr UInt32 kMethodLZMA2 = 0x21;
constexpr UInt32 kMethodLZMA = 0x30101;
constexpr UInt32 kMethodBCJ = 0x3030103;
constexpr UInt32 kMethodPPC = 0x3030205;
constexpr UInt32 kMethodIA64 = 0x3030401;
constexpr UInt32 kMethodARM = 0x3030501;
constexpr UInt32 kMethodARMT = 0x3030701;
constexpr UInt32 kMethodSPARC = 0x3030805;

std::once_flag g_crcInitOnce;

void ensureCrcTableInitialized() {
    std::call_once(g_crcInitOnce, []() {
        CrcGenerateTable();
    });
}

struct FdSeekInStream {
    ISeekInStream vt;
    int fd = -1;
    UInt64 size = 0;
    UInt64 pos = 0;

    static SRes readCallback(ISeekInStreamPtr pp, void* buf, size_t* size) {
        auto* self = const_cast<FdSeekInStream*>(reinterpret_cast<const FdSeekInStream*>(pp));
        if (!self || !size) return SZ_ERROR_PARAM;
        if (*size == 0 || self->pos >= self->size) {
            *size = 0;
            return SZ_OK;
        }

        const UInt64 avail = self->size - self->pos;
        const size_t toRead = static_cast<size_t>(std::min<UInt64>(*size, avail));
        auto* dst = static_cast<uint8_t*>(buf);
        size_t done = 0;
        while (done < toRead) {
            ssize_t n = pread(self->fd, dst + done, toRead - done, static_cast<off64_t>(self->pos + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                *size = done;
                return SZ_ERROR_READ;
            }
            if (n == 0) {
                break;
            }
            done += static_cast<size_t>(n);
        }
        self->pos += done;
        *size = done;
        return SZ_OK;
    }

    static SRes seekCallback(ISeekInStreamPtr pp, Int64* pos, ESzSeek origin) {
        auto* self = const_cast<FdSeekInStream*>(reinterpret_cast<const FdSeekInStream*>(pp));
        if (!self || !pos) return SZ_ERROR_PARAM;
        Int64 next = 0;
        switch (origin) {
            case SZ_SEEK_SET:
                next = *pos;
                break;
            case SZ_SEEK_CUR:
                next = static_cast<Int64>(self->pos) + *pos;
                break;
            case SZ_SEEK_END:
                next = static_cast<Int64>(self->size) + *pos;
                break;
            default:
                return SZ_ERROR_PARAM;
        }
        if (next < 0) {
            return SZ_ERROR_FAIL;
        }
        self->pos = static_cast<UInt64>(next);
        *pos = next;
        return SZ_OK;
    }
};

std::string normalizeSlashes(const std::string& input) {
    std::string out = input;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string utf16ToUtf8(const std::vector<UInt16>& utf16) {
    std::string out;
    out.reserve(utf16.size());
    for (size_t i = 0; i < utf16.size(); ++i) {
        uint32_t cp = utf16[i];
        if (cp == 0) break;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < utf16.size()) {
            uint32_t low = utf16[i + 1];
            if (low >= 0xDC00u && low <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::string getEntryUtf8Name(const CSzArEx& db, UInt32 index) {
    const size_t len = SzArEx_GetFileNameUtf16(&db, index, nullptr);
    if (len == 0) return "";
    std::vector<UInt16> buf(len);
    SzArEx_GetFileNameUtf16(&db, index, buf.data());
    return normalizeSlashes(utf16ToUtf8(buf));
}

bool sanitizeRelativeEntryPath(const std::string& rawName, std::string& outSafePath) {
    if (rawName.empty() || rawName.find('\0') != std::string::npos) {
        return false;
    }
    std::string norm = normalizeSlashes(rawName);
    if (norm.size() >= 2 && std::isalpha(static_cast<unsigned char>(norm[0])) && norm[1] == ':') {
        return false;
    }
    while (!norm.empty() && norm.front() == '/') {
        norm.erase(0, 1);
    }
    while (!norm.empty() && norm.back() == '/') {
        norm.pop_back();
    }
    if (norm.empty()) {
        return false;
    }

    std::vector<std::string> cleanSegments;
    size_t start = 0;
    while (start <= norm.size()) {
        size_t slash = norm.find('/', start);
        std::string segment = (slash == std::string::npos)
            ? norm.substr(start)
            : norm.substr(start, slash - start);
        if (segment == "..") {
            return false;
        }
        if (segment == ".") {
            if (slash == std::string::npos) break;
            start = slash + 1;
            continue;
        }
        if (!segment.empty()) {
            cleanSegments.push_back(std::move(segment));
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (cleanSegments.empty()) {
        return false;
    }

    outSafePath.clear();
    for (size_t i = 0; i < cleanSegments.size(); ++i) {
        if (i > 0) outSafePath.push_back('/');
        outSafePath += cleanSegments[i];
    }
    return true;
}

bool ensureParentDirectories(const std::string& filePath) {
    const size_t lastSlash = filePath.find_last_of('/');
    if (lastSlash == std::string::npos || lastSlash == 0) {
        return true;
    }
    std::string dirPath = filePath.substr(0, lastSlash);
    size_t pos = 0;
    if (dirPath[0] == '/') pos = 1;

    while (pos <= dirPath.size()) {
        size_t nextSlash = dirPath.find('/', pos);
        std::string prefix = (nextSlash == std::string::npos)
            ? dirPath
            : dirPath.substr(0, nextSlash);
        if (!prefix.empty()) {
            if (mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
        if (nextSlash == std::string::npos) break;
        pos = nextSlash + 1;
    }
    return true;
}

bool writeAll(int fd, const uint8_t* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t written = write(fd, data + offset, len - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) {
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

class SevenZipArchiveHandle {
public:
    CSzArEx db{};
    CLookToRead2 lookStream{};
    FdSeekInStream seekStream{};
    ISzAlloc allocImp{ SzAlloc, SzFree };
    ISzAlloc allocTempImp{ SzAllocTemp, SzFreeTemp };
    bool opened = false;

    SevenZipArchiveHandle() {
        ensureCrcTableInitialized();
        SzArEx_Init(&db);
        lookStream.vt.Look = nullptr;
        lookStream.buf = nullptr;
    }

    ~SevenZipArchiveHandle() {
        if (opened) {
            SzArEx_Free(&db, &allocImp);
            opened = false;
        }
        if (lookStream.buf) {
            ISzAlloc_Free(&allocImp, lookStream.buf);
            lookStream.buf = nullptr;
        }
        if (seekStream.fd >= 0) {
            close(seekStream.fd);
            seekStream.fd = -1;
        }
    }

    bool openFd(int rawFd, std::string& outError) {
        if (rawFd < 0) {
            outError = "Invalid file descriptor";
            return false;
        }
        int dupFd = dup(rawFd);
        if (dupFd < 0) {
            outError = "dup() failed for 7z descriptor";
            return false;
        }
        off64_t endOff = lseek64(dupFd, 0, SEEK_END);
        if (endOff <= 0) {
            close(dupFd);
            outError = (endOff < 0 && errno == ESPIPE)
                ? "7z descriptor is not seekable"
                : "Empty or invalid 7z file descriptor";
            return false;
        }

        seekStream.vt.Read = FdSeekInStream::readCallback;
        seekStream.vt.Seek = FdSeekInStream::seekCallback;
        seekStream.fd = dupFd;
        seekStream.size = static_cast<UInt64>(endOff);
        seekStream.pos = 0;

        LookToRead2_CreateVTable(&lookStream, False);
        lookStream.realStream = &seekStream.vt;
        lookStream.bufSize = kLookToReadBufSize;
        lookStream.buf = static_cast<Byte*>(ISzAlloc_Alloc(&allocImp, lookStream.bufSize));
        if (!lookStream.buf) {
            outError = "Out of memory allocating 7z read buffer";
            return false;
        }
        LookToRead2_INIT(&lookStream);

        const SRes res = SzArEx_Open(&db, &lookStream.vt, &allocImp, &allocTempImp);
        if (res != SZ_OK) {
            outError = "SzArEx_Open failed with code " + std::to_string(res);
            return false;
        }
        opened = true;
        return true;
    }

    int64_t findEntryIndex(const std::string& targetName) const {
        std::string normTarget = normalizeSlashes(targetName);
        while (!normTarget.empty() && normTarget.front() == '/') {
            normTarget.erase(0, 1);
        }

        for (UInt32 i = 0; i < db.NumFiles; ++i) {
            if (SzArEx_IsDir(&db, i)) continue;
            std::string candidate = getEntryUtf8Name(db, i);
            if (candidate == targetName || equalsIgnoreCase(candidate, normTarget)) {
                return static_cast<int64_t>(i);
            }
        }

        const size_t slash = normTarget.find_last_of('/');
        const std::string targetBase = (slash == std::string::npos) ? normTarget : normTarget.substr(slash + 1);
        for (UInt32 i = 0; i < db.NumFiles; ++i) {
            if (SzArEx_IsDir(&db, i)) continue;
            std::string candidate = getEntryUtf8Name(db, i);
            const size_t cSlash = candidate.find_last_of('/');
            const std::string candidateBase = (cSlash == std::string::npos) ? candidate : candidate.substr(cSlash + 1);
            if (equalsIgnoreCase(candidateBase, targetBase)) {
                return static_cast<int64_t>(i);
            }
        }
        return -1;
    }
};

struct StreamFilterState {
    bool enabled = false;
    UInt32 methodId = 0;
    UInt32 bcjX86State = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
    UInt32 pc = 0;
    Byte deltaState[DELTA_STATE_SIZE]{};
    unsigned deltaParam = 1;
    Byte carry[kFilterTailScratch]{};
    size_t carryLen = 0;

    bool init(const CSzCoderInfo& coder, const Byte* propsData) {
        enabled = true;
        methodId = static_cast<UInt32>(coder.MethodID);
        carryLen = 0;
        pc = 0;
        if (methodId == kMethodDelta) {
            if (coder.PropsSize != 1) return false;
            Delta_Init(deltaState);
            deltaParam = static_cast<unsigned>(propsData[coder.PropsOffset]) + 1u;
            return true;
        }
        if (methodId == kMethodARM64) {
            if (coder.PropsSize == 4) {
                pc = GetUi32(propsData + coder.PropsOffset);
            } else if (coder.PropsSize != 0) {
                return false;
            }
            return true;
        }
        if (coder.PropsSize != 0) {
            return false;
        }
        switch (methodId) {
            case kMethodBCJ:
            case kMethodPPC:
            case kMethodIA64:
            case kMethodSPARC:
            case kMethodARM:
            case kMethodARMT:
                return true;
            default:
                return false;
        }
    }

    bool processChunk(
        const Byte* data,
        size_t len,
        bool isFinal,
        const std::function<bool(const Byte*, size_t)>& sink
    ) {
        if (!enabled) {
            return sink(data, len);
        }
        if (methodId == kMethodDelta) {
            std::vector<Byte> temp(data, data + len);
            if (!temp.empty()) {
                Delta_Decode(deltaState, deltaParam, temp.data(), temp.size());
                return sink(temp.data(), temp.size());
            }
            return true;
        }

        std::vector<Byte> work;
        work.reserve(carryLen + len);
        if (carryLen > 0) {
            work.insert(work.end(), carry, carry + carryLen);
            carryLen = 0;
        }
        work.insert(work.end(), data, data + len);
        if (work.empty()) {
            return true;
        }

        Byte* processedEnd = work.data();
        switch (methodId) {
            case kMethodBCJ:
                processedEnd = z7_BranchConvSt_X86_Dec(work.data(), work.size(), pc, &bcjX86State);
                break;
            case kMethodARM64:
                processedEnd = z7_BranchConv_ARM64_Dec(work.data(), work.size(), pc);
                break;
            case kMethodARM:
                processedEnd = z7_BranchConv_ARM_Dec(work.data(), work.size(), pc);
                break;
            case kMethodARMT:
                processedEnd = z7_BranchConv_ARMT_Dec(work.data(), work.size(), pc);
                break;
            case kMethodPPC:
                processedEnd = z7_BranchConv_PPC_Dec(work.data(), work.size(), pc);
                break;
            case kMethodSPARC:
                processedEnd = z7_BranchConv_SPARC_Dec(work.data(), work.size(), pc);
                break;
            case kMethodIA64:
                processedEnd = z7_BranchConv_IA64_Dec(work.data(), work.size(), pc);
                break;
            default:
                return false;
        }

        const size_t processed = static_cast<size_t>(processedEnd - work.data());
        if (processed > 0) {
            if (!sink(work.data(), processed)) {
                return false;
            }
            pc += static_cast<UInt32>(processed);
        }

        const size_t remaining = work.size() - processed;
        if (remaining > 0) {
            if (isFinal) {
                return sink(work.data() + processed, remaining);
            }
            if (remaining > kFilterTailScratch) {
                return false;
            }
            memcpy(carry, work.data() + processed, remaining);
            carryLen = remaining;
        }
        return true;
    }

    bool flush(const std::function<bool(const Byte*, size_t)>& sink) {
        if (enabled && carryLen > 0) {
            const bool ok = sink(carry, carryLen);
            carryLen = 0;
            return ok;
        }
        return true;
    }
};

// Decodes folder `folderIndex` sequentially in bounded RAM chunks (~256 KB outBuf).
// `onChunk` returns false to request an intentional early stop (e.g. head/single-file done).
bool streamDecodeFolder(
    SevenZipArchiveHandle& archive,
    UInt32 folderIndex,
    const std::function<bool(const Byte*, size_t)>& onChunk,
    bool& outStoppedEarly,
    std::string& outError
) {
    outStoppedEarly = false;
    const CSzAr& ar = archive.db.db;
    if (folderIndex >= ar.NumFolders) {
        outError = "Invalid 7z folder index";
        return false;
    }

    CSzFolder folder{};
    CSzData sd{};
    const Byte* propsBase = ar.CodersData + ar.FoCodersOffsets[folderIndex];
    sd.Data = propsBase;
    sd.Size = ar.FoCodersOffsets[static_cast<size_t>(folderIndex) + 1] - ar.FoCodersOffsets[folderIndex];

    SRes res = SzGetNextFolderItem(&folder, &sd);
    if (res != SZ_OK || sd.Size != 0 || folder.UnpackStream != ar.FoToMainUnpackSizeIndex[folderIndex]) {
        outError = "Corrupt 7z folder metadata";
        return false;
    }

    const UInt64 folderUnpackSize = SzAr_GetFolderUnpackSize(&ar, folderIndex);
    const UInt64* packPositions = ar.PackPositions + ar.FoStartPackStreamIndex[folderIndex];

    // Inspect coders: handle Copy / LZMA / LZMA2 with optional 1 sequential filter cleanly.
    const bool simpleSingleCoder =
        folder.NumCoders == 1 &&
        folder.NumPackStreams == 1 &&
        folder.NumBonds == 0 &&
        folder.Coders[0].NumStreams == 1 &&
        (folder.Coders[0].MethodID == kMethodCopy ||
         folder.Coders[0].MethodID == kMethodLZMA ||
         folder.Coders[0].MethodID == kMethodLZMA2);

    const bool simpleFilteredCoder =
        folder.NumCoders == 2 &&
        folder.NumPackStreams == 1 &&
        folder.PackStreams[0] == 0 &&
        folder.NumBonds == 1 &&
        folder.Bonds[0].InIndex == 1 &&
        folder.Bonds[0].OutIndex == 0 &&
        folder.Coders[0].NumStreams == 1 &&
        folder.Coders[1].NumStreams == 1 &&
        (folder.Coders[0].MethodID == kMethodCopy ||
         folder.Coders[0].MethodID == kMethodLZMA ||
         folder.Coders[0].MethodID == kMethodLZMA2);

    StreamFilterState filter;
    if (simpleFilteredCoder) {
        if (!filter.init(folder.Coders[1], propsBase)) {
            outError = "Unsupported 7z filter coder";
            return false;
        }
    }

    if (!simpleSingleCoder && !simpleFilteredCoder) {
        // Fallback (e.g. BCJ2) when folder fits cleanly in bounded RAM.
        if (folderUnpackSize > kMaxFallbackFolderBytes) {
            outError = "Unsupported multi-coder 7z folder exceeds memory cap";
            return false;
        }
        const size_t allocSize = static_cast<size_t>(folderUnpackSize);
        auto* rawBuf = static_cast<Byte*>(ISzAlloc_Alloc(&archive.allocTempImp, allocSize == 0 ? 1 : allocSize));
        if (!rawBuf) {
            outError = "Out of memory decoding 7z folder";
            return false;
        }
        res = SzAr_DecodeFolder(
            &ar,
            folderIndex,
            &archive.lookStream.vt,
            archive.db.dataPos,
            rawBuf,
            allocSize,
            &archive.allocTempImp
        );
        if (res != SZ_OK) {
            ISzAlloc_Free(&archive.allocTempImp, rawBuf);
            outError = "SzAr_DecodeFolder failed with code " + std::to_string(res);
            return false;
        }
        size_t offset = 0;
        while (offset < allocSize) {
            const size_t step = std::min(kStreamOutBufSize, allocSize - offset);
            if (!onChunk(rawBuf + offset, step)) {
                outStoppedEarly = true;
                break;
            }
            offset += step;
        }
        ISzAlloc_Free(&archive.allocTempImp, rawBuf);
        return true;
    }

    const CSzCoderInfo& mainCoder = folder.Coders[0];
    const UInt64 packOffset = packPositions[0];
    const UInt64 inTotalSize = packPositions[1] - packOffset;
    res = LookInStream_SeekTo(&archive.lookStream.vt, archive.db.dataPos + packOffset);
    if (res != SZ_OK) {
        outError = "Seek failed on 7z pack stream";
        return false;
    }

    if (folderUnpackSize == 0) {
        return true;
    }

    std::vector<Byte> outBuf(kStreamOutBufSize);
    UInt64 outRemaining = folderUnpackSize;
    UInt64 inRemaining = inTotalSize;

    auto emitFiltered = [&](const Byte* chunk, size_t chunkLen, bool isFinal) -> bool {
        bool ok = filter.processChunk(chunk, chunkLen, isFinal, [&](const Byte* outData, size_t outLen) -> bool {
            if (!onChunk(outData, outLen)) {
                outStoppedEarly = true;
                return false;
            }
            return true;
        });
        if (!ok && !outStoppedEarly) {
            outError = "Failed delivering decoded 7z bytes";
        }
        return ok;
    };

    if (mainCoder.MethodID == kMethodCopy) {
        while (outRemaining > 0) {
            size_t step = static_cast<size_t>(std::min<UInt64>(outRemaining, outBuf.size()));
            const SRes readRes = LookInStream_Read(&archive.lookStream.vt, outBuf.data(), step);
            if (readRes != SZ_OK) {
                outError = "Read failed on stored 7z entry";
                return false;
            }
            outRemaining -= step;
            if (!emitFiltered(outBuf.data(), step, outRemaining == 0)) {
                return outStoppedEarly;
            }
        }
        return filter.flush([&](const Byte* d, size_t n) { return onChunk(d, n); });
    }

    std::vector<Byte> inBuf(kStreamInBufSize);
    size_t inAvail = 0;
    size_t inPos = 0;

    if (mainCoder.MethodID == kMethodLZMA) {
        CLzmaDec state{};
        LzmaDec_CONSTRUCT(&state);
        res = LzmaDec_Allocate(&state, propsBase + mainCoder.PropsOffset, mainCoder.PropsSize, &archive.allocTempImp);
        if (res != SZ_OK) {
            outError = "Failed allocating LZMA decoder state";
            return false;
        }
        LzmaDec_Init(&state);

        bool decodeOk = true;
        while (outRemaining > 0) {
            if (inPos == inAvail && inRemaining > 0) {
                size_t toRead = static_cast<size_t>(std::min<UInt64>(inRemaining, inBuf.size()));
                res = LookInStream_Read(&archive.lookStream.vt, inBuf.data(), toRead);
                if (res != SZ_OK) {
                    outError = "Failed reading LZMA stream";
                    decodeOk = false;
                    break;
                }
                inAvail = toRead;
                inPos = 0;
                inRemaining -= toRead;
            }

            SizeT srcLen = inAvail - inPos;
            SizeT destLen = static_cast<SizeT>(std::min<UInt64>(outRemaining, outBuf.size()));
            const ELzmaFinishMode finishMode = (outRemaining <= outBuf.size()) ? LZMA_FINISH_END : LZMA_FINISH_ANY;
            ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;

            res = LzmaDec_DecodeToBuf(&state, outBuf.data(), &destLen, inBuf.data() + inPos, &srcLen, finishMode, &status);
            inPos += srcLen;
            if (res != SZ_OK) {
                outError = "LZMA decode error " + std::to_string(res);
                decodeOk = false;
                break;
            }

            if (destLen > 0) {
                outRemaining -= destLen;
                if (!emitFiltered(outBuf.data(), destLen, outRemaining == 0)) {
                    decodeOk = outStoppedEarly;
                    break;
                }
            }

            if (status == LZMA_STATUS_FINISHED_WITH_MARK) {
                if (outRemaining != 0) {
                    outError = "Unexpected early LZMA EOF";
                    decodeOk = false;
                }
                break;
            }
            if (outRemaining == 0 && inRemaining == 0 && inPos == inAvail &&
                status == LZMA_STATUS_MAYBE_FINISHED_WITHOUT_MARK) {
                break;
            }
            if (srcLen == 0 && destLen == 0) {
                outError = "Stalled LZMA stream";
                decodeOk = false;
                break;
            }
        }
        LzmaDec_Free(&state, &archive.allocTempImp);
        if (!decodeOk) return false;
        return outStoppedEarly ? true : filter.flush([&](const Byte* d, size_t n) { return onChunk(d, n); });
    }

    // LZMA2
    if (mainCoder.PropsSize != 1) {
        outError = "Invalid LZMA2 property length";
        return false;
    }
    CLzma2Dec state{};
    Lzma2Dec_CONSTRUCT(&state);
    res = Lzma2Dec_Allocate(&state, propsBase[mainCoder.PropsOffset], &archive.allocTempImp);
    if (res != SZ_OK) {
        outError = "Failed allocating LZMA2 decoder state";
        return false;
    }
    Lzma2Dec_Init(&state);

    bool decodeOk = true;
    while (outRemaining > 0) {
        if (inPos == inAvail && inRemaining > 0) {
            size_t toRead = static_cast<size_t>(std::min<UInt64>(inRemaining, inBuf.size()));
            res = LookInStream_Read(&archive.lookStream.vt, inBuf.data(), toRead);
            if (res != SZ_OK) {
                outError = "Failed reading LZMA2 stream";
                decodeOk = false;
                break;
            }
            inAvail = toRead;
            inPos = 0;
            inRemaining -= toRead;
        }

        SizeT srcLen = inAvail - inPos;
        SizeT destLen = static_cast<SizeT>(std::min<UInt64>(outRemaining, outBuf.size()));
        const ELzmaFinishMode finishMode = (outRemaining <= outBuf.size()) ? LZMA_FINISH_END : LZMA_FINISH_ANY;
        ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;

        res = Lzma2Dec_DecodeToBuf(&state, outBuf.data(), &destLen, inBuf.data() + inPos, &srcLen, finishMode, &status);
        inPos += srcLen;
        if (res != SZ_OK) {
            outError = "LZMA2 decode error " + std::to_string(res);
            decodeOk = false;
            break;
        }

        if (destLen > 0) {
            outRemaining -= destLen;
            if (!emitFiltered(outBuf.data(), destLen, outRemaining == 0)) {
                decodeOk = outStoppedEarly;
                break;
            }
        }

        if (status == LZMA_STATUS_FINISHED_WITH_MARK) {
            if (outRemaining != 0) {
                outError = "Unexpected early LZMA2 EOF";
                decodeOk = false;
            }
            break;
        }
        if (srcLen == 0 && destLen == 0) {
            outError = "Stalled LZMA2 stream";
            decodeOk = false;
            break;
        }
    }
    Lzma2Dec_Free(&state, &archive.allocTempImp);
    if (!decodeOk) return false;
    return outStoppedEarly ? true : filter.flush([&](const Byte* d, size_t n) { return onChunk(d, n); });
}

struct FolderFileTarget {
    UInt32 fileIndex = 0;
    uint64_t folderRelStart = 0;
    uint64_t size = 0;
    std::string destPath;
    bool verifyCrc = false;
    UInt32 expectedCrc = 0;
    int outFd = -1;
    UInt32 runningCrc = CRC_INIT_VAL;
    uint64_t bytesWritten = 0;
};

} // namespace

bool SevenZipReader::listEntries(int fd, std::vector<SevenZipEntryInfo>& outEntries, std::string& outError) {
    outEntries.clear();
    SevenZipArchiveHandle archive;
    if (!archive.openFd(fd, outError)) {
        return false;
    }

    outEntries.reserve(archive.db.NumFiles);
    for (UInt32 i = 0; i < archive.db.NumFiles; ++i) {
        SevenZipEntryInfo info;
        info.name = getEntryUtf8Name(archive.db, i);
        info.isDirectory = SzArEx_IsDir(&archive.db, i) != 0;
        info.size = SzArEx_GetFileSize(&archive.db, i);
        info.crc = SzBitWithVals_Check(&archive.db.CRCs, i)
            ? static_cast<int64_t>(static_cast<uint64_t>(archive.db.CRCs.Vals[i]) & 0xFFFFFFFFull)
            : -1;
        outEntries.push_back(std::move(info));
    }
    return true;
}

bool SevenZipReader::readEntryHead(
    int fd,
    const std::string& entryName,
    size_t maxBytes,
    std::vector<uint8_t>& outBytes,
    std::string& outError
) {
    outBytes.clear();
    SevenZipArchiveHandle archive;
    if (!archive.openFd(fd, outError)) {
        return false;
    }

    const int64_t targetIdxSigned = archive.findEntryIndex(entryName);
    if (targetIdxSigned < 0) {
        outError = "Entry not found in 7z archive: " + entryName;
        return false;
    }
    const UInt32 targetIdx = static_cast<UInt32>(targetIdxSigned);
    const UInt64 fileSize = SzArEx_GetFileSize(&archive.db, targetIdx);
    const size_t wanted = static_cast<size_t>(std::min<UInt64>(fileSize, static_cast<UInt64>(maxBytes)));
    if (wanted == 0 || archive.db.FileToFolder[targetIdx] == static_cast<UInt32>(-1)) {
        return true;
    }

    const UInt32 folderIndex = archive.db.FileToFolder[targetIdx];
    const UInt64 folderStartPos = archive.db.UnpackPositions[archive.db.FolderToFile[folderIndex]];
    const UInt64 targetStart = archive.db.UnpackPositions[targetIdx] - folderStartPos;
    const UInt64 targetEnd = targetStart + wanted;

    outBytes.reserve(wanted);
    UInt64 folderCursor = 0;
    bool stoppedEarly = false;

    const bool ok = streamDecodeFolder(
        archive,
        folderIndex,
        [&](const Byte* chunk, size_t len) -> bool {
            const UInt64 chunkStart = folderCursor;
            const UInt64 chunkEnd = folderCursor + len;
            folderCursor = chunkEnd;

            if (chunkEnd > targetStart && chunkStart < targetEnd) {
                const UInt64 copyStart = std::max(chunkStart, targetStart);
                const UInt64 copyEnd = std::min(chunkEnd, targetEnd);
                const size_t n = static_cast<size_t>(copyEnd - copyStart);
                const Byte* src = chunk + static_cast<size_t>(copyStart - chunkStart);
                outBytes.insert(outBytes.end(), src, src + n);
            }
            return outBytes.size() < wanted && folderCursor < targetEnd;
        },
        stoppedEarly,
        outError
    );

    return ok;
}

bool SevenZipReader::extractEntry(
    int fd,
    const std::string& entryName,
    const std::string& destFilePath,
    std::string& outError
) {
    SevenZipArchiveHandle archive;
    if (!archive.openFd(fd, outError)) {
        return false;
    }

    const int64_t targetIdxSigned = archive.findEntryIndex(entryName);
    if (targetIdxSigned < 0) {
        outError = "Entry not found in 7z archive: " + entryName;
        return false;
    }
    const UInt32 targetIdx = static_cast<UInt32>(targetIdxSigned);

    if (!ensureParentDirectories(destFilePath)) {
        outError = "Failed creating destination directories for " + destFilePath;
        return false;
    }

    const UInt64 fileSize = SzArEx_GetFileSize(&archive.db, targetIdx);
    const UInt32 folderIndex = archive.db.FileToFolder[targetIdx];

    int outFd = open(destFilePath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (outFd < 0) {
        outError = "Failed opening output file " + destFilePath;
        return false;
    }

    if (fileSize == 0 || folderIndex == static_cast<UInt32>(-1)) {
        close(outFd);
        return true;
    }

    const UInt64 folderStartPos = archive.db.UnpackPositions[archive.db.FolderToFile[folderIndex]];
    const UInt64 targetStart = archive.db.UnpackPositions[targetIdx] - folderStartPos;
    const UInt64 targetEnd = targetStart + fileSize;
    const bool hasCrc = SzBitWithVals_Check(&archive.db.CRCs, targetIdx) != 0;
    const UInt32 expectedCrc = hasCrc ? archive.db.CRCs.Vals[targetIdx] : 0;

    UInt32 runningCrc = CRC_INIT_VAL;
    UInt64 folderCursor = 0;
    UInt64 bytesWritten = 0;
    bool ioError = false;
    bool stoppedEarly = false;

    const bool ok = streamDecodeFolder(
        archive,
        folderIndex,
        [&](const Byte* chunk, size_t len) -> bool {
            const UInt64 chunkStart = folderCursor;
            const UInt64 chunkEnd = folderCursor + len;
            folderCursor = chunkEnd;

            if (chunkEnd > targetStart && chunkStart < targetEnd) {
                const UInt64 copyStart = std::max(chunkStart, targetStart);
                const UInt64 copyEnd = std::min(chunkEnd, targetEnd);
                const size_t n = static_cast<size_t>(copyEnd - copyStart);
                const Byte* src = chunk + static_cast<size_t>(copyStart - chunkStart);
                if (!writeAll(outFd, src, n)) {
                    ioError = true;
                    outError = "Write error extracting " + entryName;
                    return false;
                }
                if (hasCrc) {
                    runningCrc = CrcUpdate(runningCrc, src, n);
                }
                bytesWritten += n;
            }
            return bytesWritten < fileSize && folderCursor < targetEnd;
        },
        stoppedEarly,
        outError
    );

    close(outFd);

    if (ioError || !ok || bytesWritten != fileSize) {
        unlink(destFilePath.c_str());
        if (outError.empty()) {
            outError = "Incomplete extraction for " + entryName;
        }
        return false;
    }

    if (hasCrc && CRC_GET_DIGEST(runningCrc) != expectedCrc) {
        unlink(destFilePath.c_str());
        outError = "CRC32 mismatch extracting " + entryName;
        return false;
    }

    return true;
}

bool SevenZipReader::extractAll(
    int fd,
    const std::string& destDirPath,
    const std::vector<std::string>& ignoredEntries,
    std::vector<std::string>& outRelativePaths,
    std::string& outError
) {
    outRelativePaths.clear();
    SevenZipArchiveHandle archive;
    if (!archive.openFd(fd, outError)) {
        return false;
    }

    std::unordered_set<std::string> ignoredSet;
    for (const auto& ignored : ignoredEntries) {
        std::string norm = normalizeSlashes(ignored);
        std::transform(norm.begin(), norm.end(), norm.begin(), [](unsigned char c) { return std::tolower(c); });
        ignoredSet.insert(std::move(norm));
    }

    std::string baseDir = destDirPath;
    while (baseDir.size() > 1 && baseDir.back() == '/') {
        baseDir.pop_back();
    }
    if (mkdir(baseDir.c_str(), 0755) != 0 && errno != EEXIST) {
        outError = "Failed creating destination directory " + baseDir;
        return false;
    }

    const UInt32 numFolders = archive.db.db.NumFolders;
    std::vector<std::vector<FolderFileTarget>> targetsByFolder(numFolders);
    std::vector<std::string> createdFiles;

    for (UInt32 i = 0; i < archive.db.NumFiles; ++i) {
        if (SzArEx_IsDir(&archive.db, i)) continue;
        const std::string rawName = getEntryUtf8Name(archive.db, i);

        std::string lowerRaw = rawName;
        std::transform(lowerRaw.begin(), lowerRaw.end(), lowerRaw.begin(), [](unsigned char c) { return std::tolower(c); });
        if (ignoredSet.find(lowerRaw) != ignoredSet.end()) {
            continue;
        }

        std::string safeRel;
        if (!sanitizeRelativeEntryPath(rawName, safeRel)) {
            outError = "Blocked unsafe 7z entry path: " + rawName;
            for (const auto& p : createdFiles) unlink(p.c_str());
            return false;
        }

        const std::string fullPath = baseDir + "/" + safeRel;
        if (!ensureParentDirectories(fullPath)) {
            outError = "Failed creating parent directories for " + fullPath;
            for (const auto& p : createdFiles) unlink(p.c_str());
            return false;
        }

        const UInt64 fileSize = SzArEx_GetFileSize(&archive.db, i);
        const UInt32 folderIndex = archive.db.FileToFolder[i];

        if (fileSize == 0 || folderIndex == static_cast<UInt32>(-1)) {
            int emptyFd = open(fullPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (emptyFd < 0) {
                outError = "Failed creating empty 7z entry " + fullPath;
                for (const auto& p : createdFiles) unlink(p.c_str());
                return false;
            }
            close(emptyFd);
            createdFiles.push_back(fullPath);
            outRelativePaths.push_back(safeRel);
            continue;
        }

        if (folderIndex >= numFolders) {
            outError = "Corrupt folder index in 7z";
            for (const auto& p : createdFiles) unlink(p.c_str());
            return false;
        }

        FolderFileTarget target;
        target.fileIndex = i;
        target.folderRelStart = archive.db.UnpackPositions[i] -
            archive.db.UnpackPositions[archive.db.FolderToFile[folderIndex]];
        target.size = fileSize;
        target.destPath = fullPath;
        target.verifyCrc = SzBitWithVals_Check(&archive.db.CRCs, i) != 0;
        target.expectedCrc = target.verifyCrc ? archive.db.CRCs.Vals[i] : 0;
        targetsByFolder[folderIndex].push_back(std::move(target));
        outRelativePaths.push_back(safeRel);
    }

    for (UInt32 folderIdx = 0; folderIdx < numFolders; ++folderIdx) {
        auto& targets = targetsByFolder[folderIdx];
        if (targets.empty()) continue;

        UInt64 folderCursor = 0;
        size_t activeIdx = 0;
        bool writeOrCrcError = false;
        bool stoppedEarly = false;

        auto closeActiveTarget = [&](FolderFileTarget& t) -> bool {
            if (t.outFd >= 0) {
                close(t.outFd);
                t.outFd = -1;
            }
            if (t.bytesWritten != t.size) {
                outError = "Size mismatch extracting " + t.destPath;
                return false;
            }
            if (t.verifyCrc && CRC_GET_DIGEST(t.runningCrc) != t.expectedCrc) {
                outError = "CRC32 mismatch extracting " + t.destPath;
                return false;
            }
            return true;
        };

        const UInt64 lastTargetEnd = targets.back().folderRelStart + targets.back().size;

        const bool ok = streamDecodeFolder(
            archive,
            folderIdx,
            [&](const Byte* chunk, size_t len) -> bool {
                const UInt64 chunkStart = folderCursor;
                const UInt64 chunkEnd = folderCursor + len;
                folderCursor = chunkEnd;

                while (activeIdx < targets.size()) {
                    FolderFileTarget& t = targets[activeIdx];
                    const UInt64 tStart = t.folderRelStart;
                    const UInt64 tEnd = tStart + t.size;

                    if (tEnd <= chunkStart) {
                        if (!closeActiveTarget(t)) {
                            writeOrCrcError = true;
                            return false;
                        }
                        ++activeIdx;
                        continue;
                    }
                    if (tStart >= chunkEnd) {
                        break;
                    }

                    if (t.outFd < 0) {
                        t.outFd = open(t.destPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (t.outFd < 0) {
                            writeOrCrcError = true;
                            outError = "Failed opening output file " + t.destPath;
                            return false;
                        }
                        createdFiles.push_back(t.destPath);
                    }

                    const UInt64 copyStart = std::max(chunkStart, tStart);
                    const UInt64 copyEnd = std::min(chunkEnd, tEnd);
                    const size_t n = static_cast<size_t>(copyEnd - copyStart);
                    const Byte* src = chunk + static_cast<size_t>(copyStart - chunkStart);

                    if (!writeAll(t.outFd, src, n)) {
                        writeOrCrcError = true;
                        outError = "Write error extracting " + t.destPath;
                        return false;
                    }
                    if (t.verifyCrc) {
                        t.runningCrc = CrcUpdate(t.runningCrc, src, n);
                    }
                    t.bytesWritten += n;

                    if (t.bytesWritten == t.size) {
                        if (!closeActiveTarget(t)) {
                            writeOrCrcError = true;
                            return false;
                        }
                        ++activeIdx;
                    } else {
                        break;
                    }
                }
                return activeIdx < targets.size() && folderCursor < lastTargetEnd;
            },
            stoppedEarly,
            outError
        );

        while (activeIdx < targets.size()) {
            if (!closeActiveTarget(targets[activeIdx])) {
                writeOrCrcError = true;
            }
            ++activeIdx;
        }

        if (writeOrCrcError || !ok) {
            for (auto& t : targets) {
                if (t.outFd >= 0) {
                    close(t.outFd);
                    t.outFd = -1;
                }
            }
            for (const auto& p : createdFiles) {
                unlink(p.c_str());
            }
            return false;
        }
    }

    return true;
}

} // namespace libretrodroid

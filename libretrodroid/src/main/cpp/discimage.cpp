/*
 *     Copyright (C) 2026  AlphaLemuroid / LibretroDroid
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


#include "discimage.h"
#include "vfs/fdwrapper.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <optional>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zlib.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

#include "libretro/deps/zstd/zstd.h"
#include "rcheevos/src/hash/aes.h"

extern "C" {
#include "libretro/deps/lzma/7zAlloc.h"
#include "libretro/deps/lzma/Lzma2Dec.h"
#include "libretro/deps/lzma/LzmaDec.h"
}

namespace libretrodroid {

namespace {

constexpr uint8_t CISO_MAGIC[4] = { 'C', 'I', 'S', 'O' };
constexpr uint8_t WBFS_MAGIC[4] = { 'W', 'B', 'F', 'S' };
constexpr uint8_t GCZ_MAGIC[4] = { 0x01, 0xC0, 0x0B, 0xB1 };
constexpr uint8_t RVZ_MAGIC[4] = { 'R', 'V', 'Z', 0x01 };

constexpr size_t CISO_HEADER_SIZE = 0x8000;
constexpr size_t CISO_MAP_OFFSET = 8;
constexpr size_t CISO_MAP_SIZE = CISO_HEADER_SIZE - CISO_MAP_OFFSET;

constexpr uint64_t WII_SECTOR_SIZE = 0x8000;
constexpr uint64_t WII_DISC_SIZE = 143432ULL * 2 * WII_SECTOR_SIZE;
constexpr size_t WII_BLOCK_SIZE = 0x400;
constexpr size_t WII_SECTOR_DATA_SIZE = WII_SECTOR_SIZE - WII_BLOCK_SIZE;
constexpr size_t WII_GROUP_SECTORS = 64;
constexpr size_t WII_GROUP_SIZE = WII_GROUP_SECTORS * WII_SECTOR_SIZE;
constexpr size_t WII_H0_COUNT = 31;
constexpr size_t WII_H1_COUNT = 8;
constexpr size_t WII_H2_COUNT = 8;
constexpr size_t WII_H1_OFFSET = 0x280;
constexpr size_t WII_H2_OFFSET = 0x340;
constexpr size_t WII_DATA_IV_OFFSET = 0x3D0;

constexpr size_t WBFS_HEADER_SIZE = 13;
constexpr uint64_t WBFS_DISC_HEADER_SIZE = 0x100;
constexpr uint8_t WBFS_MIN_SECTOR_SHIFT = 15;
constexpr uint8_t WBFS_MAX_SECTOR_SHIFT = 31;
constexpr size_t WBFS_MAX_PARTS = 10;

constexpr uint64_t GCZ_HEADER_SIZE = 32;
constexpr uint64_t GCZ_POINTER_SIZE = 8;
constexpr uint64_t GCZ_CHECKSUM_SIZE = 4;
constexpr uint64_t GCZ_STORED_FLAG = 1ULL << 63;
constexpr uint32_t GCZ_MAX_BLOCK_SIZE = 32 * 1024 * 1024;
constexpr uint32_t GCZ_BLOCK_MARGIN = 64;

constexpr uint32_t RVZ_VERSION = 0x01000000;
constexpr uint32_t RVZ_OLDEST_VERSION = 0x00030000;
constexpr size_t RVZ_HEADER_SIZE = 0x48;
constexpr size_t RVZ_HEADER_HASH_OFFSET = 0x34;
constexpr size_t RVZ_INFO_MIN_SIZE = 0xD5;
constexpr size_t RVZ_INFO_MAX_SIZE = 0x10000;
constexpr size_t RVZ_COMPRESSOR_DATA_SIZE = 7;
constexpr size_t RVZ_DISC_HEADER_SIZE = 0x80;
constexpr size_t RVZ_PARTITION_ENTRY_SIZE = 0x30;
constexpr size_t RVZ_PARTITION_DATA_OFFSET = 0x10;
constexpr size_t RVZ_PARTITION_DATA_SIZE = 0x10;
constexpr size_t RVZ_REGION_ENTRY_SIZE = 0x18;
constexpr size_t RVZ_GROUP_ENTRY_SIZE = 0x0C;
constexpr size_t RVZ_MAX_TABLE_SIZE = 16 * 1024 * 1024;
constexpr uint32_t RVZ_MAX_CHUNK_SIZE = 32 * 1024 * 1024;
constexpr uint32_t RVZ_HIGH_BIT = 0x80000000;

constexpr uint32_t RVZ_COMPRESSION_NONE = 0;
constexpr uint32_t RVZ_COMPRESSION_LZMA = 3;
constexpr uint32_t RVZ_COMPRESSION_LZMA2 = 4;
constexpr uint32_t RVZ_COMPRESSION_ZSTD = 5;

constexpr size_t SHA1_SIZE = 20;
constexpr size_t SHA1_BLOCK_SIZE = 64;

constexpr size_t RVZ_EXCEPTION_COUNT_SIZE = 2;
constexpr size_t RVZ_EXCEPTION_SIZE = 2 + SHA1_SIZE;
constexpr size_t RVZ_MAX_EXCEPTIONS = (WII_BLOCK_SIZE + SHA1_SIZE - 1) / SHA1_SIZE * WII_GROUP_SECTORS;
constexpr size_t RVZ_EXCEPTION_ALIGNMENT = 4;
constexpr size_t RVZ_MAX_EXCEPTION_LIST_SIZE =
    RVZ_EXCEPTION_COUNT_SIZE + RVZ_MAX_EXCEPTIONS * RVZ_EXCEPTION_SIZE + RVZ_EXCEPTION_ALIGNMENT;

constexpr uint8_t GAMECUBE_MAGIC[4] = { 0xC2, 0x33, 0x9F, 0x3D };
constexpr int64_t GAMECUBE_MAGIC_OFFSET = 0x1C;
constexpr int64_t GAMECUBE_DOL_POINTER_OFFSET = 0x420;
constexpr size_t DOL_HEADER_SIZE = 0xD8;
constexpr size_t DOL_SIZES_OFFSET = 0x90;
constexpr size_t DOL_SEGMENT_COUNT = 18;
constexpr uint32_t DOL_MAX_SEGMENT_SIZE = 64 * 1024 * 1024;

constexpr size_t MAX_PLAYLIST_SIZE = 64 * 1024;

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t readBe64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBe32(p)) << 32) | readBe32(p + 4);
}

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readLe64(const uint8_t* p) {
    return static_cast<uint64_t>(readLe32(p)) | (static_cast<uint64_t>(readLe32(p + 4)) << 32);
}

void writeBe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

uint32_t rotateLeft(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

void addSha1Block(std::array<uint32_t, 5>& state, const uint8_t* block) {
    uint32_t words[80];
    for (int i = 0; i < 16; ++i) {
        words[i] = readBe32(block + i * 4);
    }
    for (int i = 16; i < 80; ++i) {
        words[i] = rotateLeft(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
    }
    auto [a, b, c, d, e] = state;
    for (int i = 0; i < 80; ++i) {
        uint32_t mix;
        if (i < 20) {
            mix = ((b & c) | (~b & d)) + 0x5A827999;
        } else if (i < 40) {
            mix = (b ^ c ^ d) + 0x6ED9EBA1;
        } else if (i < 60) {
            mix = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC;
        } else {
            mix = (b ^ c ^ d) + 0xCA62C1D6;
        }
        const uint32_t next = rotateLeft(a, 5) + mix + e + words[i];
        e = d;
        d = c;
        c = rotateLeft(b, 30);
        b = a;
        a = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

std::array<uint8_t, SHA1_SIZE> sha1(const uint8_t* data, size_t length) {
    std::array<uint32_t, 5> state = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    const size_t tailOffset = length - length % SHA1_BLOCK_SIZE;
    for (size_t offset = 0; offset < tailOffset; offset += SHA1_BLOCK_SIZE) {
        addSha1Block(state, data + offset);
    }
    const size_t tailLength = length - tailOffset;
    uint8_t tail[SHA1_BLOCK_SIZE * 2] = {};
    std::copy(data + tailOffset, data + length, tail);
    tail[tailLength] = 0x80;
    const size_t paddedLength = tailLength + 9 <= SHA1_BLOCK_SIZE ? SHA1_BLOCK_SIZE : SHA1_BLOCK_SIZE * 2;
    const uint64_t bitCount = static_cast<uint64_t>(length) * 8;
    writeBe32(tail + paddedLength - 8, static_cast<uint32_t>(bitCount >> 32));
    writeBe32(tail + paddedLength - 4, static_cast<uint32_t>(bitCount));
    for (size_t offset = 0; offset < paddedLength; offset += SHA1_BLOCK_SIZE) {
        addSha1Block(state, tail + offset);
    }
    std::array<uint8_t, SHA1_SIZE> digest;
    for (size_t i = 0; i < state.size(); ++i) {
        writeBe32(digest.data() + i * 4, state[i]);
    }
    return digest;
}

bool matchesSha1(const uint8_t* data, size_t length, const uint8_t* expected) {
    return memcmp(sha1(data, length).data(), expected, SHA1_SIZE) == 0;
}

void writeSha1(const uint8_t* data, size_t length, uint8_t* target) {
    memcpy(target, sha1(data, length).data(), SHA1_SIZE);
}

using AesKey = std::array<uint8_t, AES_KEYLEN>;

#if defined(__aarch64__)
__attribute__((target("aes")))
void encryptAesCbcWithInstructions(const AES_ctx& context, const uint8_t* iv, uint8_t* data, size_t length) {
    constexpr size_t rounds = AES_keyExpSize / AES_BLOCKLEN - 1;
    uint8x16_t keys[rounds + 1];
    for (size_t i = 0; i <= rounds; ++i) {
        keys[i] = vld1q_u8(context.RoundKey + i * AES_BLOCKLEN);
    }
    uint8x16_t chain = vld1q_u8(iv);
    for (size_t offset = 0; offset < length; offset += AES_BLOCKLEN) {
        chain = veorq_u8(chain, vld1q_u8(data + offset));
        for (size_t i = 0; i < rounds - 1; ++i) {
            chain = vaesmcq_u8(vaeseq_u8(chain, keys[i]));
        }
        chain = veorq_u8(vaeseq_u8(chain, keys[rounds - 1]), keys[rounds]);
        vst1q_u8(data + offset, chain);
    }
}
#endif

void encryptAesCbc(AES_ctx& context, const uint8_t* iv, uint8_t* data, size_t length) {
#if defined(__aarch64__)
    static const bool hasAesInstructions = (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
    if (hasAesInstructions) {
        encryptAesCbcWithInstructions(context, iv, data, length);
        return;
    }
#endif
    uint8_t chain[AES_BLOCKLEN];
    memcpy(chain, iv, sizeof(chain));
    for (size_t offset = 0; offset < length; offset += AES_BLOCKLEN) {
        for (size_t i = 0; i < AES_BLOCKLEN; ++i) {
            chain[i] ^= data[offset + i];
        }
        AES_ctx_set_iv(&context, chain);
        memset(chain, 0, sizeof(chain));
        AES_CTR_xcrypt_buffer(&context, chain, sizeof(chain));
        memcpy(data + offset, chain, sizeof(chain));
    }
}

void addWiiHashes(uint8_t* group) {
    for (size_t sector = 0; sector < WII_GROUP_SECTORS; ++sector) {
        uint8_t* hashes = group + sector * WII_SECTOR_SIZE;
        for (size_t i = 0; i < WII_H0_COUNT; ++i) {
            writeSha1(hashes + (i + 1) * WII_BLOCK_SIZE, WII_BLOCK_SIZE, hashes + i * SHA1_SIZE);
        }
    }
    uint8_t h2[WII_H2_COUNT * SHA1_SIZE];
    for (size_t subgroup = 0; subgroup < WII_H2_COUNT; ++subgroup) {
        uint8_t* sectors = group + subgroup * WII_H1_COUNT * WII_SECTOR_SIZE;
        uint8_t h1[WII_H1_COUNT * SHA1_SIZE];
        for (size_t i = 0; i < WII_H1_COUNT; ++i) {
            writeSha1(sectors + i * WII_SECTOR_SIZE, WII_H0_COUNT * SHA1_SIZE, h1 + i * SHA1_SIZE);
        }
        for (size_t i = 0; i < WII_H1_COUNT; ++i) {
            memcpy(sectors + i * WII_SECTOR_SIZE + WII_H1_OFFSET, h1, sizeof(h1));
        }
        writeSha1(h1, sizeof(h1), h2 + subgroup * SHA1_SIZE);
    }
    for (size_t sector = 0; sector < WII_GROUP_SECTORS; ++sector) {
        memcpy(group + sector * WII_SECTOR_SIZE + WII_H2_OFFSET, h2, sizeof(h2));
    }
}

void encryptWiiGroup(uint8_t* group, const AesKey& key) {
    AES_ctx context;
    AES_init_ctx(&context, key.data());
    const uint8_t hashesIv[AES_BLOCKLEN] = {};
    for (size_t i = 0; i < WII_GROUP_SECTORS; ++i) {
        uint8_t* sector = group + i * WII_SECTOR_SIZE;
        encryptAesCbc(context, hashesIv, sector, WII_BLOCK_SIZE);
        encryptAesCbc(context, sector + WII_DATA_IV_OFFSET, sector + WII_BLOCK_SIZE, WII_SECTOR_DATA_SIZE);
    }
}

class InputFile {
public:
    static std::unique_ptr<InputFile> open(const std::string& path, const DiscImage::FileOpener& openFile) {
        const int fd = openFile(path);
        if (fd < 0) {
            return nullptr;
        }
        std::unique_ptr<InputFile> file(new InputFile(fd));
        struct stat info {};
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0) {
            return nullptr;
        }
        file->fileSize = static_cast<uint64_t>(info.st_size);
        return file;
    }

    uint64_t size() const {
        return fileSize;
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) {
        if (offset > fileSize || length > fileSize - offset) {
            return false;
        }
        size_t done = 0;
        while (done < length) {
            const ssize_t count = pread64(
                descriptor.getFD(),
                buffer + done,
                length - done,
                static_cast<off64_t>(offset + done)
            );
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                return false;
            }
            done += static_cast<size_t>(count);
        }
        return true;
    }

private:
    explicit InputFile(int fd) : descriptor(fd) {}

    FDWrapper descriptor;
    uint64_t fileSize = 0;
};

class PlainImage final : public DiscImage {
public:
    explicit PlainImage(std::unique_ptr<InputFile> input) : file(std::move(input)) {}

protected:
    uint64_t size() const override {
        return file->size();
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) override {
        return file->readAt(offset, buffer, length);
    }

private:
    std::unique_ptr<InputFile> file;
};

class CisoImage final : public DiscImage {
public:
    static std::unique_ptr<DiscImage> create(std::unique_ptr<InputFile> input) {
        std::vector<uint8_t> header(CISO_HEADER_SIZE);
        if (!input->readAt(0, header.data(), header.size())) {
            return nullptr;
        }
        const uint32_t blockSize = readLe32(header.data() + 4);
        if (blockSize == 0) {
            return nullptr;
        }
        std::unique_ptr<CisoImage> image(new CisoImage(std::move(input), blockSize));
        int32_t storedBlocks = 0;
        for (size_t i = 0; i < CISO_MAP_SIZE; ++i) {
            image->blockMap[i] = header[CISO_MAP_OFFSET + i] == 1 ? storedBlocks++ : -1;
        }
        return image;
    }

protected:
    uint64_t size() const override {
        return static_cast<uint64_t>(CISO_MAP_SIZE) * blockSize;
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) override {
        while (length > 0) {
            const uint64_t block = offset / blockSize;
            const uint64_t blockOffset = offset % blockSize;
            const size_t count = static_cast<size_t>(std::min<uint64_t>(length, blockSize - blockOffset));
            const int32_t storedBlock = blockMap[block];
            if (storedBlock < 0) {
                memset(buffer, 0, count);
            } else {
                const uint64_t fileOffset =
                    CISO_HEADER_SIZE + static_cast<uint64_t>(storedBlock) * blockSize + blockOffset;
                if (!file->readAt(fileOffset, buffer, count)) {
                    return false;
                }
            }
            buffer += count;
            offset += count;
            length -= count;
        }
        return true;
    }

private:
    CisoImage(std::unique_ptr<InputFile> input, uint32_t size)
        : file(std::move(input)), blockSize(size), blockMap(CISO_MAP_SIZE) {}

    std::unique_ptr<InputFile> file;
    uint32_t blockSize;
    std::vector<int32_t> blockMap;
};

class WbfsImage final : public DiscImage {
public:
    static std::unique_ptr<DiscImage> create(
        std::unique_ptr<InputFile> input,
        const std::string& path,
        const FileOpener& openFile
    ) {
        uint8_t header[WBFS_HEADER_SIZE];
        if (!input->readAt(0, header, sizeof(header))) {
            return nullptr;
        }
        const uint32_t diskSectorCount = readBe32(header + 4);
        const uint8_t diskSectorShift = header[8];
        const uint8_t sectorShift = header[9];
        const bool hasDisc = header[12] != 0;
        if (!hasDisc ||
            sectorShift < WBFS_MIN_SECTOR_SHIFT ||
            sectorShift > WBFS_MAX_SECTOR_SHIFT ||
            diskSectorShift > sectorShift
        ) {
            return nullptr;
        }

        std::unique_ptr<WbfsImage> image(new WbfsImage(sectorShift));
        const uint64_t expectedSize = static_cast<uint64_t>(diskSectorCount) << diskSectorShift;
        image->addPart(std::move(input));
        while (image->totalSize < expectedSize && image->parts.size() < WBFS_MAX_PARTS) {
            std::string partPath = path;
            partPath.back() = static_cast<char>('0' + image->parts.size());
            auto part = InputFile::open(partPath, openFile);
            if (!part) {
                return nullptr;
            }
            image->addPart(std::move(part));
        }
        if (image->totalSize != expectedSize) {
            return nullptr;
        }

        const uint64_t sectorSize = 1ULL << sectorShift;
        const size_t sectorCount = static_cast<size_t>((WII_DISC_SIZE + sectorSize - 1) >> sectorShift);
        std::vector<uint8_t> table(sectorCount * 2);
        const uint64_t tableOffset = (1ULL << diskSectorShift) + WBFS_DISC_HEADER_SIZE;
        if (!image->readParts(tableOffset, table.data(), table.size())) {
            return nullptr;
        }
        image->sectorMap.resize(sectorCount);
        for (size_t i = 0; i < sectorCount; ++i) {
            image->sectorMap[i] = readBe16(table.data() + i * 2);
        }
        return image;
    }

protected:
    uint64_t size() const override {
        return WII_DISC_SIZE;
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) override {
        const uint64_t sectorSize = 1ULL << sectorShift;
        while (length > 0) {
            const uint64_t sectorOffset = offset & (sectorSize - 1);
            const size_t count = static_cast<size_t>(std::min<uint64_t>(length, sectorSize - sectorOffset));
            const uint64_t storedSector = sectorMap[static_cast<size_t>(offset >> sectorShift)];
            if (storedSector == 0) {
                memset(buffer, 0, count);
            } else if (!readParts((storedSector << sectorShift) + sectorOffset, buffer, count)) {
                return false;
            }
            buffer += count;
            offset += count;
            length -= count;
        }
        return true;
    }

private:
    struct Part {
        std::unique_ptr<InputFile> file;
        uint64_t start;
    };

    explicit WbfsImage(uint8_t shift) : sectorShift(shift) {}

    void addPart(std::unique_ptr<InputFile> file) {
        const uint64_t start = totalSize;
        totalSize += file->size();
        parts.push_back(Part { std::move(file), start });
    }

    bool readParts(uint64_t offset, uint8_t* buffer, size_t length) {
        for (auto& part : parts) {
            if (length == 0) {
                break;
            }
            const uint64_t end = part.start + part.file->size();
            if (offset >= end) {
                continue;
            }
            const size_t count = static_cast<size_t>(std::min<uint64_t>(length, end - offset));
            if (!part.file->readAt(offset - part.start, buffer, count)) {
                return false;
            }
            buffer += count;
            offset += count;
            length -= count;
        }
        return length == 0;
    }

    uint8_t sectorShift;
    uint64_t totalSize = 0;
    std::vector<Part> parts;
    std::vector<uint16_t> sectorMap;
};

class GczImage final : public DiscImage {
public:
    static std::unique_ptr<DiscImage> create(std::unique_ptr<InputFile> input) {
        uint8_t header[GCZ_HEADER_SIZE];
        if (!input->readAt(0, header, sizeof(header))) {
            return nullptr;
        }
        const uint64_t dataSize = readLe64(header + 8);
        const uint64_t discSize = readLe64(header + 16);
        const uint32_t blockSize = readLe32(header + 24);
        const uint32_t blockCount = readLe32(header + 28);
        if (blockSize == 0 || blockSize > GCZ_MAX_BLOCK_SIZE || blockCount == 0) {
            return nullptr;
        }
        if (discSize > static_cast<uint64_t>(blockCount) * blockSize) {
            return nullptr;
        }
        const uint64_t dataOffset =
            GCZ_HEADER_SIZE + static_cast<uint64_t>(blockCount) * (GCZ_POINTER_SIZE + GCZ_CHECKSUM_SIZE);
        if (dataOffset > input->size() || dataSize > input->size() - dataOffset) {
            return nullptr;
        }
        std::unique_ptr<GczImage> image(new GczImage(std::move(input)));
        image->dataOffset = dataOffset;
        image->dataSize = dataSize;
        image->discSize = discSize;
        image->blockSize = blockSize;
        image->blockCount = blockCount;
        image->storedData.resize(blockSize + GCZ_BLOCK_MARGIN);
        image->blockData.resize(blockSize);
        return image;
    }

protected:
    uint64_t size() const override {
        return discSize;
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) override {
        while (length > 0) {
            const uint32_t block = static_cast<uint32_t>(offset / blockSize);
            const size_t blockOffset = static_cast<size_t>(offset % blockSize);
            const size_t count = std::min<size_t>(length, blockSize - blockOffset);
            if (!loadBlock(block)) {
                return false;
            }
            memcpy(buffer, blockData.data() + blockOffset, count);
            buffer += count;
            offset += count;
            length -= count;
        }
        return true;
    }

private:
    explicit GczImage(std::unique_ptr<InputFile> input) : file(std::move(input)) {}

    bool loadBlock(uint32_t block) {
        if (hasLoadedBlock && loadedBlock == block) {
            return true;
        }
        hasLoadedBlock = false;
        if (block >= blockCount) {
            return false;
        }

        const bool isLastBlock = block == blockCount - 1;
        uint8_t pointers[GCZ_POINTER_SIZE * 2];
        const size_t pointersSize = isLastBlock ? GCZ_POINTER_SIZE : sizeof(pointers);
        if (!file->readAt(GCZ_HEADER_SIZE + block * GCZ_POINTER_SIZE, pointers, pointersSize)) {
            return false;
        }
        uint8_t checksum[GCZ_CHECKSUM_SIZE];
        const uint64_t checksumsOffset = GCZ_HEADER_SIZE + blockCount * GCZ_POINTER_SIZE;
        if (!file->readAt(checksumsOffset + block * GCZ_CHECKSUM_SIZE, checksum, sizeof(checksum))) {
            return false;
        }

        const uint64_t pointer = readLe64(pointers);
        const bool isStored = (pointer & GCZ_STORED_FLAG) != 0;
        const uint64_t start = pointer & ~GCZ_STORED_FLAG;
        const uint64_t end = isLastBlock ? dataSize : readLe64(pointers + GCZ_POINTER_SIZE) & ~GCZ_STORED_FLAG;
        if (start >= end || end > dataSize || end - start > storedData.size()) {
            return false;
        }
        const size_t storedSize = static_cast<size_t>(end - start);
        if (isStored && storedSize != blockSize) {
            return false;
        }
        if (!file->readAt(dataOffset + start, storedData.data(), storedSize)) {
            return false;
        }
        if (adler32(1, storedData.data(), static_cast<uInt>(storedSize)) != readLe32(checksum)) {
            return false;
        }

        if (isStored) {
            memcpy(blockData.data(), storedData.data(), blockSize);
        } else {
            uLongf unpackedSize = blockSize;
            const int result = uncompress(
                blockData.data(),
                &unpackedSize,
                storedData.data(),
                static_cast<uLong>(storedSize)
            );
            if (result != Z_OK || unpackedSize != blockSize) {
                return false;
            }
        }
        loadedBlock = block;
        hasLoadedBlock = true;
        return true;
    }

    std::unique_ptr<InputFile> file;
    uint64_t dataOffset = 0;
    uint64_t dataSize = 0;
    uint64_t discSize = 0;
    uint32_t blockSize = 0;
    uint32_t blockCount = 0;
    uint32_t loadedBlock = 0;
    bool hasLoadedBlock = false;
    std::vector<uint8_t> storedData;
    std::vector<uint8_t> blockData;
};

class JunkGenerator {
public:
    static constexpr size_t SEED_WORDS = 17;
    static constexpr size_t SEED_SIZE = SEED_WORDS * sizeof(uint32_t);

    JunkGenerator(const uint8_t* seed, size_t skippedBytes) : position(skippedBytes) {
        std::array<uint32_t, WORD_COUNT> values;
        for (size_t i = 0; i < SEED_WORDS; ++i) {
            values[i] = readBe32(seed + i * sizeof(uint32_t));
        }
        for (size_t i = SEED_WORDS; i < WORD_COUNT; ++i) {
            values[i] = (values[i - 17] << 23) ^ (values[i - 16] >> 9) ^ values[i - 1];
        }
        for (size_t i = 0; i < WORD_COUNT; ++i) {
            uint8_t bytes[sizeof(uint32_t)];
            writeBe32(bytes, (values[i] & 0xFF00FFFF) | ((values[i] >> 2) & 0x00FF0000));
            memcpy(&words[i], bytes, sizeof(bytes));
        }
        for (int i = 0; i < WARM_UP_ROUNDS; ++i) {
            advance();
        }
        while (position >= sizeof(words)) {
            advance();
            position -= sizeof(words);
        }
    }

    void generate(uint8_t* target, size_t length) {
        while (length > 0) {
            if (position == sizeof(words)) {
                advance();
                position = 0;
            }
            const size_t count = std::min(length, sizeof(words) - position);
            memcpy(target, reinterpret_cast<const uint8_t*>(words.data()) + position, count);
            target += count;
            position += count;
            length -= count;
        }
    }

private:
    static constexpr size_t WORD_COUNT = 521;
    static constexpr size_t LAG = 32;
    static constexpr int WARM_UP_ROUNDS = 4;

    void advance() {
        for (size_t i = 0; i < LAG; ++i) {
            words[i] ^= words[i + WORD_COUNT - LAG];
        }
        for (size_t i = LAG; i < WORD_COUNT; ++i) {
            words[i] ^= words[i - LAG];
        }
    }

    std::array<uint32_t, WORD_COUNT> words;
    size_t position;
};

class RvzImage final : public DiscImage {
public:
    static std::unique_ptr<DiscImage> create(std::unique_ptr<InputFile> input) {
        uint8_t header[RVZ_HEADER_SIZE];
        if (!input->readAt(0, header, sizeof(header)) ||
            !matchesSha1(header, RVZ_HEADER_HASH_OFFSET, header + RVZ_HEADER_HASH_OFFSET)
        ) {
            return nullptr;
        }
        const uint32_t version = readBe32(header + 0x04);
        const uint32_t oldestReaderVersion = readBe32(header + 0x08);
        const uint32_t infoSize = readBe32(header + 0x0C);
        const uint64_t fileSize = readBe64(header + 0x2C);
        if (version < RVZ_OLDEST_VERSION ||
            oldestReaderVersion > RVZ_VERSION ||
            infoSize < RVZ_INFO_MIN_SIZE ||
            infoSize > RVZ_INFO_MAX_SIZE ||
            fileSize != input->size()
        ) {
            return nullptr;
        }
        std::vector<uint8_t> info(infoSize);
        if (!input->readAt(RVZ_HEADER_SIZE, info.data(), info.size()) ||
            !matchesSha1(info.data(), info.size(), header + 0x10)
        ) {
            return nullptr;
        }
        std::unique_ptr<RvzImage> image(new RvzImage(std::move(input)));
        image->discSize = readBe64(header + 0x24);
        if (!image->readInfo(info)) {
            return nullptr;
        }
        return image;
    }

protected:
    uint64_t size() const override {
        return discSize;
    }

    bool readAt(uint64_t offset, uint8_t* buffer, size_t length) override {
        while (length > 0) {
            size_t count;
            if (offset < RVZ_DISC_HEADER_SIZE) {
                count = std::min<size_t>(length, RVZ_DISC_HEADER_SIZE - static_cast<size_t>(offset));
                memcpy(buffer, discHeader.data() + offset, count);
            } else {
                const Region* region = findRegion(offset);
                if (!region) {
                    return false;
                }
                count = region->titleKey
                    ? readPartition(*region, offset, buffer, length)
                    : readRaw(*region, offset, buffer, length);
                if (count == 0) {
                    return false;
                }
            }
            buffer += count;
            offset += count;
            length -= count;
        }
        return true;
    }

private:
    struct Region {
        uint64_t start;
        uint64_t end;
        uint64_t firstGroup;
        uint64_t groupCount;
        std::optional<AesKey> titleKey;
    };

    struct Group {
        uint64_t fileOffset;
        size_t storedSize;
        size_t packedSize;
        bool isCompressed;
    };

    struct HashException {
        uint64_t sector;
        size_t offset;
        std::array<uint8_t, SHA1_SIZE> hash;
    };

    struct ZstdDeleter {
        void operator()(ZSTD_DCtx* context) const {
            ZSTD_freeDCtx(context);
        }
    };

    explicit RvzImage(std::unique_ptr<InputFile> input) : file(std::move(input)) {}

    bool readInfo(const std::vector<uint8_t>& info) {
        compression = readBe32(info.data() + 0x04);
        chunkSize = readBe32(info.data() + 0x0C);
        const uint32_t regionCount = readBe32(info.data() + 0xB4);
        const uint64_t regionsOffset = readBe64(info.data() + 0xB8);
        const uint32_t regionsStoredSize = readBe32(info.data() + 0xC0);
        const uint32_t groupCount = readBe32(info.data() + 0xC4);
        const uint64_t groupsOffset = readBe64(info.data() + 0xC8);
        const uint32_t groupsStoredSize = readBe32(info.data() + 0xD0);
        const uint8_t compressorDataSize = info[0xD4];
        const bool isSmallChunk = chunkSize >= WII_SECTOR_SIZE && (chunkSize & (chunkSize - 1)) == 0;
        const bool isLargeChunk = chunkSize != 0 && chunkSize % WII_GROUP_SIZE == 0;
        if (chunkSize > RVZ_MAX_CHUNK_SIZE || (!isSmallChunk && !isLargeChunk)) {
            return false;
        }
        if (compressorDataSize > compressorData.size() || info.size() < RVZ_INFO_MIN_SIZE + compressorDataSize) {
            return false;
        }
        memcpy(discHeader.data(), info.data() + 0x10, discHeader.size());
        memcpy(compressorData.data(), info.data() + RVZ_INFO_MIN_SIZE, compressorDataSize);
        if (!prepareDecoder(compressorDataSize) || !readPartitions(info)) {
            return false;
        }

        std::vector<uint8_t> table;
        if (!readTable(regionsOffset, regionsStoredSize, regionCount, RVZ_REGION_ENTRY_SIZE, table)) {
            return false;
        }
        for (size_t i = 0; i < table.size(); i += RVZ_REGION_ENTRY_SIZE) {
            const uint8_t* entry = table.data() + i;
            const uint64_t start = readBe64(entry);
            const uint64_t length = readBe64(entry + 0x08);
            if (length > UINT64_MAX - start) {
                return false;
            }
            regions.push_back(Region {
                start,
                start + length,
                readBe32(entry + 0x10),
                readBe32(entry + 0x14),
                std::nullopt
            });
        }

        if (!readTable(groupsOffset, groupsStoredSize, groupCount, RVZ_GROUP_ENTRY_SIZE, table)) {
            return false;
        }
        groups.reserve(groupCount);
        for (size_t i = 0; i < table.size(); i += RVZ_GROUP_ENTRY_SIZE) {
            const uint8_t* entry = table.data() + i;
            const uint32_t storedSize = readBe32(entry + 0x04);
            groups.push_back(Group {
                static_cast<uint64_t>(readBe32(entry)) << 2,
                storedSize & ~RVZ_HIGH_BIT,
                readBe32(entry + 0x08),
                (storedSize & RVZ_HIGH_BIT) != 0 && compression != RVZ_COMPRESSION_NONE
            });
        }
        return true;
    }

    bool readPartitions(const std::vector<uint8_t>& info) {
        const size_t count = readBe32(info.data() + 0x90);
        const size_t entrySize = readBe32(info.data() + 0x94);
        const uint64_t offset = readBe64(info.data() + 0x98);
        if (entrySize < RVZ_PARTITION_ENTRY_SIZE || count > RVZ_MAX_TABLE_SIZE / entrySize) {
            return false;
        }
        std::vector<uint8_t> table(count * entrySize);
        if (!file->readAt(offset, table.data(), table.size()) ||
            !matchesSha1(table.data(), table.size(), info.data() + 0xA0)
        ) {
            return false;
        }
        for (size_t i = 0; i < table.size(); i += entrySize) {
            AesKey key;
            memcpy(key.data(), table.data() + i, key.size());
            const uint8_t* first = table.data() + i + RVZ_PARTITION_DATA_OFFSET;
            const uint8_t* second = first + RVZ_PARTITION_DATA_SIZE;
            const uint64_t firstSectors = readBe32(first + 0x04);
            const bool isSplit = firstSectors != 0 && readBe32(second + 0x04) != 0;
            if (isSplit &&
                (firstSectors % WII_GROUP_SECTORS != 0 || readBe32(first) + firstSectors != readBe32(second))
            ) {
                return false;
            }
            for (const uint8_t* data : { first, second }) {
                const uint64_t start = readBe32(data) * WII_SECTOR_SIZE;
                const uint64_t length = readBe32(data + 0x04) * WII_SECTOR_SIZE;
                regions.push_back(Region { start, start + length, readBe32(data + 0x08), readBe32(data + 0x0C), key });
            }
        }
        return true;
    }

    bool prepareDecoder(size_t compressorDataSize) {
        switch (compression) {
            case RVZ_COMPRESSION_NONE:
                return true;
            case RVZ_COMPRESSION_LZMA:
                return compressorDataSize == LZMA_PROPS_SIZE;
            case RVZ_COMPRESSION_LZMA2:
                return compressorDataSize == 1;
            case RVZ_COMPRESSION_ZSTD:
                zstdContext.reset(ZSTD_createDCtx());
                return zstdContext != nullptr;
            default:
                return false;
        }
    }

    bool readTable(
        uint64_t fileOffset,
        size_t storedSize,
        size_t entryCount,
        size_t entrySize,
        std::vector<uint8_t>& table
    ) {
        if (entryCount == 0 || entryCount > RVZ_MAX_TABLE_SIZE / entrySize || storedSize > RVZ_MAX_TABLE_SIZE) {
            return false;
        }
        const Group group { fileOffset, storedSize, 0, compression != RVZ_COMPRESSION_NONE };
        const size_t tableSize = entryCount * entrySize;
        return readStored(group, tableSize, table) && table.size() == tableSize;
    }

    const Region* findRegion(uint64_t offset) const {
        for (const auto& region : regions) {
            if (offset >= region.start && offset < region.end) {
                return &region;
            }
        }
        return nullptr;
    }

    size_t readRaw(const Region& region, uint64_t offset, uint8_t* buffer, size_t length) {
        const uint64_t regionBase = region.start - region.start % WII_SECTOR_SIZE;
        const uint64_t group = (offset - regionBase) / chunkSize;
        const uint64_t groupStart = regionBase + group * chunkSize;
        const size_t groupSize = static_cast<size_t>(std::min<uint64_t>(chunkSize, region.end - groupStart));
        if (!loadGroup(region, group, groupSize)) {
            return 0;
        }
        const size_t groupOffset = static_cast<size_t>(offset - groupStart);
        const size_t count = std::min(length, groupSize - groupOffset);
        memcpy(buffer, groupData.data() + groupOffset, count);
        return count;
    }

    size_t readPartition(const Region& region, uint64_t offset, uint8_t* buffer, size_t length) {
        const uint64_t regionOffset = offset - region.start;
        if (!loadWiiGroup(region, regionOffset / WII_GROUP_SIZE)) {
            return 0;
        }
        const size_t groupOffset = static_cast<size_t>(regionOffset % WII_GROUP_SIZE);
        const uint64_t available = std::min<uint64_t>(region.end - offset, WII_GROUP_SIZE - groupOffset);
        const size_t count = static_cast<size_t>(std::min<uint64_t>(length, available));
        memcpy(buffer, wiiGroupData.data() + groupOffset, count);
        return count;
    }

    bool loadWiiGroup(const Region& region, uint64_t number) {
        if (loadedWiiRegion == &region && loadedWiiGroup == number) {
            return true;
        }
        loadedWiiRegion = nullptr;
        wiiGroupData.assign(WII_GROUP_SIZE, 0);
        std::vector<HashException> exceptions;
        const uint64_t chunkSectors = chunkSize / WII_SECTOR_SIZE;
        const uint64_t regionSectors = (region.end - region.start) / WII_SECTOR_SIZE;
        const uint64_t firstSector = number * WII_GROUP_SECTORS;
        size_t sector = 0;
        while (sector < WII_GROUP_SECTORS && firstSector + sector < regionSectors) {
            const uint64_t group = (firstSector + sector) / chunkSectors;
            const uint64_t groupSector = (firstSector + sector) % chunkSectors;
            const uint64_t groupSectors = std::min(chunkSectors, regionSectors - group * chunkSectors);
            if (!loadGroup(region, group, static_cast<size_t>(groupSectors * WII_SECTOR_DATA_SIZE))) {
                return false;
            }
            const size_t count =
                static_cast<size_t>(std::min<uint64_t>(WII_GROUP_SECTORS - sector, groupSectors - groupSector));
            for (size_t i = 0; i < count; ++i) {
                memcpy(
                    wiiGroupData.data() + (sector + i) * WII_SECTOR_SIZE + WII_BLOCK_SIZE,
                    groupData.data() + (groupSector + i) * WII_SECTOR_DATA_SIZE,
                    WII_SECTOR_DATA_SIZE
                );
            }
            for (const auto& exception : groupExceptions) {
                if (exception.sector >= groupSector && exception.sector < groupSector + count) {
                    exceptions.push_back(exception);
                    exceptions.back().sector = exception.sector - groupSector + sector;
                }
            }
            sector += count;
        }
        addWiiHashes(wiiGroupData.data());
        for (const auto& exception : exceptions) {
            memcpy(
                wiiGroupData.data() + exception.sector * WII_SECTOR_SIZE + exception.offset,
                exception.hash.data(),
                SHA1_SIZE
            );
        }
        encryptWiiGroup(wiiGroupData.data(), *region.titleKey);
        loadedWiiRegion = &region;
        loadedWiiGroup = number;
        return true;
    }

    bool loadGroup(const Region& region, uint64_t number, size_t size) {
        if (loadedRegion == &region && loadedGroup == number) {
            return true;
        }
        loadedRegion = nullptr;
        const uint64_t index = region.firstGroup + number;
        if (number >= region.groupCount || index >= groups.size()) {
            return false;
        }
        const Group& group = groups[static_cast<size_t>(index)];
        const size_t maxSize = static_cast<size_t>(chunkSize) * 2;
        if (group.storedSize > maxSize || group.packedSize > maxSize) {
            return false;
        }
        groupData.resize(size);
        groupExceptions.clear();
        if (group.storedSize == 0) {
            std::fill(groupData.begin(), groupData.end(), 0);
        } else {
            const size_t listCount = region.titleKey ? std::max<size_t>(1, chunkSize / WII_GROUP_SIZE) : 0;
            const size_t contentSize = group.packedSize == 0 ? size : group.packedSize;
            size_t contentStart = 0;
            if (!readStored(group, listCount * RVZ_MAX_EXCEPTION_LIST_SIZE + contentSize, contentData) ||
                !readExceptions(listCount, group.isCompressed, contentStart) ||
                contentData.size() - contentStart != contentSize
            ) {
                return false;
            }
            if (group.packedSize == 0) {
                memcpy(groupData.data(), contentData.data() + contentStart, size);
            } else {
                const uint64_t sectorDataSize = region.titleKey ? WII_SECTOR_DATA_SIZE : WII_SECTOR_SIZE;
                const uint64_t dataOffset = number * (chunkSize / WII_SECTOR_SIZE) * sectorDataSize;
                if (!unpackGroup(contentStart, dataOffset)) {
                    return false;
                }
            }
        }
        loadedRegion = &region;
        loadedGroup = number;
        return true;
    }

    bool readExceptions(size_t listCount, bool isCompressed, size_t& end) {
        size_t position = 0;
        for (size_t list = 0; list < listCount; ++list) {
            if (contentData.size() - position < RVZ_EXCEPTION_COUNT_SIZE) {
                return false;
            }
            const size_t count = readBe16(contentData.data() + position);
            position += RVZ_EXCEPTION_COUNT_SIZE;
            if (count > (contentData.size() - position) / RVZ_EXCEPTION_SIZE) {
                return false;
            }
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* entry = contentData.data() + position;
                const size_t offset = readBe16(entry);
                HashException exception {
                    list * WII_GROUP_SECTORS + offset / WII_BLOCK_SIZE,
                    offset % WII_BLOCK_SIZE,
                    {}
                };
                if (exception.offset > WII_BLOCK_SIZE - SHA1_SIZE) {
                    return false;
                }
                memcpy(exception.hash.data(), entry + 2, SHA1_SIZE);
                groupExceptions.push_back(exception);
                position += RVZ_EXCEPTION_SIZE;
            }
        }
        if (!isCompressed) {
            position += (RVZ_EXCEPTION_ALIGNMENT - position % RVZ_EXCEPTION_ALIGNMENT) % RVZ_EXCEPTION_ALIGNMENT;
        }
        end = position;
        return position <= contentData.size();
    }

    bool unpackGroup(size_t contentStart, uint64_t dataOffset) {
        size_t source = contentStart;
        size_t target = 0;
        while (target < groupData.size()) {
            if (contentData.size() - source < sizeof(uint32_t)) {
                return false;
            }
            const uint32_t segment = readBe32(contentData.data() + source);
            source += sizeof(uint32_t);
            const bool isJunk = (segment & RVZ_HIGH_BIT) != 0;
            const size_t length = segment & ~RVZ_HIGH_BIT;
            const size_t storedLength = isJunk ? JunkGenerator::SEED_SIZE : length;
            if (length > groupData.size() - target || storedLength > contentData.size() - source) {
                return false;
            }
            if (isJunk) {
                const size_t skippedBytes = static_cast<size_t>((dataOffset + target) % WII_SECTOR_SIZE);
                JunkGenerator junk(contentData.data() + source, skippedBytes);
                junk.generate(groupData.data() + target, length);
            } else {
                memcpy(groupData.data() + target, contentData.data() + source, length);
            }
            source += storedLength;
            target += length;
        }
        return source == contentData.size();
    }

    bool readStored(const Group& group, size_t maxSize, std::vector<uint8_t>& target) {
        if (!group.isCompressed) {
            if (group.storedSize > maxSize) {
                return false;
            }
            target.resize(group.storedSize);
            return file->readAt(group.fileOffset, target.data(), target.size());
        }
        storedData.resize(group.storedSize);
        target.resize(maxSize);
        return file->readAt(group.fileOffset, storedData.data(), storedData.size()) && decompress(target);
    }

    bool decompress(std::vector<uint8_t>& target) {
        if (compression == RVZ_COMPRESSION_ZSTD) {
            const size_t result = ZSTD_decompressDCtx(
                zstdContext.get(),
                target.data(),
                target.size(),
                storedData.data(),
                storedData.size()
            );
            if (ZSTD_isError(result)) {
                return false;
            }
            target.resize(result);
            return true;
        }

        const ISzAlloc allocator = { SzAlloc, SzFree };
        SizeT targetSize = target.size();
        SizeT storedSize = storedData.size();
        ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
        SRes result;
        if (compression == RVZ_COMPRESSION_LZMA) {
            result = LzmaDecode(
                target.data(),
                &targetSize,
                storedData.data(),
                &storedSize,
                compressorData.data(),
                LZMA_PROPS_SIZE,
                LZMA_FINISH_END,
                &status,
                &allocator
            );
        } else {
            result = Lzma2Decode(
                target.data(),
                &targetSize,
                storedData.data(),
                &storedSize,
                compressorData[0],
                LZMA_FINISH_END,
                &status,
                &allocator
            );
        }
        if (result != SZ_OK) {
            return false;
        }
        target.resize(targetSize);
        return true;
    }

    std::unique_ptr<InputFile> file;
    std::unique_ptr<ZSTD_DCtx, ZstdDeleter> zstdContext;
    uint64_t discSize = 0;
    uint32_t compression = 0;
    uint32_t chunkSize = 0;
    std::array<uint8_t, RVZ_DISC_HEADER_SIZE> discHeader {};
    std::array<uint8_t, RVZ_COMPRESSOR_DATA_SIZE> compressorData {};
    std::vector<Region> regions;
    std::vector<Group> groups;
    const Region* loadedRegion = nullptr;
    uint64_t loadedGroup = 0;
    const Region* loadedWiiRegion = nullptr;
    uint64_t loadedWiiGroup = 0;
    std::vector<uint8_t> storedData;
    std::vector<uint8_t> contentData;
    std::vector<uint8_t> groupData;
    std::vector<HashException> groupExceptions;
    std::vector<uint8_t> wiiGroupData;
};

bool isPlaylist(const std::string& path) {
    return path.size() >= 4 && strcasecmp(path.c_str() + path.size() - 4, ".m3u") == 0;
}

std::string fileNameOf(const std::string& path) {
    const size_t separator = path.find_last_of("/\\");
    return separator == std::string::npos ? path : path.substr(separator + 1);
}

std::string firstPlaylistEntry(InputFile& playlist) {
    std::string text(static_cast<size_t>(std::min<uint64_t>(playlist.size(), MAX_PLAYLIST_SIZE)), '\0');
    if (!playlist.readAt(0, reinterpret_cast<uint8_t*>(&text[0]), text.size())) {
        return "";
    }
    size_t start = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (start < text.size()) {
        const size_t end = std::min(text.find('\n', start), text.size());
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty() && line.front() != '#') {
            return line;
        }
        start = end + 1;
    }
    return "";
}

std::unique_ptr<InputFile> openFirstDisc(std::string& path, const DiscImage::FileOpener& openFile) {
    auto file = InputFile::open(path, openFile);
    if (!file || !isPlaylist(path)) {
        return file;
    }
    const std::string entry = firstPlaylistEntry(*file);
    if (entry.empty()) {
        return nullptr;
    }
    const std::string folder = path.substr(0, path.size() - fileNameOf(path).size());
    path = entry.front() == '/' ? entry : folder + entry;
    if (auto disc = InputFile::open(path, openFile)) {
        return disc;
    }
    path = folder + fileNameOf(entry);
    return InputFile::open(path, openFile);
}

std::unique_ptr<DiscImage> createImage(const std::string& path, const DiscImage::FileOpener& openFile) {
    std::string discPath = path;
    auto file = openFirstDisc(discPath, openFile);
    if (!file) {
        return nullptr;
    }
    uint8_t magic[4];
    if (!file->readAt(0, magic, sizeof(magic))) {
        return nullptr;
    }
    if (memcmp(magic, CISO_MAGIC, sizeof(magic)) == 0) {
        return CisoImage::create(std::move(file));
    }
    if (memcmp(magic, WBFS_MAGIC, sizeof(magic)) == 0) {
        return WbfsImage::create(std::move(file), discPath, openFile);
    }
    if (memcmp(magic, GCZ_MAGIC, sizeof(magic)) == 0) {
        return GczImage::create(std::move(file));
    }
    if (memcmp(magic, RVZ_MAGIC, sizeof(magic)) == 0) {
        return RvzImage::create(std::move(file));
    }
    return std::unique_ptr<DiscImage>(new PlainImage(std::move(file)));
}

}

std::unique_ptr<DiscImage> DiscImage::open(const std::string& path, const FileOpener& openFile) {
    auto image = createImage(path, openFile);
    if (!image || !image->hasSaneGameCubeExecutable()) {
        return nullptr;
    }
    image->seek(0, SEEK_SET);
    return image;
}

bool DiscImage::readRange(int64_t offset, void* buffer, size_t length) {
    seek(offset, SEEK_SET);
    return read(buffer, length) == length;
}

bool DiscImage::hasSaneGameCubeExecutable() {
    uint8_t magic[4];
    if (!readRange(GAMECUBE_MAGIC_OFFSET, magic, sizeof(magic))) {
        return false;
    }
    if (memcmp(magic, GAMECUBE_MAGIC, sizeof(magic)) != 0) {
        return true;
    }
    uint8_t pointer[4];
    uint8_t header[DOL_HEADER_SIZE];
    if (!readRange(GAMECUBE_DOL_POINTER_OFFSET, pointer, sizeof(pointer)) ||
        !readRange(readBe32(pointer), header, sizeof(header))
    ) {
        return false;
    }
    for (size_t i = 0; i < DOL_SEGMENT_COUNT; ++i) {
        if (readBe32(header + DOL_SIZES_OFFSET + i * 4) > DOL_MAX_SEGMENT_SIZE) {
            return false;
        }
    }
    return true;
}

void DiscImage::seek(int64_t offset, int origin) {
    if (origin == SEEK_CUR) {
        position += offset;
    } else if (origin == SEEK_END) {
        position = static_cast<int64_t>(size()) + offset;
    } else {
        position = offset;
    }
}

int64_t DiscImage::tell() const {
    return position;
}

size_t DiscImage::read(void* buffer, size_t requestedBytes) {
    if (!buffer || requestedBytes == 0) {
        return 0;
    }
    const bool isInRange =
        position >= 0 &&
        static_cast<uint64_t>(position) <= size() &&
        requestedBytes <= size() - static_cast<uint64_t>(position);
    if (failed || !isInRange ||
        !readAt(static_cast<uint64_t>(position), static_cast<uint8_t*>(buffer), requestedBytes)
    ) {
        failed = true;
        memset(buffer, 0, requestedBytes);
        return 0;
    }
    position += static_cast<int64_t>(requestedBytes);
    return requestedBytes;
}

bool DiscImage::hasFailed() const {
    return failed;
}

}

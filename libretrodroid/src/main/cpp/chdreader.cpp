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

#include "chdreader.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

#include "libretro/deps/zstd/zstd.h"
#include "vfs/fdwrapper.h"

extern "C" {
#include "libretro/deps/lzma/7zAlloc.h"
#include "libretro/deps/lzma/LzmaDec.h"
}

namespace libretrodroid {

namespace {

constexpr uint32_t makeTag(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(c) << 8) |
           static_cast<uint32_t>(d);
}

constexpr uint32_t CODEC_ZLIB = makeTag('z', 'l', 'i', 'b');
constexpr uint32_t CODEC_LZMA = makeTag('l', 'z', 'm', 'a');
constexpr uint32_t CODEC_ZSTD = makeTag('z', 's', 't', 'd');
constexpr uint32_t CODEC_HUFFMAN = makeTag('h', 'u', 'f', 'f');
constexpr uint32_t CODEC_FLAC = makeTag('f', 'l', 'a', 'c');
constexpr uint32_t CODEC_CD_ZLIB = makeTag('c', 'd', 'z', 'l');
constexpr uint32_t CODEC_CD_LZMA = makeTag('c', 'd', 'l', 'z');
constexpr uint32_t CODEC_CD_ZSTD = makeTag('c', 'd', 'z', 's');
constexpr uint32_t CODEC_CD_FLAC = makeTag('c', 'd', 'f', 'l');

constexpr size_t HEADER_SIZE = 124;
constexpr size_t MAP_HEADER_SIZE = 16;
constexpr size_t SHA1_SIZE = 20;
constexpr uint32_t CHD_VERSION = 5;
constexpr uint32_t MAX_HUNK_SIZE = 1024 * 1024;
constexpr uint64_t MAX_DISC_SIZE = 64ULL * 1024 * 1024 * 1024;
constexpr uint64_t MAX_HUNK_COUNT = 16 * 1024 * 1024;
constexpr uint32_t MAX_MAP_SIZE = 64 * 1024 * 1024;
constexpr size_t RAW_MAP_ENTRY_SIZE = 4;
constexpr uint32_t MAX_SELF_DEPTH = 8;
constexpr uint32_t MAP_CURSOR_STEP = 1024;

constexpr uint32_t DVD_SECTOR_SIZE = 2048;
constexpr uint32_t CD_FRAME_SIZE = 2448;
constexpr uint32_t CD_SECTOR_SIZE = 2352;
constexpr uint32_t MAX_SECTORS_PER_READ = 64;

constexpr uint32_t META_TRACK = makeTag('C', 'H', 'T', 'R');
constexpr uint32_t META_TRACK_2 = makeTag('C', 'H', 'T', '2');
constexpr uint32_t META_GD_TRACK = makeTag('C', 'H', 'G', 'D');
constexpr size_t META_HEADER_SIZE = 16;
constexpr size_t MAX_META_TEXT_SIZE = 255;
constexpr uint32_t MAX_META_ENTRIES = 200;
constexpr uint32_t TRACK_PADDING = 4;
constexpr uint64_t MAX_TRACK_FRAMES = 10 * 1000 * 1000;

constexpr std::array<uint8_t, LZMA_PROPS_SIZE> LZMA_PROPERTIES = { 0x5D, 0x00, 0x00, 0x10, 0x00 };

enum HunkType : uint8_t {
    TYPE_CODEC_0 = 0,
    TYPE_CODEC_3 = 3,
    TYPE_NONE = 4,
    TYPE_SELF = 5,
    TYPE_PARENT = 6,
    TYPE_REPEAT_SMALL = 7,
    TYPE_REPEAT_LARGE = 8,
    TYPE_SELF_SAME = 9,
    TYPE_SELF_NEXT = 10,
    TYPE_PARENT_SELF = 11,
    TYPE_PARENT_SAME = 12,
    TYPE_PARENT_NEXT = 13,
};

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t readBe48(const uint8_t* p) {
    return (static_cast<uint64_t>(readBe32(p)) << 16) | (static_cast<uint64_t>(p[4]) << 8) | p[5];
}

uint64_t readBe64(const uint8_t* p) {
    return (static_cast<uint64_t>(readBe32(p)) << 32) | readBe32(p + 4);
}

uint16_t crc16(const uint8_t* data, size_t length) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < length; ++i) {
        crc = static_cast<uint16_t>(crc ^ (data[i] << 8));
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<uint16_t>((crc & 0x8000) != 0 ? (crc << 1) ^ 0x1021 : crc << 1);
        }
    }
    return crc;
}

class BitReader {
public:
    BitReader(const uint8_t* source, size_t length) : data(source), bitCount(static_cast<uint64_t>(length) * 8) {}

    uint64_t read(uint32_t count) {
        uint64_t value = 0;
        while (count > 0) {
            const uint32_t used = static_cast<uint32_t>(position & 7);
            const uint32_t taken = std::min(count, 8 - used);
            const uint32_t byte = position < bitCount ? data[position >> 3] : 0;
            value = (value << taken) | ((byte >> (8 - used - taken)) & ((1U << taken) - 1));
            position += taken;
            count -= taken;
        }
        return value;
    }

    uint32_t peek(uint32_t count) {
        const uint64_t start = position;
        const uint32_t value = static_cast<uint32_t>(read(count));
        position = start;
        return value;
    }

    void skip(uint32_t count) {
        position += count;
    }

    void alignToByte() {
        position = (position + 7) & ~static_cast<uint64_t>(7);
    }

    bool isExhausted() const {
        return position > bitCount;
    }

private:
    const uint8_t* data;
    uint64_t bitCount;
    uint64_t position = 0;
};

class HuffmanDecoder {
public:
    HuffmanDecoder(size_t codeCount, uint32_t maxCodeBits) : lengths(codeCount, 0), maxBits(maxCodeBits) {}

    bool importRunLengthTree(BitReader& bits) {
        const uint32_t lengthBits = maxBits >= 16 ? 5 : maxBits >= 8 ? 4 : 3;
        size_t code = 0;
        while (code < lengths.size()) {
            uint32_t length = static_cast<uint32_t>(bits.read(lengthBits));
            if (length != 1) {
                lengths[code++] = static_cast<uint8_t>(length);
                continue;
            }
            length = static_cast<uint32_t>(bits.read(lengthBits));
            if (length == 1) {
                lengths[code++] = 1;
                continue;
            }
            const size_t repeats = static_cast<size_t>(bits.read(lengthBits)) + 3;
            if (repeats > lengths.size() - code) {
                return false;
            }
            std::fill_n(lengths.begin() + static_cast<ptrdiff_t>(code), repeats, static_cast<uint8_t>(length));
            code += repeats;
        }
        return !bits.isExhausted() && buildTable();
    }

    bool importHuffmanTree(BitReader& bits) {
        constexpr uint32_t escape = 7;
        HuffmanDecoder lengthDecoder(24, 6);
        lengthDecoder.lengths[0] = static_cast<uint8_t>(bits.read(3));
        const size_t start = static_cast<size_t>(bits.read(3)) + 1;
        uint32_t length = 0;
        for (size_t i = start; i < lengthDecoder.lengths.size() && length != escape; ++i) {
            length = static_cast<uint32_t>(bits.read(3));
            lengthDecoder.lengths[i] = static_cast<uint8_t>(length == escape ? 0 : length);
        }
        if (!lengthDecoder.buildTable()) {
            return false;
        }

        uint32_t longRepeatBits = 0;
        for (size_t rest = lengths.size() - 9; rest != 0; rest >>= 1) {
            ++longRepeatBits;
        }
        uint8_t last = 0;
        size_t code = 0;
        while (code < lengths.size()) {
            const uint32_t value = lengthDecoder.decode(bits);
            if (value != 0) {
                last = static_cast<uint8_t>(value - 1);
                lengths[code++] = last;
                continue;
            }
            size_t repeats = static_cast<size_t>(bits.read(3)) + 2;
            if (repeats == escape + 2) {
                repeats += static_cast<size_t>(bits.read(longRepeatBits));
            }
            for (; repeats != 0 && code < lengths.size(); --repeats) {
                lengths[code++] = last;
            }
        }
        return !bits.isExhausted() && buildTable();
    }

    uint32_t decode(BitReader& bits) const {
        const Entry& entry = table[bits.peek(maxBits)];
        bits.skip(entry.length);
        return entry.code;
    }

private:
    struct Entry {
        uint16_t code = 0;
        uint8_t length = 0;
    };

    bool buildTable() {
        std::array<uint32_t, 33> starts {};
        for (const uint8_t length : lengths) {
            if (length > maxBits) {
                return false;
            }
            ++starts[length];
        }
        uint32_t current = 0;
        for (uint32_t length = 32; length > 0; --length) {
            const uint32_t total = current + starts[length];
            if (length != 1 && (total & 1) != 0) {
                return false;
            }
            starts[length] = current;
            current = total >> 1;
        }
        table.assign(static_cast<size_t>(1) << maxBits, Entry {});
        for (size_t code = 0; code < lengths.size(); ++code) {
            const uint32_t length = lengths[code];
            if (length == 0) {
                continue;
            }
            const size_t count = static_cast<size_t>(1) << (maxBits - length);
            const size_t first = static_cast<size_t>(starts[length]++) * count;
            if (first + count > table.size()) {
                return false;
            }
            for (size_t i = 0; i < count; ++i) {
                table[first + i].code = static_cast<uint16_t>(code);
                table[first + i].length = static_cast<uint8_t>(length);
            }
        }
        return true;
    }

    std::vector<uint8_t> lengths;
    std::vector<Entry> table;
    uint32_t maxBits;
};

bool inflateRaw(const uint8_t* source, size_t sourceSize, uint8_t* target, size_t targetSize) {
    z_stream stream {};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
        return false;
    }
    stream.next_in = const_cast<Bytef*>(source);
    stream.avail_in = static_cast<uInt>(sourceSize);
    stream.next_out = target;
    stream.avail_out = static_cast<uInt>(targetSize);
    const int result = inflate(&stream, Z_FINISH);
    const bool complete = stream.total_out == targetSize;
    inflateEnd(&stream);
    return complete && (result == Z_STREAM_END || result == Z_OK || result == Z_BUF_ERROR);
}

bool decodeLzma(const uint8_t* source, size_t sourceSize, uint8_t* target, size_t targetSize) {
    const ISzAlloc allocator { SzAlloc, SzFree };
    SizeT produced = targetSize;
    SizeT consumed = sourceSize;
    ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
    const SRes result = LzmaDecode(
        target,
        &produced,
        source,
        &consumed,
        LZMA_PROPERTIES.data(),
        LZMA_PROPS_SIZE,
        LZMA_FINISH_ANY,
        &status,
        &allocator
    );
    return result == SZ_OK && produced == targetSize;
}

bool decodeZstd(const uint8_t* source, size_t sourceSize, uint8_t* target, size_t targetSize) {
    const size_t produced = ZSTD_decompress(target, targetSize, source, sourceSize);
    return ZSTD_isError(produced) == 0 && produced == targetSize;
}

bool decodeHuffman(const uint8_t* source, size_t sourceSize, uint8_t* target, size_t targetSize) {
    BitReader bits(source, sourceSize);
    HuffmanDecoder decoder(256, 16);
    if (!decoder.importHuffmanTree(bits)) {
        return false;
    }
    for (size_t i = 0; i < targetSize; ++i) {
        target[i] = static_cast<uint8_t>(decoder.decode(bits));
    }
    return !bits.isExhausted();
}

class FlacDecoder {
public:
    FlacDecoder(const uint8_t* source, size_t size) : bits(source, size) {}

    bool decode(uint8_t* target, size_t targetSize, bool bigEndian) {
        size_t remaining = targetSize / FRAME_BYTES;
        while (remaining > 0) {
            if (!decodeFrame() || channels[0].size() > remaining) {
                return false;
            }
            for (size_t i = 0; i < channels[0].size(); ++i) {
                for (const auto& channel : channels) {
                    const auto sample = static_cast<uint16_t>(channel[i]);
                    *target++ = static_cast<uint8_t>(bigEndian ? sample >> 8 : sample);
                    *target++ = static_cast<uint8_t>(bigEndian ? sample : sample >> 8);
                }
            }
            remaining -= channels[0].size();
        }
        return targetSize % FRAME_BYTES == 0;
    }

private:
    static constexpr size_t FRAME_BYTES = 4;
    static constexpr uint32_t SAMPLE_BITS = 16;
    static constexpr uint32_t SYNC_CODE = 0x3FFE;
    static constexpr uint32_t ASSIGNMENT_STEREO = 1;
    static constexpr uint32_t ASSIGNMENT_LEFT_SIDE = 8;
    static constexpr uint32_t ASSIGNMENT_SIDE_RIGHT = 9;
    static constexpr uint32_t ASSIGNMENT_MID_SIDE = 10;

    int64_t readSigned(uint32_t count) {
        if (count == 0) {
            return 0;
        }
        const uint64_t value = bits.read(count);
        const uint64_t sign = 1ULL << (count - 1);
        return static_cast<int64_t>(value ^ sign) - static_cast<int64_t>(sign);
    }

    bool readUnary(uint32_t& outZeros) {
        outZeros = 0;
        while (bits.read(1) == 0) {
            if (bits.isExhausted()) {
                return false;
            }
            ++outZeros;
        }
        return true;
    }

    bool readBlockSize(uint32_t code, size_t& outSize) {
        if (code == 0) {
            return false;
        }
        outSize =
            code == 1 ? 192 :
            code <= 5 ? static_cast<size_t>(576) << (code - 2) :
            code == 6 ? static_cast<size_t>(bits.read(8)) + 1 :
            code == 7 ? static_cast<size_t>(bits.read(16)) + 1 :
            static_cast<size_t>(256) << (code - 8);
        return true;
    }

    bool decodeFrame() {
        if (bits.read(14) != SYNC_CODE) {
            return false;
        }
        bits.skip(2);
        const uint32_t sizeCode = static_cast<uint32_t>(bits.read(4));
        const uint32_t rateCode = static_cast<uint32_t>(bits.read(4));
        const uint32_t assignment = static_cast<uint32_t>(bits.read(4));
        const uint32_t depthCode = static_cast<uint32_t>(bits.read(3));
        bits.skip(1);
        if (rateCode == 15 || (depthCode != 0 && depthCode != 4)) {
            return false;
        }
        if (assignment != ASSIGNMENT_STEREO &&
            (assignment < ASSIGNMENT_LEFT_SIDE || assignment > ASSIGNMENT_MID_SIDE)) {
            return false;
        }
        for (uint32_t lead = static_cast<uint32_t>(bits.read(8)) << 1; (lead & 0x180) == 0x180; lead <<= 1) {
            bits.skip(8);
        }
        size_t blockSize = 0;
        if (!readBlockSize(sizeCode, blockSize)) {
            return false;
        }
        bits.skip(rateCode == 12 ? 8 : rateCode > 12 ? 16 : 0);
        bits.skip(8);
        for (uint32_t i = 0; i < channels.size(); ++i) {
            const bool isSide = assignment == ASSIGNMENT_SIDE_RIGHT ? i == 0 : assignment >= ASSIGNMENT_LEFT_SIDE && i == 1;
            channels[i].assign(blockSize, 0);
            if (!decodeSubframe(channels[i], SAMPLE_BITS + (isSide ? 1 : 0))) {
                return false;
            }
        }
        bits.alignToByte();
        bits.skip(16);
        joinChannels(assignment);
        return !bits.isExhausted();
    }

    bool decodeSubframe(std::vector<int64_t>& samples, uint32_t sampleBits) {
        bits.skip(1);
        const uint32_t type = static_cast<uint32_t>(bits.read(6));
        uint32_t wastedBits = 0;
        if (bits.read(1) != 0) {
            if (!readUnary(wastedBits) || ++wastedBits >= sampleBits) {
                return false;
            }
            sampleBits -= wastedBits;
        }
        if (type == 0) {
            std::fill(samples.begin(), samples.end(), readSigned(sampleBits));
        } else if (type == 1) {
            for (int64_t& sample : samples) {
                sample = readSigned(sampleBits);
            }
        } else if (type >= 8 && type <= 12) {
            static constexpr int64_t FIXED[5][4] = {
                { 0, 0, 0, 0 }, { 1, 0, 0, 0 }, { 2, -1, 0, 0 }, { 3, -3, 1, 0 }, { 4, -6, 4, -1 },
            };
            const uint32_t order = type - 8;
            if (!readWarmUp(samples, order, sampleBits) || !readResidual(samples, order)) {
                return false;
            }
            predict(samples, FIXED[order], order, 0);
        } else if (type >= 32) {
            const uint32_t order = type - 31;
            if (!readWarmUp(samples, order, sampleBits)) {
                return false;
            }
            const uint32_t precision = static_cast<uint32_t>(bits.read(4)) + 1;
            const int64_t shift = readSigned(5);
            if (precision == 16 || shift < 0) {
                return false;
            }
            std::array<int64_t, 32> coefficients {};
            for (uint32_t i = 0; i < order; ++i) {
                coefficients[i] = readSigned(precision);
            }
            if (!readResidual(samples, order)) {
                return false;
            }
            predict(samples, coefficients.data(), order, static_cast<uint32_t>(shift));
        } else {
            return false;
        }
        if (wastedBits != 0) {
            for (int64_t& sample : samples) {
                sample *= static_cast<int64_t>(1) << wastedBits;
            }
        }
        return !bits.isExhausted();
    }

    bool readWarmUp(std::vector<int64_t>& samples, uint32_t order, uint32_t sampleBits) {
        if (order > samples.size()) {
            return false;
        }
        for (uint32_t i = 0; i < order; ++i) {
            samples[i] = readSigned(sampleBits);
        }
        return true;
    }

    bool readResidual(std::vector<int64_t>& samples, uint32_t order) {
        const uint32_t method = static_cast<uint32_t>(bits.read(2));
        if (method > 1) {
            return false;
        }
        const uint32_t parameterBits = method == 0 ? 4 : 5;
        const uint32_t escape = (1U << parameterBits) - 1;
        const size_t partitions = static_cast<size_t>(1) << bits.read(4);
        const size_t partitionSize = samples.size() / partitions;
        if (partitionSize * partitions != samples.size() || partitionSize < order) {
            return false;
        }
        for (size_t partition = 0; partition < partitions; ++partition) {
            const uint32_t parameter = static_cast<uint32_t>(bits.read(parameterBits));
            const uint32_t rawBits = parameter == escape ? static_cast<uint32_t>(bits.read(5)) : 0;
            const size_t end = (partition + 1) * partitionSize;
            for (size_t i = partition == 0 ? order : end - partitionSize; i < end; ++i) {
                if (parameter == escape) {
                    samples[i] = readSigned(rawBits);
                    continue;
                }
                uint32_t quotient = 0;
                if (!readUnary(quotient)) {
                    return false;
                }
                const uint64_t folded = (static_cast<uint64_t>(quotient) << parameter) | bits.read(parameter);
                samples[i] = static_cast<int64_t>(folded >> 1) ^ -static_cast<int64_t>(folded & 1);
            }
            if (bits.isExhausted()) {
                return false;
            }
        }
        return true;
    }

    static void predict(std::vector<int64_t>& samples, const int64_t* coefficients, uint32_t order, uint32_t shift) {
        for (size_t i = order; i < samples.size(); ++i) {
            uint64_t sum = 0;
            for (uint32_t j = 0; j < order; ++j) {
                sum += static_cast<uint64_t>(coefficients[j]) * static_cast<uint64_t>(samples[i - 1 - j]);
            }
            const uint64_t predicted = static_cast<uint64_t>(static_cast<int64_t>(sum) >> shift);
            samples[i] = static_cast<int32_t>(static_cast<uint64_t>(samples[i]) + predicted);
        }
    }

    void joinChannels(uint32_t assignment) {
        if (assignment == ASSIGNMENT_STEREO) {
            return;
        }
        for (size_t i = 0; i < channels[0].size(); ++i) {
            int64_t& first = channels[0][i];
            int64_t& second = channels[1][i];
            if (assignment == ASSIGNMENT_LEFT_SIDE) {
                second = first - second;
            } else if (assignment == ASSIGNMENT_SIDE_RIGHT) {
                first += second;
            } else {
                const int64_t side = second;
                const int64_t doubled = first * 2 + (side & 1);
                first = (doubled + side) >> 1;
                second = (doubled - side) >> 1;
            }
        }
    }

    BitReader bits;
    std::array<std::vector<int64_t>, 2> channels;
};

bool decodeFlac(const uint8_t* source, size_t sourceSize, uint8_t* target, size_t targetSize) {
    if (sourceSize == 0 || (source[0] != 'L' && source[0] != 'B')) {
        return false;
    }
    return FlacDecoder(source + 1, sourceSize - 1).decode(target, targetSize, source[0] == 'B');
}

class ChdImage {
public:
    explicit ChdImage(int fd) : descriptor(fd) {}

    bool open(std::string& outError) {
        return openHeader(outError) && openMap(outError);
    }

    bool openHeader(std::string& outError) {
        struct stat info {};
        if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0) {
            outError = "Not a regular file";
            return false;
        }
        fileSize = static_cast<uint64_t>(info.st_size);

        std::array<uint8_t, HEADER_SIZE> header {};
        if (!readFile(0, header.data(), header.size()) || memcmp(header.data(), "MComprHD", 8) != 0) {
            outError = "Not a CHD file";
            return false;
        }
        if (readBe32(&header[8]) != HEADER_SIZE || readBe32(&header[12]) != CHD_VERSION) {
            outError = "Unsupported CHD version";
            return false;
        }
        for (size_t i = 0; i < codecs.size(); ++i) {
            codecs[i] = readBe32(&header[16 + i * 4]);
        }
        discSize = readBe64(&header[32]);
        mapOffset = readBe64(&header[40]);
        metaOffset = readBe64(&header[48]);
        hunkSize = readBe32(&header[56]);
        unitSize = readBe32(&header[60]);
        const bool hasParent = std::any_of(
            header.begin() + 104,
            header.begin() + 104 + SHA1_SIZE,
            [](uint8_t value) { return value != 0; }
        );
        if (hasParent) {
            outError = "CHD needs a parent file";
            return false;
        }
        if ((unitSize != DVD_SECTOR_SIZE && unitSize != CD_FRAME_SIZE) ||
            hunkSize == 0 || hunkSize > MAX_HUNK_SIZE || hunkSize % unitSize != 0 ||
            discSize == 0 || discSize > MAX_DISC_SIZE) {
            outError = "Not a disc image";
            return false;
        }
        const uint64_t count = (discSize + hunkSize - 1) / hunkSize;
        if (count > MAX_HUNK_COUNT) {
            outError = "Too many hunks";
            return false;
        }
        hunkCount = static_cast<uint32_t>(count);
        return true;
    }

    bool openMap(std::string& outError) {
        if (codecs[0] != 0 && !readMap()) {
            outError = "Damaged hunk map";
            return false;
        }
        return true;
    }

    bool isDvd() const {
        return unitSize == DVD_SECTOR_SIZE;
    }

    uint64_t unitCount() const {
        return discSize / unitSize;
    }

    bool findDataTrack(uint32_t dataTrack, uint64_t& outFirstUnit, uint32_t& outDataOffset) const {
        if (unitSize == DVD_SECTOR_SIZE) {
            outFirstUnit = 0;
            outDataOffset = 0;
            return dataTrack == 0;
        }
        uint64_t firstUnit = 0;
        uint64_t entryOffset = metaOffset;
        for (uint32_t i = 0; i < MAX_META_ENTRIES && entryOffset != 0; ++i) {
            std::array<uint8_t, META_HEADER_SIZE> entry {};
            if (!readFile(entryOffset, entry.data(), entry.size())) {
                return false;
            }
            const uint32_t tag = readBe32(entry.data());
            const size_t length = readBe32(&entry[4]) & 0x00FFFFFF;
            if (tag == META_TRACK || tag == META_TRACK_2 || tag == META_GD_TRACK) {
                std::array<char, MAX_META_TEXT_SIZE + 1> text {};
                if (!readFile(
                    entryOffset + META_HEADER_SIZE,
                    reinterpret_cast<uint8_t*>(text.data()),
                    std::min(length, MAX_META_TEXT_SIZE)
                )) {
                    return false;
                }
                Track track;
                if (!parseTrack(tag, text.data(), track)) {
                    return false;
                }
                if (track.isData) {
                    if (dataTrack == 0) {
                        outFirstUnit = firstUnit + track.storedPregap;
                        outDataOffset = track.dataOffset;
                        return true;
                    }
                    --dataTrack;
                }
                firstUnit += (track.frames + TRACK_PADDING - 1) / TRACK_PADDING * TRACK_PADDING;
            }
            entryOffset = readBe64(&entry[8]);
        }
        return false;
    }

    bool readUnit(uint64_t unit, uint32_t offset, uint8_t* buffer, size_t length) {
        if (offset > unitSize || length > unitSize - offset || unit >= unitCount()) {
            return false;
        }
        const uint32_t unitsPerHunk = hunkSize / unitSize;
        const uint32_t hunk = static_cast<uint32_t>(unit / unitsPerHunk);
        if (!hasCachedHunk || cachedHunk != hunk) {
            cache.assign(hunkSize, 0);
            isCacheReadable = readHunk(hunk, cache);
            cachedHunk = hunk;
            hasCachedHunk = true;
        }
        if (!isCacheReadable) {
            return false;
        }
        const size_t start = static_cast<size_t>(unit % unitsPerHunk) * unitSize + offset;
        std::copy_n(cache.begin() + static_cast<ptrdiff_t>(start), length, buffer);
        return true;
    }

private:
    struct Track {
        bool isData = false;
        uint32_t dataOffset = 0;
        uint64_t frames = 0;
        uint64_t storedPregap = 0;
    };

    static bool parseTrack(uint32_t tag, const char* text, Track& outTrack) {
        unsigned int number = 0;
        unsigned int frames = 0;
        unsigned int pad = 0;
        unsigned int pregap = 0;
        char type[32] = {};
        char subtype[32] = {};
        char pregapType[32] = {};
        if (tag == META_GD_TRACK) {
            sscanf(
                text,
                "TRACK:%u TYPE:%31s SUBTYPE:%31s FRAMES:%u PAD:%u PREGAP:%u PGTYPE:%31s",
                &number, type, subtype, &frames, &pad, &pregap, pregapType
            );
        } else {
            sscanf(
                text,
                "TRACK:%u TYPE:%31s SUBTYPE:%31s FRAMES:%u PREGAP:%u PGTYPE:%31s",
                &number, type, subtype, &frames, &pregap, pregapType
            );
        }
        if (type[0] == '\0' || frames > MAX_TRACK_FRAMES || pregap > MAX_TRACK_FRAMES) {
            return false;
        }
        const std::string name(type);
        outTrack.isData = name != "AUDIO";
        outTrack.dataOffset =
            name == "MODE1_RAW" || name == "MODE1/2352" ? 16 :
            name == "MODE2_RAW" || name == "MODE2/2352" || name == "CDI/2352" ? 24 :
            name == "MODE2" || name == "MODE2/2336" || name == "MODE2_FORM_MIX" || name == "CDI/2336" ? 8 :
            0;
        outTrack.frames = frames;
        outTrack.storedPregap = pregapType[0] == 'V' ? pregap : 0;
        return true;
    }

    struct HunkInfo {
        uint8_t type = TYPE_NONE;
        uint64_t offset = 0;
        uint32_t length = 0;
        uint16_t crc = 0;
    };

    struct MapCursor {
        BitReader bits;
        uint64_t nextOffset;
        uint64_t lastSelf;
    };

    bool readFile(uint64_t offset, uint8_t* buffer, size_t length) const {
        if (offset > fileSize || length > fileSize - offset) {
            return false;
        }
        size_t done = 0;
        while (done < length) {
            const ssize_t count = pread64(
                descriptor,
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

    bool readMap() {
        std::array<uint8_t, MAP_HEADER_SIZE> header {};
        if (mapOffset < HEADER_SIZE || !readFile(mapOffset, header.data(), header.size())) {
            return false;
        }
        const uint32_t mapSize = readBe32(header.data());
        firstOffset = readBe48(&header[4]);
        lengthBits = header[12];
        selfBits = header[13];
        parentBits = header[14];
        if (mapSize == 0 || mapSize > MAX_MAP_SIZE || mapSize > fileSize ||
            lengthBits > 24 || selfBits > 32 || parentBits > 48) {
            return false;
        }
        map.resize(mapSize);
        if (!readFile(mapOffset + MAP_HEADER_SIZE, map.data(), map.size())) {
            return false;
        }

        BitReader bits(map.data(), map.size());
        HuffmanDecoder decoder(16, 8);
        if (!decoder.importRunLengthTree(bits)) {
            return false;
        }
        types.resize(hunkCount);
        uint8_t last = 0;
        uint32_t repeats = 0;
        for (uint32_t hunk = 0; hunk < hunkCount; ++hunk) {
            if (repeats > 0) {
                --repeats;
            } else {
                const uint32_t value = decoder.decode(bits);
                if (value == TYPE_REPEAT_SMALL) {
                    repeats = 2 + decoder.decode(bits);
                } else if (value == TYPE_REPEAT_LARGE) {
                    repeats = 2 + 16 + (decoder.decode(bits) << 4);
                    repeats += decoder.decode(bits);
                } else {
                    last = static_cast<uint8_t>(value);
                }
                if (bits.isExhausted()) {
                    return false;
                }
            }
            types[hunk] = last;
        }
        cursors.assign(1, MapCursor { bits, firstOffset, 0 });
        return true;
    }

    bool findHunk(uint32_t target, HunkInfo& outInfo) {
        const size_t start = std::min<size_t>(target / MAP_CURSOR_STEP, cursors.size() - 1);
        auto [bits, nextOffset, lastSelf] = cursors[start];
        for (uint32_t hunk = static_cast<uint32_t>(start) * MAP_CURSOR_STEP; hunk <= target; ++hunk) {
            if (hunk == cursors.size() * MAP_CURSOR_STEP) {
                cursors.push_back(MapCursor { bits, nextOffset, lastSelf });
            }
            HunkInfo info;
            info.type = types[hunk];
            info.offset = nextOffset;
            switch (types[hunk]) {
                case TYPE_NONE:
                    info.length = hunkSize;
                    info.crc = static_cast<uint16_t>(bits.read(16));
                    nextOffset += info.length;
                    break;
                case TYPE_SELF_NEXT:
                    ++lastSelf;
                    info.type = TYPE_SELF;
                    info.offset = lastSelf;
                    break;
                case TYPE_SELF_SAME:
                    info.type = TYPE_SELF;
                    info.offset = lastSelf;
                    break;
                case TYPE_SELF:
                    lastSelf = bits.read(selfBits);
                    info.offset = lastSelf;
                    break;
                case TYPE_PARENT:
                    bits.read(parentBits);
                    break;
                case TYPE_PARENT_SELF:
                case TYPE_PARENT_SAME:
                case TYPE_PARENT_NEXT:
                    info.type = TYPE_PARENT;
                    break;
                default:
                    if (types[hunk] > TYPE_CODEC_3) {
                        return false;
                    }
                    info.length = static_cast<uint32_t>(bits.read(lengthBits));
                    info.crc = static_cast<uint16_t>(bits.read(16));
                    nextOffset += info.length;
                    break;
            }
            if (hunk == target) {
                outInfo = info;
            }
        }
        return !bits.isExhausted();
    }

    bool readHunk(uint32_t hunk, std::vector<uint8_t>& target) {
        if (hunk >= hunkCount) {
            return false;
        }
        if (codecs[0] == 0) {
            return readUncompressedHunk(hunk, target);
        }
        HunkInfo info;
        if (!findHunk(hunk, info)) {
            return false;
        }
        for (uint32_t depth = 0; info.type == TYPE_SELF; ++depth) {
            if (info.offset >= hunk || depth == MAX_SELF_DEPTH) {
                return false;
            }
            hunk = static_cast<uint32_t>(info.offset);
            if (!findHunk(hunk, info)) {
                return false;
            }
        }
        if (info.type == TYPE_NONE) {
            return readFile(info.offset, target.data(), target.size()) &&
                crc16(target.data(), target.size()) == info.crc;
        }
        if (info.type > TYPE_CODEC_3 || info.length == 0 || info.length > fileSize) {
            return false;
        }
        std::vector<uint8_t> packed(info.length);
        return readFile(info.offset, packed.data(), packed.size()) &&
            unpackHunk(codecs[info.type], packed, info.crc, target);
    }

    bool readUncompressedHunk(uint32_t hunk, std::vector<uint8_t>& target) const {
        std::array<uint8_t, RAW_MAP_ENTRY_SIZE> entry {};
        if (!readFile(mapOffset + static_cast<uint64_t>(hunk) * RAW_MAP_ENTRY_SIZE, entry.data(), entry.size())) {
            return false;
        }
        const uint64_t offset = static_cast<uint64_t>(readBe32(entry.data())) * hunkSize;
        return offset == 0 || readFile(offset, target.data(), target.size());
    }

    bool unpackHunk(
        uint32_t codec,
        const std::vector<uint8_t>& packed,
        uint16_t crc,
        std::vector<uint8_t>& target
    ) const {
        bool unpacked;
        switch (codec) {
            case CODEC_ZLIB:
                unpacked = inflateRaw(packed.data(), packed.size(), target.data(), target.size());
                break;
            case CODEC_LZMA:
                unpacked = decodeLzma(packed.data(), packed.size(), target.data(), target.size());
                break;
            case CODEC_ZSTD:
                unpacked = decodeZstd(packed.data(), packed.size(), target.data(), target.size());
                break;
            case CODEC_HUFFMAN:
                unpacked = decodeHuffman(packed.data(), packed.size(), target.data(), target.size());
                break;
            case CODEC_FLAC:
                unpacked = decodeFlac(packed.data(), packed.size(), target.data(), target.size());
                break;
            case CODEC_CD_ZLIB:
            case CODEC_CD_LZMA:
            case CODEC_CD_ZSTD:
            case CODEC_CD_FLAC:
                return unpackCdHunk(codec, packed, target);
            default:
                return false;
        }
        return unpacked && crc16(target.data(), target.size()) == crc;
    }

    bool unpackCdHunk(uint32_t codec, const std::vector<uint8_t>& packed, std::vector<uint8_t>& target) const {
        if (unitSize != CD_FRAME_SIZE) {
            return false;
        }
        const size_t frames = hunkSize / CD_FRAME_SIZE;
        std::vector<uint8_t> sectors(frames * CD_SECTOR_SIZE);
        if (codec == CODEC_CD_FLAC) {
            if (!FlacDecoder(packed.data(), packed.size()).decode(sectors.data(), sectors.size(), true)) {
                return false;
            }
            copyCdSectors(sectors, target);
            return true;
        }
        const size_t errorFlagBytes = (frames + 7) / 8;
        const size_t sizeBytes = hunkSize < 65536 ? 2 : 3;
        const size_t headerSize = errorFlagBytes + sizeBytes;
        if (packed.size() <= headerSize) {
            return false;
        }
        size_t length = 0;
        for (size_t i = 0; i < sizeBytes; ++i) {
            length = (length << 8) | packed[errorFlagBytes + i];
        }
        if (length == 0 || length > packed.size() - headerSize) {
            return false;
        }
        const uint8_t* source = packed.data() + headerSize;
        const bool unpacked =
            codec == CODEC_CD_ZLIB ? inflateRaw(source, length, sectors.data(), sectors.size()) :
            codec == CODEC_CD_LZMA ? decodeLzma(source, length, sectors.data(), sectors.size()) :
            decodeZstd(source, length, sectors.data(), sectors.size());
        if (!unpacked) {
            return false;
        }
        copyCdSectors(sectors, target);
        return true;
    }

    static void copyCdSectors(const std::vector<uint8_t>& sectors, std::vector<uint8_t>& target) {
        for (size_t frame = 0; frame < sectors.size() / CD_SECTOR_SIZE; ++frame) {
            std::copy_n(
                sectors.begin() + static_cast<ptrdiff_t>(frame * CD_SECTOR_SIZE),
                CD_SECTOR_SIZE,
                target.begin() + static_cast<ptrdiff_t>(frame * CD_FRAME_SIZE)
            );
        }
    }

    int descriptor;
    uint64_t fileSize = 0;
    std::array<uint32_t, 4> codecs {};
    uint64_t discSize = 0;
    uint64_t mapOffset = 0;
    uint64_t metaOffset = 0;
    uint32_t hunkSize = 0;
    uint32_t unitSize = 0;
    uint32_t hunkCount = 0;
    uint64_t firstOffset = 0;
    uint32_t lengthBits = 0;
    uint32_t selfBits = 0;
    uint32_t parentBits = 0;
    std::vector<uint8_t> map;
    std::vector<uint8_t> types;
    std::vector<MapCursor> cursors;
    std::vector<uint8_t> cache;
    uint32_t cachedHunk = 0;
    bool hasCachedHunk = false;
    bool isCacheReadable = false;
};

}

bool ChdReader::readDataSectors(
    int fd,
    uint32_t dataTrack,
    uint32_t firstSector,
    uint32_t sectorCount,
    std::vector<uint8_t>& outBytes,
    std::string& outError
) {
    outBytes.clear();
    if (sectorCount == 0 || sectorCount > MAX_SECTORS_PER_READ) {
        outError = "Invalid sector count";
        return false;
    }
    ChdImage image(fd);
    if (!image.open(outError)) {
        return false;
    }
    uint64_t firstUnit = 0;
    uint32_t dataOffset = 0;
    if (!image.findDataTrack(dataTrack, firstUnit, dataOffset)) {
        outError = "No such data track";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(sectorCount) * DVD_SECTOR_SIZE);
    bool hasData = false;
    for (uint32_t i = 0; i < sectorCount; ++i) {
        const uint64_t unit = firstUnit + firstSector + i;
        uint8_t* target = bytes.data() + static_cast<size_t>(i) * DVD_SECTOR_SIZE;
        hasData = image.readUnit(unit, dataOffset, target, DVD_SECTOR_SIZE) || hasData;
    }
    if (!hasData) {
        outError = "Unreadable sectors";
        return false;
    }
    outBytes = std::move(bytes);
    return true;
}

struct ChdDisc::Source {
    explicit Source(int ownedFd) : descriptor(ownedFd), image(ownedFd) {}

    FDWrapper descriptor;
    ChdImage image;
    uint64_t firstUnit = 0;
    uint32_t dataOffset = 0;
};

ChdDisc::ChdDisc(std::unique_ptr<Source> openedSource) : source(std::move(openedSource)) {}

ChdDisc::~ChdDisc() = default;

std::unique_ptr<ChdDisc> ChdDisc::open(int ownedFd, bool dvdOnly) {
    if (ownedFd < 0) {
        return nullptr;
    }
    auto source = std::make_unique<Source>(ownedFd);
    std::string error;
    try {
        if (!source->image.openHeader(error) || (dvdOnly && !source->image.isDvd()) ||
            !source->image.openMap(error) ||
            !source->image.findDataTrack(0, source->firstUnit, source->dataOffset)) {
            return nullptr;
        }
    } catch (const std::exception&) {
        return nullptr;
    }
    return std::unique_ptr<ChdDisc>(new ChdDisc(std::move(source)));
}

size_t ChdDisc::readSector(uint32_t sector, void* buffer, size_t requestedBytes) {
    auto* target = static_cast<uint8_t*>(buffer);
    uint64_t unit = source->firstUnit + sector;
    size_t done = 0;
    try {
        while (done < requestedBytes && unit < source->image.unitCount()) {
            const size_t length = std::min<size_t>(requestedBytes - done, DVD_SECTOR_SIZE);
            if (!source->image.readUnit(unit, source->dataOffset, target + done, length)) {
                failed = true;
                break;
            }
            done += length;
            ++unit;
        }
    } catch (const std::exception&) {
        failed = true;
    }
    return done;
}

bool ChdDisc::hasFailed() const {
    return failed;
}

}

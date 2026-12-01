/*
 *     Copyright (C) 2026  AlphaLemuroid / LibretroDroid
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 */

#ifndef LIBRETRODROID_SEVENZIP_H
#define LIBRETRODROID_SEVENZIP_H

#include <cstdint>
#include <string>
#include <vector>

namespace libretrodroid {

struct SevenZipEntryInfo {
    std::string name;
    uint64_t size = 0;
    int64_t crc = -1; // Unsigned CRC32 stored in low 32 bits, or -1 if absent.
    bool isDirectory = false;
};

class SevenZipReader {
public:
    static bool listEntries(int fd, std::vector<SevenZipEntryInfo>& outEntries, std::string& outError);

    static bool readEntryHead(
        int fd,
        const std::string& entryName,
        size_t maxBytes,
        std::vector<uint8_t>& outBytes,
        std::string& outError
    );

    static bool extractEntry(
        int fd,
        const std::string& entryName,
        const std::string& destFilePath,
        std::string& outError
    );

    static bool extractAll(
        int fd,
        const std::string& destDirPath,
        const std::vector<std::string>& ignoredEntries,
        std::vector<std::string>& outRelativePaths,
        std::string& outError
    );
};

} // namespace libretrodroid

#endif // LIBRETRODROID_SEVENZIP_H

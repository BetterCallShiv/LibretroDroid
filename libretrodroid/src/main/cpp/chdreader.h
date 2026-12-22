#ifndef LIBRETRODROID_CHDREADER_H
#define LIBRETRODROID_CHDREADER_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace libretrodroid {

class ChdReader {
public:
    static bool readDataSectors(
        int fd,
        uint32_t dataTrack,
        uint32_t firstSector,
        uint32_t sectorCount,
        std::vector<uint8_t>& outBytes,
        std::string& outError
    );
};

class ChdDisc {
public:
    static std::unique_ptr<ChdDisc> open(int ownedFd, bool dvdOnly);

    ChdDisc(const ChdDisc&) = delete;
    ChdDisc& operator=(const ChdDisc&) = delete;
    ~ChdDisc();

    size_t readSector(uint32_t sector, void* buffer, size_t requestedBytes);
    bool hasFailed() const;

private:
    struct Source;

    explicit ChdDisc(std::unique_ptr<Source> openedSource);

    std::unique_ptr<Source> source;
    bool failed = false;
};

}

#endif

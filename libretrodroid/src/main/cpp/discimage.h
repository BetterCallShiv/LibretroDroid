#ifndef LIBRETRODROID_DISCIMAGE_H
#define LIBRETRODROID_DISCIMAGE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace libretrodroid {

class DiscImage {
public:
    using FileOpener = std::function<int(const std::string& path)>;

    static std::unique_ptr<DiscImage> open(const std::string& path, const FileOpener& openFile);

    DiscImage(const DiscImage&) = delete;
    DiscImage& operator=(const DiscImage&) = delete;
    virtual ~DiscImage() = default;

    void seek(int64_t offset, int origin);
    int64_t tell() const;
    size_t read(void* buffer, size_t requestedBytes);
    bool hasFailed() const;

protected:
    DiscImage() = default;

    virtual uint64_t size() const = 0;
    virtual bool readAt(uint64_t offset, uint8_t* buffer, size_t length) = 0;

private:
    bool readRange(int64_t offset, void* buffer, size_t length);
    bool hasSaneGameCubeExecutable();

    int64_t position = 0;
    bool failed = false;
};

}

#endif

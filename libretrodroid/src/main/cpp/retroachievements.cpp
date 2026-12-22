#include "retroachievements.h"
#include "chdreader.h"
#include "discimage.h"
#include "log.h"
#include "libretrodroid.h"
#include "environment.h"
#include "vfs/vfs.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <memory>
#include <mutex>
#include <sys/prctl.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zlib.h>

extern "C" {
#include <streams/file_stream.h>
#include <streams/chd_stream.h>
#include <formats/cdfs.h>
#include <file/file_path.h>
#include <string/stdstring.h>
}

namespace libretrodroid {

namespace {

static std::once_flag g_hash_init_once;
static rc_hash_cdreader_t g_default_cdreader{};
static thread_local bool g_disc_image_failed = false;
static thread_local bool g_own_chd_reader_only = false;

constexpr unsigned CORE_EVENT_FRAME = 0;
constexpr unsigned CORE_EVENT_RESET = 1;

struct NativeThreadAttachment {
    JavaVM* vm = nullptr;

    ~NativeThreadAttachment() {
        if (vm) {
            vm->DetachCurrentThread();
        }
    }
};

static thread_local NativeThreadAttachment g_native_thread_attachment;

struct ZipEntryInfo {
    std::string name;
    uint16_t method = 0;
    uint64_t compressedSize = 0;
    uint64_t uncompressedSize = 0;
    uint64_t localHeaderOffset = 0;
    uint64_t dataOffset = 0;
    bool dataOffsetResolved = false;
};

static uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static uint64_t readLe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}

static bool preadExact(int fd, void* dst, size_t len, uint64_t offset) {
    auto* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, out + done, len - done, static_cast<off64_t>(offset + done));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

static std::string normalizeSlashes(const std::string& path) {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

static bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

static bool endsWithIgnoreCase(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return equalsIgnoreCase(s.substr(s.size() - suffix.size()), suffix);
}

struct ZipSession {
    int fd = -1;
    std::mutex ioMutex;
    std::vector<ZipEntryInfo> entries;

    ~ZipSession() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }

    ZipEntryInfo* findEntry(const std::string& relPath) {
        std::string norm = normalizeSlashes(relPath);
        while (!norm.empty() && norm[0] == '/') norm.erase(0, 1);

        for (auto& entry : entries) {
            if (equalsIgnoreCase(entry.name, norm)) {
                return &entry;
            }
        }
        size_t slash = norm.find_last_of('/');
        std::string targetBase = (slash == std::string::npos) ? norm : norm.substr(slash + 1);
        for (auto& entry : entries) {
            size_t eSlash = entry.name.find_last_of('/');
            std::string entryBase = (eSlash == std::string::npos) ? entry.name : entry.name.substr(eSlash + 1);
            if (equalsIgnoreCase(entryBase, targetBase)) {
                return &entry;
            }
        }
        return nullptr;
    }

    bool resolveDataOffset(ZipEntryInfo& entry) {
        std::lock_guard<std::mutex> lock(ioMutex);
        if (entry.dataOffsetResolved) return true;
        uint8_t lfh[30]{};
        if (!preadExact(fd, lfh, sizeof(lfh), entry.localHeaderOffset)) {
            return false;
        }
        if (readLe32(lfh) != 0x04034b50u) {
            return false;
        }
        uint16_t nameLen = readLe16(lfh + 26);
        uint16_t extraLen = readLe16(lfh + 28);
        entry.dataOffset = entry.localHeaderOffset + 30ull + nameLen + extraLen;
        entry.dataOffsetResolved = true;
        return true;
    }
};

static std::shared_ptr<ZipSession> parseZipSession(int dupFd) {
    off64_t endOff = lseek64(dupFd, 0, SEEK_END);
    if (endOff < 22) return nullptr;
    uint64_t archiveSize = static_cast<uint64_t>(endOff);

    size_t tailSize = static_cast<size_t>(std::min<uint64_t>(archiveSize, 65557ull));
    uint64_t tailStart = archiveSize - tailSize;
    std::vector<uint8_t> tail(tailSize);
    if (!preadExact(dupFd, tail.data(), tailSize, tailStart)) {
        return nullptr;
    }

    int64_t eocdIdx = -1;
    for (int64_t i = static_cast<int64_t>(tailSize) - 22; i >= 0; --i) {
        if (readLe32(tail.data() + i) == 0x06054b50u) {
            eocdIdx = i;
            break;
        }
    }
    if (eocdIdx < 0) return nullptr;

    uint64_t totalEntries = readLe16(tail.data() + eocdIdx + 10);
    uint64_t cdSize = readLe32(tail.data() + eocdIdx + 12);
    uint64_t cdOffset = readLe32(tail.data() + eocdIdx + 16);
    uint64_t eocdAbs = tailStart + static_cast<uint64_t>(eocdIdx);

    if ((totalEntries == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu) && eocdAbs >= 76) {
        uint8_t loc[20]{};
        if (preadExact(dupFd, loc, sizeof(loc), eocdAbs - 20) && readLe32(loc) == 0x07064b50u) {
            uint64_t eocd64Abs = readLe64(loc + 8);
            uint8_t hdr64[56]{};
            if (eocd64Abs + 56 <= archiveSize &&
                preadExact(dupFd, hdr64, sizeof(hdr64), eocd64Abs) &&
                readLe32(hdr64) == 0x06064b50u) {
                totalEntries = readLe64(hdr64 + 32);
                cdSize = readLe64(hdr64 + 40);
                cdOffset = readLe64(hdr64 + 48);
            }
        }
    }

    if (cdSize == 0 || cdSize > 16ull * 1024ull * 1024ull || cdOffset + cdSize > archiveSize) {
        return nullptr;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (!preadExact(dupFd, cd.data(), cd.size(), cdOffset)) {
        return nullptr;
    }

    auto session = std::make_shared<ZipSession>();
    session->fd = dupFd;

    size_t pos = 0;
    while (pos + 46 <= cd.size() && session->entries.size() < totalEntries) {
        if (readLe32(cd.data() + pos) != 0x02014b50u) break;

        uint16_t flags = readLe16(cd.data() + pos + 8);
        uint16_t method = readLe16(cd.data() + pos + 10);
        uint64_t compSize = readLe32(cd.data() + pos + 20);
        uint64_t uncompSize = readLe32(cd.data() + pos + 24);
        uint16_t nameLen = readLe16(cd.data() + pos + 28);
        uint16_t extraLen = readLe16(cd.data() + pos + 30);
        uint16_t commentLen = readLe16(cd.data() + pos + 32);
        uint64_t lfhOff = readLe32(cd.data() + pos + 42);

        size_t nextPos = pos + 46ull + nameLen + extraLen + commentLen;
        if (nextPos > cd.size()) break;

        if (extraLen >= 4) {
            size_t epos = pos + 46ull + nameLen;
            size_t eend = epos + extraLen;
            while (epos + 4 <= eend) {
                uint16_t hid = readLe16(cd.data() + epos);
                uint16_t hsz = readLe16(cd.data() + epos + 2);
                if (hid == 0x0001u && epos + 4 + hsz <= eend) {
                    size_t fpos = epos + 4;
                    if (uncompSize == 0xFFFFFFFFu && fpos + 8 <= epos + 4 + hsz) {
                        uncompSize = readLe64(cd.data() + fpos);
                        fpos += 8;
                    }
                    if (compSize == 0xFFFFFFFFu && fpos + 8 <= epos + 4 + hsz) {
                        compSize = readLe64(cd.data() + fpos);
                        fpos += 8;
                    }
                    if (lfhOff == 0xFFFFFFFFu && fpos + 8 <= epos + 4 + hsz) {
                        lfhOff = readLe64(cd.data() + fpos);
                    }
                    break;
                }
                epos += 4ull + hsz;
            }
        }

        std::string entryName(reinterpret_cast<const char*>(cd.data() + pos + 46), nameLen);
        entryName = normalizeSlashes(entryName);
        const bool isDir = !entryName.empty() && entryName.back() == '/';
        const bool isEncrypted = (flags & 0x0001u) != 0;
        const bool isMacOsMeta = entryName.rfind("__MACOSX/", 0) == 0 ||
                                 entryName.find("/__MACOSX/") != std::string::npos;
        size_t slash = entryName.find_last_of('/');
        std::string base = (slash == std::string::npos) ? entryName : entryName.substr(slash + 1);
        if (!isDir && !isEncrypted && !isMacOsMeta && base.rfind("._", 0) != 0 &&
            (method == 0 || method == 8)) {
            ZipEntryInfo info;
            info.name = std::move(entryName);
            info.method = method;
            info.compressedSize = compSize;
            info.uncompressedSize = uncompSize;
            info.localHeaderOffset = lfhOff;
            session->entries.push_back(std::move(info));
        }

        pos = nextPos;
    }

    if (session->entries.empty()) {
        session->fd = -1;
        return nullptr;
    }
    return session;
}

class ZipFileHandle {
public:
    ZipFileHandle(std::shared_ptr<ZipSession> s, ZipEntryInfo* e)
        : session(std::move(s)), entry(e) {}

    ~ZipFileHandle() {
        if (zsInitialized) {
            inflateEnd(&zs);
            zsInitialized = false;
        }
    }

    void seek(int64_t offset, int origin) {
        int64_t next = 0;
        if (origin == SEEK_SET) {
            next = offset;
        } else if (origin == SEEK_CUR) {
            next = static_cast<int64_t>(pos) + offset;
        } else if (origin == SEEK_END) {
            next = static_cast<int64_t>(entry->uncompressedSize) + offset;
        }
        if (next < 0) next = 0;
        if (static_cast<uint64_t>(next) > entry->uncompressedSize) {
            next = static_cast<int64_t>(entry->uncompressedSize);
        }
        pos = static_cast<uint64_t>(next);
    }

    int64_t tell() const {
        return static_cast<int64_t>(pos);
    }

    size_t read(void* outBuf, size_t requestedBytes) {
        if (!outBuf || requestedBytes == 0 || pos >= entry->uncompressedSize) {
            return 0;
        }
        if (!session->resolveDataOffset(*entry)) {
            return 0;
        }

        size_t toRead = static_cast<size_t>(
            std::min<uint64_t>(requestedBytes, entry->uncompressedSize - pos)
        );
        if (entry->method == 0) {
            std::lock_guard<std::mutex> lock(session->ioMutex);
            if (!preadExact(session->fd, outBuf, toRead, entry->dataOffset + pos)) {
                return 0;
            }
            pos += toRead;
            return toRead;
        }

        if (entry->method != 8) {
            return 0;
        }

        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t copiedTotal = 0;
        if (pos < headCache.size()) {
            size_t avail = std::min(toRead, headCache.size() - static_cast<size_t>(pos));
            memcpy(dst, headCache.data() + pos, avail);
            pos += avail;
            copiedTotal += avail;
            if (copiedTotal == toRead) {
                return copiedTotal;
            }
        }

        if (!window.empty() && pos >= windowStart && pos < windowStart + window.size()) {
            size_t offsetInWin = static_cast<size_t>(pos - windowStart);
            size_t avail = std::min(toRead - copiedTotal, window.size() - offsetInWin);
            memcpy(dst + copiedTotal, window.data() + offsetInWin, avail);
            pos += avail;
            copiedTotal += avail;
            if (copiedTotal == toRead) {
                return copiedTotal;
            }
        }

        const uint64_t targetEnd = pos + (toRead - copiedTotal);
        if (zsInitialized && pos < streamPos) {
            inflateReset(&zs);
            compressedRead = 0;
            streamPos = 0;
            zs.avail_in = 0;
            zs.next_in = nullptr;
            window.clear();
            windowStart = 0;
        }
        if (!zsInitialized) {
            memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                return copiedTotal;
            }
            zsInitialized = true;
            inBuf.resize(131072);
            outChunk.resize(131072);
        }

        while (streamPos < targetEnd) {
            if (zs.avail_in == 0) {
                uint64_t compRem = entry->compressedSize - compressedRead;
                if (compRem == 0) break;
                size_t chunkIn = static_cast<size_t>(std::min<uint64_t>(compRem, inBuf.size()));
                {
                    std::lock_guard<std::mutex> lock(session->ioMutex);
                    if (!preadExact(session->fd, inBuf.data(), chunkIn, entry->dataOffset + compressedRead)) {
                        return copiedTotal;
                    }
                }
                compressedRead += chunkIn;
                zs.next_in = inBuf.data();
                zs.avail_in = static_cast<uInt>(chunkIn);
            }

            zs.next_out = outChunk.data();
            zs.avail_out = static_cast<uInt>(outChunk.size());
            int zres = inflate(&zs, Z_NO_FLUSH);
            size_t produced = outChunk.size() - zs.avail_out;

            if (produced > 0) {
                uint64_t chunkStart = streamPos;
                uint64_t chunkEnd = streamPos + produced;

                if (chunkStart == headCache.size() && headCache.size() < HEAD_CACHE_BYTES) {
                    size_t take = static_cast<size_t>(std::min<uint64_t>(
                        HEAD_CACHE_BYTES - headCache.size(),
                        produced
                    ));
                    headCache.insert(headCache.end(), outChunk.data(), outChunk.data() + take);
                }

                window.insert(window.end(), outChunk.data(), outChunk.data() + produced);
                if (window.size() > WINDOW_CACHE_BYTES * 2) {
                    size_t drop = window.size() - WINDOW_CACHE_BYTES;
                    window.erase(window.begin(), window.begin() + drop);
                    windowStart += drop;
                }

                if (chunkEnd > pos && chunkStart < targetEnd) {
                    uint64_t copyStart = std::max(chunkStart, pos);
                    uint64_t copyEnd = std::min(chunkEnd, targetEnd);
                    size_t n = static_cast<size_t>(copyEnd - copyStart);
                    memcpy(dst + copiedTotal, outChunk.data() + (copyStart - chunkStart), n);
                    copiedTotal += n;
                    pos += n;
                }

                streamPos = chunkEnd;
            }

            if (zres == Z_STREAM_END) {
                break;
            }
            if (zres != Z_OK && zres != Z_BUF_ERROR) {
                break;
            }
        }

        return copiedTotal;
    }

private:
    static constexpr size_t HEAD_CACHE_BYTES = 262144;
    static constexpr size_t WINDOW_CACHE_BYTES = 262144;

    std::shared_ptr<ZipSession> session;
    ZipEntryInfo* entry = nullptr;
    uint64_t pos = 0;

    z_stream zs{};
    bool zsInitialized = false;
    uint64_t compressedRead = 0;
    uint64_t streamPos = 0;
    std::vector<uint8_t> inBuf;
    std::vector<uint8_t> outChunk;
    std::vector<uint8_t> headCache;
    std::vector<uint8_t> window;
    uint64_t windowStart = 0;
};

static std::mutex g_zip_mutex;
static std::unordered_map<std::string, std::shared_ptr<ZipSession>> g_zip_sessions;
static std::unordered_set<void*> g_zip_handles;

struct ScopedZipSession {
    std::string prefix;

    ScopedZipSession(std::string p, std::shared_ptr<ZipSession> s) : prefix(std::move(p)) {
        std::lock_guard<std::mutex> lock(g_zip_mutex);
        g_zip_sessions[prefix] = std::move(s);
    }

    ~ScopedZipSession() {
        std::lock_guard<std::mutex> lock(g_zip_mutex);
        g_zip_sessions.erase(prefix);
    }
};

ZipFileHandle* tryOpenZipVirtualFile(const char* path) {
    std::string p(path);
    std::shared_ptr<ZipSession> session;
    std::string relPath;
    {
        std::lock_guard<std::mutex> lock(g_zip_mutex);
        for (const auto& kv : g_zip_sessions) {
            if (p.rfind(kv.first, 0) == 0) {
                session = kv.second;
                relPath = p.substr(kv.first.size());
                break;
            }
        }
    }
    if (!session) return nullptr;
    ZipEntryInfo* entry = session->findEntry(relPath);
    if (!entry) return nullptr;

    auto* handle = new ZipFileHandle(std::move(session), entry);
    std::lock_guard<std::mutex> lock(g_zip_mutex);
    g_zip_handles.insert(static_cast<void*>(handle));
    return handle;
}

bool isZipVirtualHandle(void* fileHandle) {
    if (!fileHandle) return false;
    std::lock_guard<std::mutex> lock(g_zip_mutex);
    return g_zip_handles.find(fileHandle) != g_zip_handles.end();
}

struct CdReaderTrackHandle {
    bool isChd = false;
    void* defaultHandle = nullptr;
    cdfs_track_t* cdfsTrack = nullptr;
    cdfs_file_t cdfsFile{};
    std::unique_ptr<ChdDisc> chdDisc;
};

void* vfsFileOpen(const char* path) {
    if (!path || *path == '\0') {
        return nullptr;
    }
    if (auto* zipHandle = tryOpenZipVirtualFile(path)) {
        return static_cast<void*>(zipHandle);
    }
    return static_cast<void*>(
        filestream_open(path, RETRO_VFS_FILE_ACCESS_READ, RETRO_VFS_FILE_ACCESS_HINT_NONE)
    );
}

void vfsFileSeek(void* fileHandle, int64_t offset, int origin) {
    if (!fileHandle) {
        return;
    }
    if (isZipVirtualHandle(fileHandle)) {
        static_cast<ZipFileHandle*>(fileHandle)->seek(offset, origin);
        return;
    }
    int seekPos = RETRO_VFS_SEEK_POSITION_START;
    if (origin == SEEK_CUR) {
        seekPos = RETRO_VFS_SEEK_POSITION_CURRENT;
    } else if (origin == SEEK_END) {
        seekPos = RETRO_VFS_SEEK_POSITION_END;
    }
    filestream_seek(static_cast<RFILE*>(fileHandle), offset, seekPos);
}

int64_t vfsFileTell(void* fileHandle) {
    if (!fileHandle) return 0;
    if (isZipVirtualHandle(fileHandle)) {
        return static_cast<ZipFileHandle*>(fileHandle)->tell();
    }
    return filestream_tell(static_cast<RFILE*>(fileHandle));
}

size_t vfsFileRead(void* fileHandle, void* buffer, size_t requestedBytes) {
    if (!fileHandle || !buffer || requestedBytes == 0) {
        return 0;
    }
    if (isZipVirtualHandle(fileHandle)) {
        return static_cast<ZipFileHandle*>(fileHandle)->read(buffer, requestedBytes);
    }
    int64_t bytesRead = filestream_read(
        static_cast<RFILE*>(fileHandle),
        buffer,
        static_cast<int64_t>(requestedBytes)
    );
    return bytesRead > 0 ? static_cast<size_t>(bytesRead) : 0;
}

void vfsFileClose(void* fileHandle) {
    if (!fileHandle) return;
    {
        std::lock_guard<std::mutex> lock(g_zip_mutex);
        auto it = g_zip_handles.find(fileHandle);
        if (it != g_zip_handles.end()) {
            g_zip_handles.erase(it);
            delete static_cast<ZipFileHandle*>(fileHandle);
            return;
        }
    }
    filestream_close(static_cast<RFILE*>(fileHandle));
}

cdfs_track_t* openChdTrack(const char* path, uint32_t track) {
    if (track == 0 || track == RC_HASH_CDTRACK_LARGEST) {
        return cdfs_open_data_track(path);
    }
    if (track == RC_HASH_CDTRACK_FIRST_DATA) {
        return cdfs_open_track(path, static_cast<unsigned int>(CHDSTREAM_TRACK_FIRST_DATA));
    }
    if (track == RC_HASH_CDTRACK_LAST) {
        return cdfs_open_track(path, static_cast<unsigned int>(CHDSTREAM_TRACK_LAST));
    }
    if (track == RC_HASH_CDTRACK_FIRST_OF_SECOND_SESSION) {
        return nullptr;
    }
    return cdfs_open_track(path, track);
}

void* cdReaderOpenTrackIterator(const char* path, uint32_t track, const rc_hash_iterator_t* iterator) {
    if (!path || *path == '\0') {
        return nullptr;
    }

    const char* ext = path_get_extension(path);
    if (ext && string_is_equal_noncase(ext, "chd")) {
        const int descriptor = VFS::getInstance().openReadOnlyFd(path);
        if (auto chdDisc = ChdDisc::open(descriptor, !g_own_chd_reader_only)) {
            if (track > 1) {
                return nullptr;
            }
            auto* handle = new CdReaderTrackHandle();
            handle->chdDisc = std::move(chdDisc);
            return handle;
        }
        if (g_own_chd_reader_only) {
            return nullptr;
        }

        cdfs_track_t* cdfsTrack = openChdTrack(path, track);
        if (!cdfsTrack) {
            return nullptr;
        }

        auto* handle = new CdReaderTrackHandle();
        handle->isChd = true;
        handle->cdfsTrack = cdfsTrack;
        if (!cdfs_open_file(&handle->cdfsFile, cdfsTrack, nullptr)) {
            cdfs_close_track(cdfsTrack);
            delete handle;
            return nullptr;
        }
        return handle;
    }

    void* defaultHandle = nullptr;
    if (iterator && g_default_cdreader.open_track_iterator) {
        defaultHandle = g_default_cdreader.open_track_iterator(path, track, iterator);
    } else if (g_default_cdreader.open_track) {
        defaultHandle = g_default_cdreader.open_track(path, track);
    }
    if (!defaultHandle) {
        return nullptr;
    }

    auto* handle = new CdReaderTrackHandle();
    handle->isChd = false;
    handle->defaultHandle = defaultHandle;
    return handle;
}

void* cdReaderOpenTrack(const char* path, uint32_t track) {
    return cdReaderOpenTrackIterator(path, track, nullptr);
}

size_t cdReaderReadSector(void* trackHandle, uint32_t sector, void* buffer, size_t requestedBytes) {
    auto* handle = static_cast<CdReaderTrackHandle*>(trackHandle);
    if (!handle) {
        return 0;
    }
    if (handle->chdDisc) {
        return handle->chdDisc->readSector(sector, buffer, requestedBytes);
    }
    if (!handle->isChd) {
        return g_default_cdreader.read_sector
            ? g_default_cdreader.read_sector(handle->defaultHandle, sector, buffer, requestedBytes)
            : 0;
    }

    const uint32_t firstSector = cdfs_get_first_sector(&handle->cdfsFile);
    if (sector < firstSector) {
        return 0;
    }
    cdfs_seek_sector(&handle->cdfsFile, sector - firstSector);
    const int64_t bytesRead = cdfs_read_file(&handle->cdfsFile, buffer, requestedBytes);
    return bytesRead > 0 ? static_cast<size_t>(bytesRead) : 0;
}

uint32_t cdReaderFirstTrackSector(void* trackHandle) {
    auto* handle = static_cast<CdReaderTrackHandle*>(trackHandle);
    if (!handle || handle->chdDisc) {
        return 0;
    }
    if (!handle->isChd) {
        return g_default_cdreader.first_track_sector
            ? g_default_cdreader.first_track_sector(handle->defaultHandle)
            : 0;
    }
    return cdfs_get_first_sector(&handle->cdfsFile);
}

void cdReaderCloseTrack(void* trackHandle) {
    auto* handle = static_cast<CdReaderTrackHandle*>(trackHandle);
    if (!handle) {
        return;
    }
    if (handle->chdDisc) {
        g_disc_image_failed = g_disc_image_failed || handle->chdDisc->hasFailed();
    } else if (handle->isChd) {
        cdfs_close_file(&handle->cdfsFile);
        cdfs_close_track(handle->cdfsTrack);
    } else if (handle->defaultHandle && g_default_cdreader.close_track) {
        g_default_cdreader.close_track(handle->defaultHandle);
    }
    delete handle;
}

void ensureHashSupportInitialized() {
    std::call_once(g_hash_init_once, []() {
        struct retro_vfs_interface_info vfsInfo {
            VFS::SUPPORTED_VERSION,
            VFS::getInterface()
        };
        filestream_vfs_init(&vfsInfo);
        path_vfs_init(&vfsInfo);

        rc_hash_init_error_message_callback([](const char* msg) {
            LOGE("rcheevos hash error: %s", msg ? msg : "");
        });
        rc_hash_init_verbose_message_callback([](const char* msg) {
            LOGD("rcheevos hash: %s", msg ? msg : "");
        });

        struct rc_hash_filereader fileReader{};
        fileReader.open = vfsFileOpen;
        fileReader.seek = vfsFileSeek;
        fileReader.tell = vfsFileTell;
        fileReader.read = vfsFileRead;
        fileReader.close = vfsFileClose;
        rc_hash_init_custom_filereader(&fileReader);

        rc_hash_get_default_cdreader(&g_default_cdreader);

        struct rc_hash_cdreader cdReader{};
        cdReader.open_track = cdReaderOpenTrack;
        cdReader.read_sector = cdReaderReadSector;
        cdReader.close_track = cdReaderCloseTrack;
        cdReader.first_track_sector = cdReaderFirstTrackSector;
        cdReader.open_track_iterator = cdReaderOpenTrackIterator;
        rc_hash_init_custom_cdreader(&cdReader);
    });
}

bool usesDiscImage(uint32_t consoleId) {
    return consoleId == RC_CONSOLE_GAMECUBE || consoleId == RC_CONSOLE_WII;
}

void* discImageOpen(const char* path) {
    auto image = DiscImage::open(path, [](const std::string& filePath) {
        return VFS::getInstance().openReadOnlyFd(filePath);
    });
    return image.release();
}

void discImageSeek(void* fileHandle, int64_t offset, int origin) {
    static_cast<DiscImage*>(fileHandle)->seek(offset, origin);
}

int64_t discImageTell(void* fileHandle) {
    return static_cast<DiscImage*>(fileHandle)->tell();
}

size_t discImageRead(void* fileHandle, void* buffer, size_t requestedBytes) {
    return static_cast<DiscImage*>(fileHandle)->read(buffer, requestedBytes);
}

void discImageClose(void* fileHandle) {
    std::unique_ptr<DiscImage> image(static_cast<DiscImage*>(fileHandle));
    if (image && image->hasFailed()) {
        g_disc_image_failed = true;
    }
}

int generateDiscImageHash(char hash[33], uint32_t consoleId, const std::string& path) {
    rc_hash_iterator_t iterator;
    rc_hash_initialize_iterator(&iterator, path.c_str(), nullptr, 0);
    iterator.callbacks.filereader.open = discImageOpen;
    iterator.callbacks.filereader.seek = discImageSeek;
    iterator.callbacks.filereader.tell = discImageTell;
    iterator.callbacks.filereader.read = discImageRead;
    iterator.callbacks.filereader.close = discImageClose;

    g_disc_image_failed = false;
    const int success = rc_hash_generate(hash, consoleId, &iterator);
    rc_hash_destroy_iterator(&iterator);
    if (g_disc_image_failed) {
        LOGW("Disc image is damaged or incomplete, no RA hash for consoleId: %u", consoleId);
        return 0;
    }
    return success;
}

struct ScopedTempVfsFile {
    std::string path;

    ScopedTempVfsFile(std::string p, int dupFd) : path(std::move(p)) {
        VFS::getInstance().registerTempFile(VFSFile(path, dupFd));
    }

    ~ScopedTempVfsFile() {
        VFS::getInstance().unregisterTempFile(path);
    }
};

struct ScopedTempVfsBatch {
    std::vector<std::string> paths;

    void add(std::string path, int ownedFd) {
        VFS::getInstance().registerTempFile(VFSFile(path, ownedFd));
        paths.push_back(std::move(path));
    }

    ~ScopedTempVfsBatch() {
        for (auto it = paths.rbegin(); it != paths.rend(); ++it) {
            VFS::getInstance().unregisterTempFile(*it);
        }
    }
};

} // namespace

static uint32_t rc_client_read_memory_bridge(uint32_t address, uint8_t* buffer, uint32_t num_bytes, rc_client_t* client) {
    auto* self = (RetroAchievementsManager*) rc_client_get_userdata(client);
    if (!self) return 0;
    return self->readMemory(address, buffer, num_bytes);
}

static void rc_client_server_call_bridge(const rc_api_request_t* request, rc_client_server_callback_t callback, void* callback_data, rc_client_t* client) {
    auto* self = (RetroAchievementsManager*) rc_client_get_userdata(client);
    if (!self) return;
    self->handleServerCall(request, callback, callback_data);
}

static void core_event_bridge(unsigned event) {
    RetroAchievementsManager::getInstance().onCoreEvent(event);
}

static void clearNativeThreadException(JNIEnv* env) {
    if (env && g_native_thread_attachment.vm && env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
}

static void rc_client_event_handler_bridge(const rc_client_event_t* event, rc_client_t* client) {
    auto* self = (RetroAchievementsManager*) rc_client_get_userdata(client);
    if (!self) return;
    self->handleEvent(event);
}

static void rc_client_login_callback(int result, const char* error_message, rc_client_t* client, void* userdata) {
    auto* self = (RetroAchievementsManager*) userdata;
    if (!self) return;
    if (result == RC_OK) {
        const auto* user = rc_client_get_user_info(client);
        std::string uname = (user && user->display_name) ? user->display_name : "";
        std::string token = (user && user->token) ? user->token : "";
        LOGI("RetroAchievements login successful: %s", uname.c_str());
        self->notifyLoginSuccess(uname, token);
    } else {
        LOGE("RetroAchievements login error (%d): %s", result, error_message ? error_message : "Unknown");
        self->notifyLoginFailure(error_message ? error_message : "Login failed");
    }
}

static void rc_client_load_game_callback(int result, const char* error_message, rc_client_t* client, void* userdata) {
    auto* self = (RetroAchievementsManager*) userdata;
    if (!self) return;
    if (result == RC_OK) {
        const auto* game = rc_client_get_game_info(client);
        rc_client_user_game_summary_t summary{};
        rc_client_get_user_game_summary(client, &summary);
        uint32_t gid = game ? game->id : 0;
        std::string title = (game && game->title) ? game->title : "";

        char imgUrl[256] = {0};
        rc_client_game_get_image_url(game, imgUrl, sizeof(imgUrl));
        std::string badgeUrl = imgUrl;
        if (badgeUrl.empty() && game && game->badge_name && game->badge_name[0] != '\0') {
            badgeUrl = std::string("https://media.retroachievements.org/Images/") + game->badge_name + ".png";
        }

        LOGI("RetroAchievements game loaded: %s (ID %u, %u promoted, %u unlocked)",
             title.c_str(), gid, summary.num_promoted_achievements, summary.num_unlocked_achievements);
        self->notifyGameLoaded(gid, title, summary.num_unlocked_achievements, summary.num_promoted_achievements,
                               summary.points_unlocked, summary.points_available, badgeUrl);
    } else {
        LOGE("RetroAchievements load game error (%d): %s", result, error_message ? error_message : "Unknown");
        self->notifyGameLoadFailed(error_message ? error_message : "Load game failed");
    }
}

RetroAchievementsManager::RetroAchievementsManager() {
    memset(&m_memory_regions, 0, sizeof(m_memory_regions));
}

RetroAchievementsManager::~RetroAchievementsManager() {
    destroy();
}

JNIEnv* RetroAchievementsManager::getEnv() {
    if (!m_jvm) return nullptr;
    JNIEnv* env = nullptr;
    jint res = m_jvm->GetEnv((void**)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        char threadName[16] = {0};
        prctl(PR_GET_NAME, threadName);
        JavaVMAttachArgs args { JNI_VERSION_1_6, threadName, nullptr };
        if (m_jvm->AttachCurrentThread(&env, &args) != JNI_OK) {
            return nullptr;
        }
        g_native_thread_attachment.vm = m_jvm;
    }
    clearNativeThreadException(env);
    return env;
}

void RetroAchievementsManager::init(JavaVM* vm, jobject listener, const std::string& username, const std::string& token, bool hardcore) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);

    destroy();

    if (username.empty() && token.empty() && listener == nullptr) {
        return;
    }

    m_jvm = vm;
    JNIEnv* env = getEnv();
    if (env && listener) {
        m_listener = env->NewGlobalRef(listener);
    }

    m_client = rc_client_create(&rc_client_read_memory_bridge, &rc_client_server_call_bridge);
    if (!m_client) {
        LOGE("Failed to create rc_client_t");
        return;
    }

    rc_client_set_userdata(m_client, this);
    rc_client_set_event_handler(m_client, &rc_client_event_handler_bridge);
    rc_client_set_allow_background_memory_reads(m_client, 0);
    m_hardcore.store(hardcore, std::memory_order_release);
    rc_client_set_hardcore_enabled(m_client, hardcore ? 1 : 0);

    m_initialized = true;
    m_memory_initialized = false;

    if (!username.empty() && !token.empty()) {
        m_client->user.username = rc_buffer_strcpy(&m_client->state.buffer, username.c_str());
        m_client->user.display_name = m_client->user.username;
        m_client->user.token = rc_buffer_strcpy(&m_client->state.buffer, token.c_str());
        rc_mutex_lock(&m_client->state.mutex);
        m_client->state.user = RC_CLIENT_USER_STATE_LOGGED_IN;
        rc_mutex_unlock(&m_client->state.mutex);
        LOGI("RetroAchievements session pre-authenticated directly for %s (skipped network login call!)", username.c_str());
    }
}

void RetroAchievementsManager::login(const std::string& username, const std::string& passwordOrToken, bool isPassword) {
    if (!m_client) {
        LOGE("Cannot login: m_client is null");
        return;
    }
    if (username.empty() || passwordOrToken.empty()) {
        LOGW("Cannot login: username or credential empty");
        return;
    }

    if (isPassword) {
        LOGI("Beginning RetroAchievements login with password for %s", username.c_str());
        rc_client_begin_login_with_password(m_client, username.c_str(), passwordOrToken.c_str(), &rc_client_login_callback, this);
    } else {
        LOGI("Beginning RetroAchievements login with token for %s", username.c_str());
        rc_client_begin_login_with_token(m_client, username.c_str(), passwordOrToken.c_str(), &rc_client_login_callback, this);
    }
}

void RetroAchievementsManager::initMemory(uint32_t consoleId) {
    rc_libretro_memory_destroy(&m_memory_regions);

    auto get_core_memory = [](uint32_t id, rc_libretro_core_memory_info_t* info) {
        auto& instance = LibretroDroid::getInstance();
        info->data = (uint8_t*) instance.getCoreMemoryData(id);
        info->size = instance.getCoreMemorySize(id);
    };

    m_memory_map_revision = Environment::getInstance().getMemoryMapRevision();
    const struct retro_memory_map* mmap = Environment::getInstance().getMemoryMap();
    int res = rc_libretro_memory_init(&m_memory_regions, mmap, get_core_memory, consoleId);
    LOGI("RetroAchievements rc_libretro_memory_init: res=%d, regions=%u, total_size=%zu",
         res, m_memory_regions.count, m_memory_regions.total_size);
}

std::string RetroAchievementsManager::generateHash(uint32_t consoleId, const std::string& gamePath, const uint8_t* buffer, size_t bufferSize) {
    ensureHashSupportInitialized();

    char generatedHash[33] = {0};
    int hashSuccess = 0;
    if (buffer && bufferSize > 0) {
        hashSuccess = rc_hash_generate_from_buffer(generatedHash, consoleId, buffer, bufferSize);
    } else if (!gamePath.empty() && usesDiscImage(consoleId)) {
        hashSuccess = generateDiscImageHash(generatedHash, consoleId, gamePath);
    } else if (!gamePath.empty()) {
        g_disc_image_failed = false;
        g_own_chd_reader_only = consoleId == RC_CONSOLE_PLAYSTATION_2;
        hashSuccess = rc_hash_generate_from_file(generatedHash, consoleId, gamePath.c_str());
        if (g_disc_image_failed) {
            LOGW("Disc image is damaged or not supported, no RA hash for consoleId: %u", consoleId);
            hashSuccess = 0;
        }
    }

    if (hashSuccess && generatedHash[0] != '\0') {
        LOGI("Generated RA hash: %s for consoleId: %u", generatedHash, consoleId);
        return std::string(generatedHash);
    }
    return "";
}

std::string RetroAchievementsManager::generateHashFromFd(uint32_t consoleId, int fd, const std::string& fileName) {
    ensureHashSupportInitialized();

    if (fd < 0 || fileName.empty()) {
        return "";
    }

    int dupFd = dup(fd);
    if (dupFd < 0) {
        LOGE("dup(fd) failed while generating RA hash for %s", fileName.c_str());
        return "";
    }

    static std::atomic<uint64_t> tempFileCounter{0};
    const uint64_t uniqueId = ++tempFileCounter;

    std::string baseName = fileName;
    const size_t slashPos = baseName.find_last_of("/\\");
    if (slashPos != std::string::npos) {
        baseName = baseName.substr(slashPos + 1);
    }
    if (baseName.empty()) {
        baseName = "rom";
    }

    const std::string virtualRoot = "/virtual/ra/" + std::to_string(uniqueId) + "/";
    const std::string virtualPath = virtualRoot + baseName;

    uint8_t magic[4]{};
    const bool isZipArchive =
        preadExact(dupFd, magic, sizeof(magic), 0) &&
        magic[0] == 0x50 && magic[1] == 0x4B && magic[2] == 0x03 && magic[3] == 0x04;
    if (isZipArchive && (endsWithIgnoreCase(baseName, ".cue") || endsWithIgnoreCase(baseName, ".gdi"))) {
        auto zipSession = parseZipSession(dupFd);
        if (!zipSession) {
            close(dupFd);
            return "";
        }
        ScopedZipSession scopedZip(virtualRoot, std::move(zipSession));
        return generateHash(consoleId, virtualPath);
    }

    ScopedTempVfsFile tempFile(virtualPath, dupFd);
    return generateHash(consoleId, tempFile.path);
}

std::string RetroAchievementsManager::generateHashFromVirtualFiles(uint32_t consoleId, std::vector<VFSFile> virtualFiles) {
    ensureHashSupportInitialized();

    if (virtualFiles.empty()) {
        return "";
    }

    static std::atomic<uint64_t> tempBatchCounter{0};
    const uint64_t uniqueId = ++tempBatchCounter;
    const std::string virtualRoot = "/virtual/ra/batch/" + std::to_string(uniqueId) + "/";

    ScopedTempVfsBatch batch;
    std::string primaryVirtualPath;

    for (auto& vf : virtualFiles) {
        std::string baseName = vf.getFileName();
        const size_t slashPos = baseName.find_last_of("/\\");
        if (slashPos != std::string::npos) {
            baseName = baseName.substr(slashPos + 1);
        }
        if (baseName.empty()) {
            baseName = "rom";
        }
        const int dupFd = dup(vf.getFD());
        if (dupFd < 0) {
            continue;
        }
        std::string virtualPath = virtualRoot + baseName;
        if (primaryVirtualPath.empty()) {
            primaryVirtualPath = virtualPath;
        }
        batch.add(std::move(virtualPath), dupFd);
    }

    if (primaryVirtualPath.empty()) {
        return "";
    }
    return generateHash(consoleId, primaryVirtualPath);
}

void RetroAchievementsManager::loadGame(uint32_t consoleId, const std::string& hash, const std::string& gamePath, const uint8_t* buffer, size_t bufferSize) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!m_client) {
        LOGW("loadGame called but m_client is null");
        return;
    }

    stopCoreEvents();
    m_console_id = consoleId;
    m_memory_initialized = false;
    rc_libretro_memory_destroy(&m_memory_regions);

    std::string finalHash = hash;
    if (finalHash.empty()) {
        finalHash = generateHash(consoleId, gamePath, buffer, bufferSize);
    }

    if (!finalHash.empty()) {
        LOGI("Starting rc_client_begin_load_game with hash: %s", finalHash.c_str());
        rc_client_begin_load_game(m_client, finalHash.c_str(), &rc_client_load_game_callback, this);
    } else {
        LOGW("Cannot identify game hash for RetroAchievements (consoleId=%u, path=%s)", consoleId, gamePath.c_str());
    }
}

void RetroAchievementsManager::ensureMemoryInitialized() {
    if (m_console_id == 0 || !LibretroDroid::getInstance().isGameLoaded()) {
        return;
    }
    if (m_memory_initialized &&
        m_memory_map_revision == Environment::getInstance().getMemoryMapRevision()) {
        return;
    }
    initMemory(m_console_id);
    m_memory_initialized = true;
}

void RetroAchievementsManager::updateCoreEvents() {
    const bool wanted = m_memory_initialized &&
        rc_client_is_game_loaded(m_client) &&
        rc_client_is_processing_required(m_client);
    if (wanted == m_core_events_enabled) {
        return;
    }
    m_core_events_enabled = wanted;
    m_core_event_setter(wanted ? &core_event_bridge : nullptr);
    LOGI("RetroAchievements core events: %s", wanted ? "on" : "off");
}

void RetroAchievementsManager::stopCoreEvents() {
    if (m_core_events_enabled) {
        m_core_events_enabled = false;
        m_core_event_setter(nullptr);
    }
}

void RetroAchievementsManager::onGameLoadedInCore(CoreEventSetter coreEventSetter) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    stopCoreEvents();
    m_core_event_setter = coreEventSetter;
    m_memory_initialized = false;
    rc_libretro_memory_destroy(&m_memory_regions);
    ensureMemoryInitialized();
}

void RetroAchievementsManager::onGameUnloading() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    stopCoreEvents();
    m_core_event_setter = nullptr;
}

void RetroAchievementsManager::onCoreEvent(unsigned event) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!m_client || !m_core_events_enabled) {
        return;
    }
    if (event == CORE_EVENT_FRAME) {
        rc_client_do_frame(m_client);
    } else if (event == CORE_EVENT_RESET) {
        rc_client_reset(m_client);
    }
    if (g_native_thread_attachment.vm) {
        clearNativeThreadException(getEnv());
    }
}

void RetroAchievementsManager::doFrame() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!m_client) {
        return;
    }
    ensureMemoryInitialized();
    if (m_core_event_setter) {
        if (!m_core_events_enabled) {
            rc_client_idle(m_client);
        }
        updateCoreEvents();
        return;
    }
    if (rc_client_is_game_loaded(m_client)) {
        rc_client_do_frame(m_client);
    } else {
        rc_client_idle(m_client);
    }
}

void RetroAchievementsManager::idle() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (!m_client) {
        return;
    }
    ensureMemoryInitialized();
    rc_client_idle(m_client);
}

void RetroAchievementsManager::reset() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (m_client && !m_core_events_enabled) {
        rc_client_reset(m_client);
    }
}

void RetroAchievementsManager::destroy() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    stopCoreEvents();
    if (m_client) {
        rc_client_destroy(m_client);
        m_client = nullptr;
    }

    rc_libretro_memory_destroy(&m_memory_regions);

    JNIEnv* env = getEnv();
    if (env && m_listener) {
        env->DeleteGlobalRef(m_listener);
        m_listener = nullptr;
    }

    m_pending_requests.clear();
    m_initialized = false;
    m_memory_initialized = false;
    m_hardcore.store(false, std::memory_order_release);
    m_console_id = 0;
}

uint32_t RetroAchievementsManager::readMemory(uint32_t address, uint8_t* buffer, uint32_t numBytes) {
    if (m_memory_regions.count == 0) return 0;
    return rc_libretro_memory_read(&m_memory_regions, address, buffer, numBytes);
}

void RetroAchievementsManager::handleServerCall(const rc_api_request_t* request, rc_client_server_callback_t callback, void* callbackData) {
    int64_t req_id = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(m_mutex);
        req_id = ++m_next_request_id;
        m_pending_requests[req_id] = { callback, callbackData };
    }

    JNIEnv* env = getEnv();
    if (!env || !m_listener) {
        LOGE("Cannot dispatch server call: env=%p, listener=%p", env, m_listener);
        return;
    }

    jstring jUrl = env->NewStringUTF(request->url ? request->url : "");
    jstring jPostData = request->post_data ? env->NewStringUTF(request->post_data) : nullptr;
    jstring jContentType = request->content_type ? env->NewStringUTF(request->content_type) : nullptr;

    jclass listenerClass = env->GetObjectClass(m_listener);
    jmethodID method = env->GetMethodID(listenerClass, "onServerRequest", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J)V");
    if (method) {
        env->CallVoidMethod(m_listener, method, jUrl, jPostData, jContentType, (jlong) req_id);
    } else {
        LOGE("Failed to find onServerRequest method on listener");
    }

    if (listenerClass) env->DeleteLocalRef(listenerClass);
    env->DeleteLocalRef(jUrl);
    if (jPostData) env->DeleteLocalRef(jPostData);
    if (jContentType) env->DeleteLocalRef(jContentType);
}

void RetroAchievementsManager::sendServerResponse(int64_t requestId, int httpStatusCode, const std::string& responseBody) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto it = m_pending_requests.find(requestId);
    if (it == m_pending_requests.end()) {
        LOGW("sendServerResponse: request ID %lld not found", (long long) requestId);
        return;
    }
    PendingRequest req = it->second;
    m_pending_requests.erase(it);

    if (!m_client || !req.callback) {
        return;
    }

    rc_api_server_response_t server_response;
    memset(&server_response, 0, sizeof(server_response));
    server_response.body = responseBody.data();
    server_response.body_length = responseBody.size();
    server_response.http_status_code = httpStatusCode;

    req.callback(&server_response, req.callbackData);
}

void RetroAchievementsManager::handleEvent(const rc_client_event_t* event) {
    if (!event) return;

    if (event->type == RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED && event->achievement) {
        const auto* ach = event->achievement;
        LOGI("Achievement Triggered! ID=%u, Title=%s, Points=%u, Badge=%s",
             ach->id, ach->title ? ach->title : "", ach->points, ach->badge_name);

        JNIEnv* env = getEnv();
        if (!env || !m_listener) return;

        jstring jTitle = env->NewStringUTF(ach->title ? ach->title : "");
        jstring jDesc = env->NewStringUTF(ach->description ? ach->description : "");
        jstring jBadgeName = env->NewStringUTF(ach->badge_name);
        jstring jBadgeUrl = env->NewStringUTF(ach->badge_url ? ach->badge_url : "");

        jclass listenerClass = env->GetObjectClass(m_listener);
        jmethodID method = env->GetMethodID(listenerClass, "onAchievementUnlocked",
                                            "(ILjava/lang/String;Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;)V");
        if (method) {
            env->CallVoidMethod(m_listener, method,
                                (jint) ach->id,
                                jTitle, jDesc,
                                (jint) ach->points,
                                jBadgeName, jBadgeUrl);
        }

        if (listenerClass) env->DeleteLocalRef(listenerClass);
        env->DeleteLocalRef(jTitle);
        env->DeleteLocalRef(jDesc);
        env->DeleteLocalRef(jBadgeName);
        env->DeleteLocalRef(jBadgeUrl);
    } else if (event->type == RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_UPDATE && event->achievement) {
        const auto* ach = event->achievement;
        JNIEnv* env = getEnv();
        if (!env || !m_listener) return;

        jstring jTitle = env->NewStringUTF(ach->title ? ach->title : "");
        jstring jProgress = env->NewStringUTF(ach->measured_progress);

        jclass listenerClass = env->GetObjectClass(m_listener);
        jmethodID method = env->GetMethodID(listenerClass, "onAchievementProgress",
                                            "(ILjava/lang/String;Ljava/lang/String;F)V");
        if (method) {
            env->CallVoidMethod(m_listener, method,
                                (jint) ach->id,
                                jTitle, jProgress,
                                (jfloat) ach->measured_percent);
        }

        if (listenerClass) env->DeleteLocalRef(listenerClass);
        env->DeleteLocalRef(jTitle);
        env->DeleteLocalRef(jProgress);
    } else if (event->type == RC_CLIENT_EVENT_GAME_COMPLETED) {
        LOGI("RetroAchievements: Game mastered!");
        JNIEnv* env = getEnv();
        if (!env || !m_listener) return;
        jclass listenerClass = env->GetObjectClass(m_listener);
        jmethodID method = env->GetMethodID(listenerClass, "onGameMastered", "()V");
        if (method) {
            env->CallVoidMethod(m_listener, method);
        }
        if (listenerClass) env->DeleteLocalRef(listenerClass);
    }
}

void RetroAchievementsManager::notifyLoginSuccess(const std::string& username, const std::string& token) {
    JNIEnv* env = getEnv();
    if (!env || !m_listener) return;
    jstring jUname = env->NewStringUTF(username.c_str());
    jstring jToken = env->NewStringUTF(token.c_str());
    jclass listenerClass = env->GetObjectClass(m_listener);
    jmethodID method = env->GetMethodID(listenerClass, "onLoginSuccess", "(Ljava/lang/String;Ljava/lang/String;)V");
    if (method) {
        env->CallVoidMethod(m_listener, method, jUname, jToken);
    }
    if (listenerClass) env->DeleteLocalRef(listenerClass);
    env->DeleteLocalRef(jUname);
    env->DeleteLocalRef(jToken);
}

void RetroAchievementsManager::notifyLoginFailure(const std::string& error) {
    JNIEnv* env = getEnv();
    if (!env || !m_listener) return;
    jstring jErr = env->NewStringUTF(error.c_str());
    jclass listenerClass = env->GetObjectClass(m_listener);
    jmethodID method = env->GetMethodID(listenerClass, "onLoginFailure", "(Ljava/lang/String;)V");
    if (method) {
        env->CallVoidMethod(m_listener, method, jErr);
    }
    if (listenerClass) env->DeleteLocalRef(listenerClass);
    env->DeleteLocalRef(jErr);
}

void RetroAchievementsManager::notifyGameLoaded(uint32_t gameId, const std::string& title,
                                                uint32_t unlockedAchievements, uint32_t totalAchievements,
                                                uint32_t unlockedPoints, uint32_t totalPoints,
                                                const std::string& badgeUrl) {
    JNIEnv* env = getEnv();
    if (!env || !m_listener) return;
    jstring jTitle = env->NewStringUTF(title.c_str());
    jstring jBadgeUrl = env->NewStringUTF(badgeUrl.c_str());
    jclass listenerClass = env->GetObjectClass(m_listener);
    jmethodID method = env->GetMethodID(listenerClass, "onGameLoaded", "(ILjava/lang/String;IIIILjava/lang/String;)V");
    if (method) {
        env->CallVoidMethod(m_listener, method,
                            (jint) gameId,
                            jTitle,
                            (jint) unlockedAchievements,
                            (jint) totalAchievements,
                            (jint) unlockedPoints,
                            (jint) totalPoints,
                            jBadgeUrl);
    }
    if (listenerClass) env->DeleteLocalRef(listenerClass);
    env->DeleteLocalRef(jTitle);
    env->DeleteLocalRef(jBadgeUrl);
}

void RetroAchievementsManager::notifyGameLoadFailed(const std::string& error) {
    JNIEnv* env = getEnv();
    if (!env || !m_listener) return;
    jstring jErr = env->NewStringUTF(error.c_str());
    jclass listenerClass = env->GetObjectClass(m_listener);
    jmethodID method = env->GetMethodID(listenerClass, "onGameLoadFailed", "(Ljava/lang/String;)V");
    if (method) {
        env->CallVoidMethod(m_listener, method, jErr);
    }
    if (listenerClass) env->DeleteLocalRef(listenerClass);
    env->DeleteLocalRef(jErr);
}

} // namespace libretrodroid

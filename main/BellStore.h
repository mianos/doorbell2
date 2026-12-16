#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "esp_partition.h"

// Persistent chime storage in the `bells` data partition.
//
// The partition is split into fixed slots so an upload can replace or delete a
// chime without compacting the rest. Each slot keeps its metadata in the first
// 4 KiB sector and the MP3 body after it; the body is capped at 60 KiB, which
// is about 7.5 s at 64 kbps or 3.8 s at 128 kbps. A slot is considered empty
// when its header is erased or its CRC does not match.
class BellStore {
public:
    static constexpr uint32_t kMagic      = 0x4C4C4542;  // "BELL" little-endian
    static constexpr int      kSlots      = 6;
    static constexpr uint32_t kSlotSize   = 0x10000;      // 64 KiB
    static constexpr uint32_t kHeaderSize = 0x1000;       // metadata sector
    static constexpr uint32_t kDataOffset = kHeaderSize;
    static constexpr uint32_t kMaxAudio   = kSlotSize - kDataOffset;
    static constexpr size_t   kNameSize   = 24;

    struct Header {
        uint32_t magic = 0;
        uint32_t size  = 0;
        uint32_t crc   = 0;
        uint32_t flags = 0;
        char     name[kNameSize] = {};
    };
    static_assert(sizeof(Header) == 40, "bell header must be exactly 40 bytes");

    using ReadFn = std::function<int(uint8_t* buf, uint32_t max)>;

    bool init();
    std::vector<std::string> names() const;
    std::vector<Header> list() const;
    bool find(const std::string& name, Header& out) const;

    // Streams exactly `size` bytes from read() into the selected slot. Replaces
    // a slot with the same name, otherwise uses the first empty slot.
    bool store(const std::string& name, uint32_t size, const ReadFn& read,
               Header& out, std::string& err);
    bool remove(const std::string& name, std::string& err);

    // Reader callback for AudioPlayer's "bell:" source. Returns bytes read,
    // 0 at EOF, or -1 when the name is absent.
    int read(const char* name, uint32_t offset, uint8_t* out, uint32_t maxLen);

private:
    bool validName(const std::string& name) const;
    int  findLocked(const char* name) const;
    bool crcMatches(int slot, const Header& h) const;
    void loadLocked();

    const esp_partition_t* part_ = nullptr;
    mutable std::mutex     mutex_;
    Header                 headers_[kSlots] = {};
    bool                   present_[kSlots] = {};
};

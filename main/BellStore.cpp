#include "BellStore.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#include "esp_log.h"
#include "esp_rom_crc.h"

static const char* TAG = "bells";

namespace {
constexpr esp_partition_subtype_t kBellSubtype = static_cast<esp_partition_subtype_t>(0x40);
}

bool BellStore::validName(const std::string& name) const
{
    if (name.empty() || name.size() >= kNameSize) return false;
    for (char ch : name) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) &&
            ch != '_' && ch != '-' && ch != '.') {
            return false;
        }
    }
    return true;
}

bool BellStore::crcMatches(int slot, const Header& h) const
{
    if (part_ == nullptr) return false;
    uint8_t     buf[1024];
    uint32_t    done = 0;
    uint32_t    crc  = 0;
    const uint32_t base = static_cast<uint32_t>(slot) * kSlotSize + kDataOffset;
    while (done < h.size) {
        const uint32_t want = std::min<uint32_t>(sizeof buf, h.size - done);
        if (esp_partition_read(part_, base + done, buf, want) != ESP_OK) return false;
        crc = esp_rom_crc32_le(crc, buf, want);
        done += want;
    }
    return crc == h.crc;
}

void BellStore::loadLocked()
{
    for (int slot = 0; slot < kSlots; ++slot) {
        present_[slot] = false;
        headers_[slot] = Header{};
        if (part_ == nullptr) continue;
        Header h;
        if (esp_partition_read(part_, static_cast<uint32_t>(slot) * kSlotSize,
                               &h, sizeof h) != ESP_OK) {
            continue;
        }
        const bool nameTerminated = std::memchr(h.name, 0, sizeof h.name) != nullptr;
        if (h.magic != kMagic || h.size == 0 || h.size > kMaxAudio ||
            h.flags != 0 || !nameTerminated || h.name[0] == 0) {
            continue;
        }
        if (!crcMatches(slot, h)) {
            ESP_LOGW(TAG, "slot %d (%s): crc mismatch, ignored", slot, h.name);
            continue;
        }
        headers_[slot] = h;
        present_[slot] = true;
    }
}

bool BellStore::init()
{
    part_ = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, kBellSubtype, "bells");
    if (part_ == nullptr) {
        ESP_LOGE(TAG, "no 'bells' partition; upload and flash storage disabled");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    loadLocked();
    int n = 0;
    for (int i = 0; i < kSlots; ++i) {
        if (present_[i]) ++n;
    }
    ESP_LOGI(TAG, "bells partition: %d/%d slots used (%u bytes each)",
             n, kSlots, static_cast<unsigned>(kMaxAudio));
    return true;
}

std::vector<std::string> BellStore::names() const
{
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < kSlots; ++i) {
        if (present_[i]) out.emplace_back(headers_[i].name);
    }
    return out;
}

std::vector<BellStore::Header> BellStore::list() const
{
    std::vector<Header> out;
    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < kSlots; ++i) {
        if (present_[i]) out.push_back(headers_[i]);
    }
    return out;
}

int BellStore::findLocked(const char* name) const
{
    if (name == nullptr) return -1;
    for (int i = 0; i < kSlots; ++i) {
        if (present_[i] && std::strcmp(headers_[i].name, name) == 0) return i;
    }
    return -1;
}

bool BellStore::find(const std::string& name, Header& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const int slot = findLocked(name.c_str());
    if (slot < 0) return false;
    out = headers_[slot];
    return true;
}

bool BellStore::store(const std::string& name, uint32_t size, const ReadFn& read,
                      Header& out, std::string& err)
{
    if (part_ == nullptr) {
        err = "bells partition not present";
        return false;
    }
    if (!validName(name)) {
        err = "name must be 1-23 chars of letters, digits, '.', '_' or '-'";
        return false;
    }
    if (size == 0 || size > kMaxAudio) {
        err = "bell must be 1-" + std::to_string(kMaxAudio) + " bytes";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    int slot = findLocked(name.c_str());
    if (slot < 0) {
        for (int i = 0; i < kSlots; ++i) {
            if (!present_[i]) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        err = "bell storage full";
        return false;
    }

    const uint32_t base = static_cast<uint32_t>(slot) * kSlotSize;
    if (esp_partition_erase_range(part_, base, kSlotSize) != ESP_OK) {
        err = "erase failed";
        return false;
    }

    uint8_t  buf[1024];
    uint32_t done = 0;
    uint32_t crc  = 0;
    while (done < size) {
        const uint32_t want = std::min<uint32_t>(sizeof buf, size - done);
        const int      n    = read(buf, want);
        if (n <= 0 || static_cast<uint32_t>(n) > want) {
            // The slot is already erased; it stays empty on failure.
            err = (n == 0) ? "body shorter than Content-Length" : "body read failed";
            return false;
        }
        if (esp_partition_write(part_, base + kDataOffset + done, buf,
                                static_cast<size_t>(n)) != ESP_OK) {
            err = "write failed";
            return false;
        }
        crc = esp_rom_crc32_le(crc, buf, static_cast<uint32_t>(n));
        done += static_cast<uint32_t>(n);
    }

    Header h;
    h.magic = kMagic;
    h.size  = size;
    h.crc   = crc;
    h.flags = 0;
    std::memcpy(h.name, name.c_str(), name.size());
    h.name[name.size()] = '\0';

    // The body starts at kDataOffset, so erasing only the metadata sector
    // leaves the audio intact while the final CRC is written.
    if (esp_partition_erase_range(part_, base, kHeaderSize) != ESP_OK ||
        esp_partition_write(part_, base, &h, sizeof h) != ESP_OK) {
        err = "header write failed";
        return false;
    }

    Header back;
    if (esp_partition_read(part_, base, &back, sizeof back) != ESP_OK ||
        std::memcmp(&back, &h, sizeof h) != 0 || !crcMatches(slot, back)) {
        present_[slot] = false;
        headers_[slot] = Header{};
        err = "verify failed";
        return false;
    }

    headers_[slot] = h;
    present_[slot] = true;
    out = h;
    ESP_LOGI(TAG, "stored %s: %u bytes, slot %d, crc %08x",
             h.name, static_cast<unsigned>(h.size), slot, static_cast<unsigned>(h.crc));
    return true;
}

bool BellStore::remove(const std::string& name, std::string& err)
{
    if (part_ == nullptr) {
        err = "bells partition not present";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const int slot = findLocked(name.c_str());
    if (slot < 0) {
        err = "no such bell";
        return false;
    }
    // Erase the header sector only; the body is left until the slot is reused.
    if (esp_partition_erase_range(part_, static_cast<uint32_t>(slot) * kSlotSize,
                                  kHeaderSize) != ESP_OK) {
        err = "erase failed";
        return false;
    }
    present_[slot] = false;
    headers_[slot] = Header{};
    return true;
}

int BellStore::read(const char* name, uint32_t offset, uint8_t* out, uint32_t maxLen)
{
    if (part_ == nullptr || out == nullptr || maxLen == 0) return -1;
    std::lock_guard<std::mutex> lock(mutex_);
    const int slot = findLocked(name);
    if (slot < 0) return -1;
    const Header& h = headers_[slot];
    if (offset >= h.size) return 0;
    const uint32_t want = std::min<uint32_t>(maxLen, h.size - offset);
    if (esp_partition_read(part_,
                           static_cast<uint32_t>(slot) * kSlotSize + kDataOffset + offset,
                           out, want) != ESP_OK) {
        return -1;
    }
    return static_cast<int>(want);
}

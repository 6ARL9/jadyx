// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "common/logging.h"
#include "core/file_sys/actor_distance_romfs.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys::ActorDistance {
namespace {

constexpr std::string_view DIRECTORY = "Actor";
constexpr std::string_view FILE_NAME = "ActorInfo.product.sbyml";

using Overlays = std::shared_ptr<const std::vector<Overlay>>;

std::mutex state_mutex;
Settings configured;
/// The game may open its RomFS more than once; compressing takes a good part of a second.
struct Cache {
    Settings settings;
    u64 romfs_size;
    FileLocation file;
    Overlays overlays;
};
std::optional<Cache> built;

/// The RomFS with other bytes in some places, and maybe more after its end.
class OverlaidFile final : public VfsFile {
public:
    explicit OverlaidFile(VirtualFile base_, Overlays overlays_)
        : base{std::move(base_)}, overlays{std::move(overlays_)}, base_size{base->GetSize()},
          size{base_size} {
        for (const Overlay& overlay : *overlays) {
            size = (std::max)(size, static_cast<std::size_t>(overlay.offset) +
                                        overlay.bytes.size());
        }
    }

    std::string GetName() const override {
        return base->GetName();
    }
    std::size_t GetSize() const override {
        return size;
    }
    bool Resize(std::size_t) override {
        return false;
    }
    VirtualDir GetContainingDirectory() const override {
        return base->GetContainingDirectory();
    }
    bool IsWritable() const override {
        return false;
    }
    bool IsReadable() const override {
        return base->IsReadable();
    }
    bool HasDecryptedSections() const override {
        return base->HasDecryptedSections();
    }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= size) {
            return 0;
        }
        length = (std::min)(length, size - offset);
        std::size_t read = 0;
        if (offset < base_size) {
            const std::size_t inside = (std::min)(length, base_size - offset);
            read = base->Read(data, inside, offset);
            if (read != inside) {
                Apply(*overlays, data, read, offset);
                return read;
            }
        }
        std::memset(data + read, 0, length - read); // the gap before what was added
        Apply(*overlays, data, length, offset);
        return length;
    }
    std::size_t Write(const u8*, std::size_t, std::size_t) override {
        return 0;
    }
    bool Rename(std::string_view) override {
        return false;
    }

private:
    VirtualFile base;
    Overlays overlays;
    std::size_t base_size;
    std::size_t size;
};

Overlays Build(const VfsFile& romfs, const FileLocation& file, const Settings& settings) {
    const auto start = std::chrono::steady_clock::now();
    if (file.size > Common::Yaz0::MAX_SIZE) {
        LOG_WARNING(Loader, "Actor distances: {} is {} bytes, left alone", FILE_NAME, file.size);
        return nullptr;
    }
    const std::vector<u8> stored = romfs.ReadBytes(file.size, file.offset);
    auto byml = Common::Yaz0::Decompress(stored);
    if (stored.size() != file.size || !byml) {
        LOG_WARNING(Loader, "Actor distances: {} could not be read, left alone", FILE_NAME);
        return nullptr;
    }
    const auto stats = Scale(*byml, settings);
    if (!stats) {
        LOG_WARNING(Loader, "Actor distances: {} is not laid out as expected, left alone",
                    FILE_NAME);
        return nullptr;
    }
    std::vector<u8> packed = Common::Yaz0::Compress(*byml);
    // The rest of the header is the alignment the game asks for.
    std::copy(stored.begin() + 8, stored.begin() + Common::Yaz0::HEADER_SIZE, packed.begin() + 8);
    // The game would not survive a bad table of its actors, and reading it back is quick.
    if (Common::Yaz0::Decompress(packed) != byml) {
        LOG_ERROR(Loader, "Actor distances: {} did not survive compression, left alone", FILE_NAME);
        return nullptr;
    }
    for (const auto& [profile, group] : stats->profiles) {
        LOG_INFO(Loader,
                 "Actor distances: profile {} ({}...): {} actors, {} of them with a distance, "
                 "{:.0f}-{:.0f} (mean {:.0f}), {} changed, {} given one, {} with a far model",
                 profile, group.example, group.actors, group.with_distance, group.nearest,
                 group.farthest,
                 group.with_distance != 0 ? group.sum / group.with_distance : 0.0, group.changed,
                 group.given, group.with_far_model);
    }
    LOG_INFO(Loader,
             "Actor distances: {} of {} actors changed and {} given one (animals {} %, enemies "
             "{} %, objects {} %, first seen {}/{}/{} lines tall); {} bytes, {} -> {} compressed "
             "({}), {} ms",
             stats->changed, stats->actors, stats->given, settings.percents.animals,
             settings.percents.enemies, settings.percents.objects, settings.first_pixels.animals,
             settings.first_pixels.enemies, settings.first_pixels.objects, byml->size(), file.size,
             packed.size(), packed.size() <= file.size ? "in place" : "moved to the end",
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count());
    return std::make_shared<const std::vector<Overlay>>(
        Replace(file, romfs.GetSize(), std::move(packed)));
}

} // Anonymous namespace

void Configure(const Settings& settings) {
    const std::scoped_lock lock{state_mutex};
    configured = settings;
}

VirtualFile Wrap(VirtualFile romfs, u64 title_id) {
    if (title_id != TITLE_ID || romfs == nullptr) {
        return romfs;
    }
    const std::scoped_lock lock{state_mutex};
    if (!configured.Any()) {
        return romfs;
    }
    const auto file = FindFile(
        [&romfs](void* out, std::size_t length, u64 offset) {
            return romfs->Read(static_cast<u8*>(out), length, static_cast<std::size_t>(offset));
        },
        DIRECTORY, FILE_NAME);
    if (!file) {
        LOG_WARNING(Loader, "Actor distances: no {}/{} in this RomFS", DIRECTORY, FILE_NAME);
        return romfs;
    }
    const u64 romfs_size = romfs->GetSize();
    if (!built || built->settings != configured || built->romfs_size != romfs_size ||
        built->file != *file) {
        built = Cache{configured, romfs_size, *file, Build(*romfs, *file, configured)};
    }
    if (built->overlays == nullptr) {
        return romfs;
    }
    return std::make_shared<OverlaidFile>(std::move(romfs), built->overlays);
}

} // namespace FileSys::ActorDistance

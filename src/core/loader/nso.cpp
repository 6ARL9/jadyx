// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/common_funcs.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/lz4_compression.h"
#include "common/zbic_compression.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/loader/code_references.h"
#include "core/loader/distance_floor.h"
#include "core/loader/run_speed.h"
#include "core/loader/nso.h"
#include "core/memory.h"

#ifdef HAS_NCE
#include "core/arm/nce/patcher.h"
#endif

namespace Loader {
namespace {
struct MODHeader {
    u32_le magic;
    u32_le dynamic_offset;
    u32_le bss_start_offset;
    u32_le bss_end_offset;
    u32_le eh_frame_hdr_start_offset;
    u32_le eh_frame_hdr_end_offset;
    u32_le module_offset; // Offset to runtime-generated module object. typically equal to .bss base
};
static_assert(sizeof(MODHeader) == 0x1c, "MODHeader has incorrect size.");

constexpr u32 PageAlignSize(u32 size) {
    return static_cast<u32>((size + Core::Memory::YUZU_PAGEMASK) & ~Core::Memory::YUZU_PAGEMASK);
}
} // Anonymous namespace

bool NSOHeader::IsSegmentCompressed(size_t segment_num) const {
    ASSERT_MSG(segment_num < 3, "Invalid segment {}", segment_num);
    return ((flags >> segment_num) & 1) != 0;
}

AppLoader_NSO::AppLoader_NSO(FileSys::VirtualFile file_) : AppLoader(std::move(file_)) {}

FileType AppLoader_NSO::IdentifyType(const FileSys::VirtualFile& in_file) {
    u32 magic = 0;
    if (in_file->ReadObject(&magic) != sizeof(magic)) {
        return FileType::Error;
    }

    if (Common::MakeMagic('N', 'S', 'O', '0') != magic) {
        return FileType::Error;
    }

    return FileType::NSO;
}

namespace {
std::mutex code_references_mutex;
std::string code_references; ///< SetCodeReferences

void LogCodeReferences(const Kernel::CodeSet& codeset) {
    std::string texts;
    {
        const std::scoped_lock lock{code_references_mutex};
        texts = code_references;
    }
    if (texts.empty()) {
        return;
    }
    constexpr std::size_t MOST = 24; ///< per string: each takes a few lines of the log
    constexpr std::size_t BEFORE = 48 * 4;
    constexpr std::size_t AFTER = 112 * 4;
    const std::span<const u8> image{codeset.memory.data(), codeset.memory.size()};
    const auto& code = codeset.CodeSegment();
    const std::size_t begin = code.offset;
    const std::size_t end = (std::min<std::size_t>)(begin + code.size, image.size());
    std::size_t part_bytes_left = 1024 * 1024; ///< of the parts asked for, all together
    const auto log_part = [&](std::size_t from, std::size_t bytes) {
        constexpr std::size_t LINE_BYTES = 4096;
        from = (std::min)(from, image.size());
        bytes = (std::min)({bytes, part_bytes_left, image.size() - from});
        part_bytes_left -= bytes;
        while (bytes != 0) {
            const std::size_t line = (std::min)(bytes, LINE_BYTES);
            LOG_INFO(Loader, "Code references: {:#x} bytes from {:#x}: {}", line, from,
                     Common::HexToString(image.subspan(from, line)));
            from += line;
            bytes -= line;
        }
    };
    // A function and its neighbours: those of one class are together.
    const auto around = [&](std::size_t first, std::size_t last) {
        constexpr std::size_t BEFORE_IT = 0x3000;
        constexpr std::size_t AFTER_IT = 0x7000;
        return std::pair{first >= begin + BEFORE_IT ? first - BEFORE_IT : begin,
                         (std::min)(last + AFTER_IT, end)};
    };
    // Code, and the values it loads from the program's data as "<load>:<address>:<value>".
    const auto log_code = [&](std::size_t from, std::size_t to) {
        constexpr std::size_t VALUES_A_LINE = 256;
        if (part_bytes_left < to - from) {
            LOG_INFO(Loader, "Code references: no room for {:#x} bytes from {:#x}", to - from, from);
            return;
        }
        log_part(from, to - from);
        const auto values = CodeReferences::Constants(image, from, to);
        for (std::size_t i = 0; i < values.size(); i += VALUES_A_LINE) {
            std::string list;
            for (std::size_t j = i; j < values.size() && j < i + VALUES_A_LINE; ++j) {
                list += fmt::format(" {:x}:{:x}:{:x}", values[j].at, values[j].address, values[j].value);
            }
            LOG_INFO(Loader, "Code references: values loaded from {:#x} on:{}", from, list);
        }
    };
    while (!texts.empty()) {
        const std::size_t comma = (std::min)(texts.find(','), texts.size());
        const std::string text = texts.substr(0, comma);
        texts.erase(0, comma + 1);
        if (const auto part = CodeReferences::ParsePart(text)) {
            log_part(part->first, part->second);
            continue;
        }
        // "callers:0x<offset>+<levels>": the functions that call that one, whole.
        if (constexpr std::string_view CALLERS = "callers:"; text.starts_with(CALLERS)) {
            if (const auto of = CodeReferences::ParsePart(std::string_view{text}.substr(CALLERS.size()))) {
                const auto functions = CodeReferences::Callers(
                    image, begin, end, of->first, (std::min<std::size_t>)(of->second, 3));
                std::string list;
                for (const auto& [first, last] : functions) {
                    list += fmt::format(" {:#x}+{:#x}", first, last - first);
                }
                LOG_INFO(Loader, "Code references: {} functions call {:#x}:{}", functions.size(),
                         of->first, list);
                for (const auto& [first, last] : functions) {
                    log_part(first, last - first);
                }
            }
            continue;
        }
        // "import:<text>+<levels>": the functions that call those of the system whose name contains
        // the text, whole, and those that call them in turn.
        if (constexpr std::string_view IMPORT = "import:"; text.starts_with(IMPORT)) {
            const std::size_t plus = (std::min)(text.find('+'), text.size());
            const std::string_view name =
                std::string_view{text}.substr(IMPORT.size(), (std::max)(plus, IMPORT.size()) - IMPORT.size());
            const std::size_t levels =
                plus < text.size() ? std::strtoul(text.c_str() + plus + 1, nullptr, 10) : 1;
            const auto imports = CodeReferences::Imports(image, begin, end, name);
            LOG_INFO(Loader, "Code references: {} imports named \"{}\"", imports.size(), name);
            std::vector<std::pair<std::size_t, std::size_t>> logged;
            for (const auto& import_ : imports) {
                const auto functions = CodeReferences::Callers(image, begin, end, import_.at,
                                                               (std::min<std::size_t>)(levels, 3));
                std::string list;
                for (const auto& [first, last] : functions) {
                    list += fmt::format(" {:#x}+{:#x}", first, last - first);
                }
                LOG_INFO(Loader, "Code references: {} at {:#x}, {} functions:{}", import_.name,
                         import_.at, functions.size(), list);
                for (const auto& function : functions) {
                    if (std::ranges::find(logged, function) == logged.end()) {
                        logged.push_back(function);
                        log_code(function.first, function.second);
                    }
                }
            }
            continue;
        }
        // "writers:0x<offset>+0x<bytes>": the code from shortly before each place that stores there.
        if (constexpr std::string_view WRITERS = "writers:"; text.starts_with(WRITERS)) {
            if (const auto of = CodeReferences::ParsePart(std::string_view{text}.substr(WRITERS.size()))) {
                constexpr std::size_t BEFORE_WRITER = 0xE00;
                const auto stores = CodeReferences::Stores(image, begin, end, of->first);
                LOG_INFO(Loader, "Code references: {} stores at {:#x}", stores.size(), of->first);
                std::size_t logged_to = 0;
                for (const std::size_t at : stores) {
                    const std::size_t from = (std::max)(logged_to, at >= begin + BEFORE_WRITER ? at - BEFORE_WRITER : begin);
                    const std::size_t to = (std::min)(at + of->second, end);
                    LOG_INFO(Loader, "Code references: one at {:#x}", at);
                    if (to > from) {
                        log_part(from, to - from);
                        logged_to = to;
                    }
                }
            }
            continue;
        }
        // "around:<text>": the functions that use the string, with their neighbours.
        if (constexpr std::string_view AROUND = "around:"; text.starts_with(AROUND)) {
            constexpr std::size_t MOST_PLACES = 4;
            const std::string_view name = std::string_view{text}.substr(AROUND.size());
            std::vector<std::pair<std::size_t, std::size_t>> parts;
            for (const auto& [at, call] :
                 CodeReferences::Find(image, begin, end, CodeReferences::FindText(image, name))) {
                const auto [first, last] = CodeReferences::FunctionAt(image, begin, end, at);
                if (call || parts.size() == MOST_PLACES ||
                    std::ranges::any_of(parts, [first = first, last = last](const auto& part) {
                        return first >= part.first && last <= part.second;
                    })) {
                    continue;
                }
                LOG_INFO(Loader, "Code references: \"{}\" used by {:#x}+{:#x}", name, first, last - first);
                parts.push_back(around(first, last));
                log_code(parts.back().first, parts.back().second);
            }
            LOG_INFO(Loader, "Code references: around \"{}\": {} places", name, parts.size());
            continue;
        }
        // "fields:<kind><offset>.<kind><offset>...+<least>": the functions that use so many of those
        // members of one object, with the neighbours of the three that use the most.
        if (constexpr std::string_view FIELDS = "fields:"; text.starts_with(FIELDS)) {
            constexpr std::size_t PLACES = 3;
            constexpr std::size_t MOST_USERS = 64;
            const std::size_t plus = (std::min)(text.find('+'), text.size());
            const auto fields = CodeReferences::ParseFields(
                std::string_view{text}.substr(FIELDS.size(), (std::max)(plus, FIELDS.size()) - FIELDS.size()));
            const u32 least = plus < text.size()
                                  ? static_cast<u32>(std::strtoul(text.c_str() + plus + 1, nullptr, 10))
                                  : 0;
            if (!fields || least < 3) {
                LOG_WARNING(Loader, "Code references: \"{}\" is not understood", text);
                continue;
            }
            const auto users = CodeReferences::Users(image, begin, end, *fields, least);
            std::string list;
            for (std::size_t i = 0; i < users.size() && i < MOST_USERS; ++i) {
                list += fmt::format(" {:#x}+{:#x} {}", users[i].first, users[i].last - users[i].first,
                                    users[i].fields);
            }
            LOG_INFO(Loader, "Code references: {} functions use {} of the {} fields or more:{}",
                     users.size(), least, fields->size(), list);
            std::vector<std::pair<std::size_t, std::size_t>> parts;
            for (std::size_t i = 0; i < users.size() && i < MOST_USERS; ++i) {
                const auto& user = users[i];
                if (std::ranges::any_of(parts, [&](const auto& part) {
                        return user.first >= part.first && user.last <= part.second;
                    })) {
                    continue;
                }
                parts.push_back(parts.size() < PLACES
                                    ? around(user.first, user.last)
                                    : std::pair{user.first, user.last});
                log_code(parts.back().first, parts.back().second);
            }
            continue;
        }
        const auto found =
            CodeReferences::Find(image, begin, end, CodeReferences::FindText(image, text));
        LOG_INFO(Loader, "Code references: \"{}\": {} uses and calls", text, found.size());
        for (std::size_t i = 0; i < found.size() && i < MOST; ++i) {
            const auto& [at, call] = found[i];
            const std::size_t from = at >= begin + BEFORE ? at - BEFORE : begin;
            const std::size_t to = (std::min)(at + AFTER, end);
            LOG_INFO(Loader, "Code references: \"{}\" {} at {:#x}, from {:#x}: {}", text,
                     call ? "call" : "use", at, from,
                     Common::HexToString(image.subspan(from, to - from)));
        }
    }
}

std::atomic<f32> distance_floor{0.0f}; ///< SetDistanceFloor

/// See distance_floor.h. `code_end`: of the program's code, before its last page is filled up.
void ApplyDistanceFloor(Kernel::CodeSet& codeset, const NSOHeader& header, std::size_t code_end) {
    const f32 floor = distance_floor.load(std::memory_order_relaxed);
    constexpr std::array<u8, 16> GAME_BUILD{0x8E, 0x99, 0x78, 0xD5, 0x0B, 0xDD, 0x20, 0xB4,
                                            0xC8, 0x39, 0x5A, 0x10, 0x6C, 0x27, 0xFF, 0xDE};
    if (floor <= 0.0f) {
        return;
    }
    if (!std::equal(GAME_BUILD.begin(), GAME_BUILD.end(), header.build_id.begin())) {
        LOG_WARNING(Loader, "Distance floor: this is not the version of the game it knows; left off");
        return;
    }
    const auto& code = codeset.CodeSegment();
    const std::size_t room = code.offset + code.size - code_end;
    const auto result = DistanceFloor::Apply({codeset.memory.data(), codeset.memory.size()}, code.offset, code_end, room,
                                             DistanceFloor::GAME_1_6_0, floor);
    std::string places;
    for (const std::size_t at : result.at) {
        places += fmt::format(" {:#x}", at);
    }
    LOG_INFO(Loader, "Distance floor: {} from {} of {} reads of the game's factor, {} bytes of room:{}",
             floor, result.patched, result.reads, room, places);
}

/// See run_speed.h. Changes nothing the game runs: the cheats that use it are off by default.
void PrepareRunSpeed(Kernel::CodeSet& codeset, const NSOHeader& header, std::size_t code_end) {
    constexpr std::array<u8, 8> GAME_BUILD{0xC3, 0xCF, 0x52, 0xBF, 0x2B, 0x05, 0xD7, 0x31};
    RunSpeed::Current::Set(std::nullopt);
    if (!std::equal(GAME_BUILD.begin(), GAME_BUILD.end(), header.build_id.begin())) {
        return;
    }
    const auto& code = codeset.CodeSegment();
    const std::size_t room = code.offset + code.size - code_end;
    const std::span<u8> image{codeset.memory.data(), codeset.memory.size()};
    const auto found = RunSpeed::Find(image, code.offset, code_end);
    std::string list;
    for (std::size_t i = 0; i < (std::min<std::size_t>)(found.size(), 8); ++i) {
        list += fmt::format(" {:#x}", found[i]);
    }
    const auto first = RunSpeed::Choose(found);
    const auto places = first ? RunSpeed::Prepare(image, code_end, room, *first) : std::nullopt;
    RunSpeed::Current::Set(places);
    LOG_INFO(Loader, "Run speed: {} places like the game's:{}; {} ({} bytes of room)", found.size(), list,
             places ? fmt::format("ready at {:#x}", *first)
             : first ? std::string{"no room to use them"}
                     : std::string{"not known which, left alone"},
             room);
}
} // Anonymous namespace

void SetDistanceFloor(f32 floor) {
    distance_floor.store(floor, std::memory_order_relaxed);
}

void SetCodeReferences(std::string texts) {
    const std::scoped_lock lock{code_references_mutex};
    code_references = std::move(texts);
}

std::optional<VAddr> AppLoader_NSO::LoadModule(Kernel::KProcess& process, Core::System& system, const FileSys::VfsFile& nso_file, VAddr load_base, bool should_pass_arguments, bool load_into_process, std::optional<FileSys::PatchManager> pm, std::vector<Core::NCE::Patcher>* patches, s32 patch_index) {
    if (nso_file.GetSize() < sizeof(NSOHeader))
        return std::nullopt;
    NSOHeader nso_header{};
    if (sizeof(NSOHeader) != nso_file.ReadObject(&nso_header))
        return std::nullopt;
    if (nso_header.magic != Common::MakeMagic('N', 'S', 'O', '0'))
        return std::nullopt;
    if (nso_header.segments.empty())
        return std::nullopt;

    // Allocate some space at the beginning if we are patching in PreText mode.
    const size_t module_start = [&]() -> size_t {
#ifdef HAS_NCE
        if (patches && load_into_process) {
            auto* patch = &patches->operator[](patch_index);
            if (patch->GetPatchMode() == Core::NCE::PatchMode::PreText) {
                return patch->GetSectionSize();
            } else if (patch->GetPatchMode() == Core::NCE::PatchMode::Split) {
                return patch->GetPreSectionSize();
            }
        }
#endif
        return 0;
    }();

    auto const last_segment_it = &nso_header.segments[nso_header.segments.size() - 1];
    // Build program image directly in codeset memory :)
    Kernel::CodeSet codeset;
    codeset.memory.resize(module_start + last_segment_it->location + last_segment_it->size);
    {
        std::vector<u8> compressed_data(*std::ranges::max_element(nso_header.segments_compressed_size));
        std::vector<u8> decompressed_size(std::ranges::max_element(nso_header.segments, [](auto const& a, auto const& b) {
            return a.size < b.size;
        })->size);
        for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
            nso_file.Read(compressed_data.data(), nso_header.segments_compressed_size[i], nso_header.segments[i].offset);
            if (nso_header.IsSegmentCompressed(i)) {
                if (nso_header.IsZBICCompressed()) {
                    // ZBIC compression
                    const int r = Common::Compression::DecompressDataZBIC(
                        std::span<u8>{decompressed_size}.first(nso_header.segments[i].size),
                        std::span<const u8>{compressed_data}.first(nso_header.segments_compressed_size[i])
                    );
                    ASSERT(r > 0);
                } else {
                    // LZ4 compression
                    int r = Common::Compression::DecompressDataLZ4(
                        decompressed_size.data(),
                        nso_header.segments[i].size,
                        compressed_data.data(),
                        nso_header.segments_compressed_size[i]
                    );
                    ASSERT(r == int(nso_header.segments[i].size));
                }

                std::memcpy(
                    codeset.memory.data() + module_start + nso_header.segments[i].location,
                    decompressed_size.data(),
                    nso_header.segments[i].size
                );
            } else {
                // Not compressed
                std::memcpy(
                    codeset.memory.data() + module_start + nso_header.segments[i].location,
                    compressed_data.data(),
                    nso_header.segments[i].size
                );
            }
            codeset.segments[i].addr = module_start + nso_header.segments[i].location;
            codeset.segments[i].offset = module_start + nso_header.segments[i].location;
            codeset.segments[i].size = nso_header.segments[i].size;
        }
    }

    if (should_pass_arguments && !Settings::values.program_args.GetValue().empty()) {
        const auto arg_data{Settings::values.program_args.GetValue()};

        codeset.DataSegment().size += NSO_ARGUMENT_DATA_ALLOCATION_SIZE;
        NSOArgumentHeader args_header{NSO_ARGUMENT_DATA_ALLOCATION_SIZE, static_cast<u32_le>(arg_data.size()), {}};
        const auto end_offset = codeset.memory.size();
        codeset.memory.resize(u32(codeset.memory.size()) + NSO_ARGUMENT_DATA_ALLOCATION_SIZE);
        std::memcpy(codeset.memory.data() + end_offset, &args_header, sizeof(NSOArgumentHeader));
        std::memcpy(codeset.memory.data() + end_offset + sizeof(NSOArgumentHeader), arg_data.data(), arg_data.size());
    }

    codeset.DataSegment().size += nso_header.segments[2].bss_size;
    u32 image_size = PageAlignSize(u32(codeset.memory.size()) + nso_header.segments[2].bss_size);

    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        codeset.segments[i].size = PageAlignSize(codeset.segments[i].size);
    }

    const auto name = nso_file.GetName();
    const bool patch_image =
        pm && (pm->HasNSOPatch(nso_header.build_id, name) || Settings::values.dump_nso);
    // The bss stays out of the host image unless something edits it: a bss of gigabytes was
    // committed twice at boot, as host zeros and again as their copy into DRAM.
    bool full_image = patch_image;
#ifdef HAS_NCE
    full_image = full_image || patches != nullptr;
#endif
    if (full_image) {
        codeset.memory.resize(image_size);
    } else {
        codeset.bss_tail = image_size - codeset.memory.size();
    }

    // Apply patches if necessary
    if (patch_image) {
        std::span<u8> patchable_section(codeset.memory.data() + module_start, codeset.memory.size() - module_start);
        std::vector<u8> pi_header(sizeof(NSOHeader) + patchable_section.size());
        std::memcpy(pi_header.data(), &nso_header, sizeof(NSOHeader));
        std::memcpy(pi_header.data() + sizeof(NSOHeader), patchable_section.data(),
                    patchable_section.size());

        pi_header = pm->PatchNSO(pi_header, name);

        std::copy(pi_header.begin() + sizeof(NSOHeader), pi_header.end(), patchable_section.data());
    }

#ifdef HAS_NCE
    // If we are computing the process code layout and using nce backend, patch.
    const auto& code = codeset.CodeSegment();
    auto* patch = patches ? &patches->operator[](patch_index) : nullptr;
    if (patch && !load_into_process) {
        //Set module ID using build_id from the NSO header
        patch->SetModuleID(nso_header.build_id);
        // Patch SVCs and MRS calls in the guest code
        while (!patch->PatchText(codeset.memory, code)) {
            patch = &patches->emplace_back();
            patch->SetModuleID(nso_header.build_id);  // In case the patcher is changed for big modules, the new patcher should also have the build_id
        }
    } else if (patch) {
        // Relocate code patch and copy to the program image.
        // Save size before RelocateAndCopy (which may resize)
        const size_t size_before_relocate = codeset.memory.size();
        if (patch->RelocateAndCopy(load_base, code, codeset.memory, &process.GetPostHandlers())) {
            // Update patch section.
            auto& patch_segment = codeset.PatchSegment();
            auto& post_patch_segment = codeset.PostPatchSegment();
            const auto patch_mode = patch->GetPatchMode();
            if (patch_mode == Core::NCE::PatchMode::PreText) {
                patch_segment.addr = 0;
                patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            } else if (patch_mode == Core::NCE::PatchMode::Split) {
                // For Split-mode, we are using pre-patch buffer at start, post-patch buffer at end
                patch_segment.addr = 0;
                patch_segment.size = static_cast<u32>(patch->GetPreSectionSize());
                post_patch_segment.addr = size_before_relocate;
                post_patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            } else {
                patch_segment.addr = image_size;
                patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            }
        }

        // Refresh image_size to take account the patch section if it was added by RelocateAndCopy
        image_size = static_cast<u32>(codeset.memory.size());
    }
#endif

    // If we aren't actually loading (i.e. just computing the process code layout), we are done
    if (!load_into_process) {
#ifdef HAS_NCE
        // Ok, so for Split mode, we need to account for pre-patch and post-patch space
        // which will be added during RelocateAndCopy in the second pass. Where it crashed
        // in Android Studio at PreText. May be a better way. Works for now.
        if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::Split) {
            return load_base + patch->GetPreSectionSize() + image_size + patch->GetSectionSize();
        } else if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::PreText) {
            return load_base + patch->GetSectionSize() + image_size;
        } else if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::PostData) {
            return load_base + image_size + patch->GetSectionSize();
        }
#endif
        return load_base + image_size;
    }

    // Apply cheats if they exist and the program has a valid title ID
    if (pm) {
        // Where the code and the constants end and what the program writes begins.
        const u64 data_offset = module_start + nso_header.segments[2].location;
        // TODO(Maufeat): Check if there is a better way to check
        if (name == "main") {
            system.SetApplicationProcessBuildID(nso_header.build_id);
            system.SetApplicationProcessMainRegion(load_base, image_size, data_offset);
        }

        const auto cheats = pm->CreateCheatList(nso_header.build_id);
        if (!cheats.empty()) {
            system.RegisterCheatList(cheats, nso_header.build_id, load_base, image_size,
                                     data_offset);
        }
    }

    if (name == "main" && load_into_process) {
        LogCodeReferences(codeset);
        const std::size_t code_end =
            module_start + nso_header.segments[0].location + nso_header.segments[0].size;
        ApplyDistanceFloor(codeset, nso_header, code_end);
        PrepareRunSpeed(codeset, nso_header, code_end);
    }

    // Load codeset for current process
    process.LoadModule(system.Kernel(), std::move(codeset), load_base);
    return load_base + image_size;
}

AppLoader_NSO::LoadResult AppLoader_NSO::Load(Kernel::KProcess& process, Core::System& system) {
    if (is_loaded) {
        return {ResultStatus::ErrorAlreadyLoaded, {}};
    }

    modules.clear();

    // Load module
    const VAddr base_address = GetInteger(process.GetEntryPoint());
    if (!LoadModule(process, system, *file, base_address, true, true)) {
        return {ResultStatus::ErrorLoadingNSO, {}};
    }

    modules.insert_or_assign(base_address, file->GetName());
    LOG_DEBUG(Loader, "loaded module {} @ {:#x}", file->GetName(), base_address);

    is_loaded = true;
    return {ResultStatus::Success, LoadParameters{Kernel::KThread::DefaultThreadPriority,
                                                  Core::Memory::DEFAULT_STACK_SIZE}};
}

ResultStatus AppLoader_NSO::ReadNSOModules(Modules& out_modules) {
    out_modules = this->modules;
    return ResultStatus::Success;
}

} // namespace Loader

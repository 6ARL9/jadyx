// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <vector>

#include "common/common_types.h"

namespace Common {

/// How far each mapped guest page is from its host memory, and which of those distances most pages
/// have. The game asks for its memory in a few big pieces, so most of its data tends to share one.
class PageOffsets {
public:
    struct Share {
        u64 offset;
        u64 pages;
        /// First page of the longest piece with this distance.
        u64 begin;
        u64 run_pages;
    };

    /// The pages [begin, end) are now `offset` away from their host memory.
    void Map(u64 begin, u64 end, u64 offset) {
        if (begin >= end) {
            return;
        }
        Unmap(begin, end);
        const u64 pages = end - begin;
        auto next = runs.lower_bound(begin);
        if (next != runs.end() && next->first == end && next->second.offset == offset) {
            end = next->second.end;
            next = runs.erase(next);
        }
        if (next != runs.begin()) {
            if (auto& before = std::prev(next)->second; before.end == begin && before.offset == offset) {
                before.end = end;
                Add(offset, pages);
                return;
            }
        }
        runs.emplace_hint(next, begin, Run{end, offset});
        Add(offset, pages);
    }

    /// The pages [begin, end) are no longer mapped.
    void Unmap(u64 begin, u64 end) {
        if (begin >= end) {
            return;
        }
        auto it = runs.lower_bound(begin);
        if (it != runs.begin()) {
            const auto before = std::prev(it);
            const Run run = before->second;
            if (run.end > begin) {
                before->second.end = begin;
                Remove(run.offset, std::min(run.end, end) - begin);
                if (run.end > end) {
                    runs.emplace(end, run);
                    return;
                }
            }
        }
        while (it != runs.end() && it->first < end) {
            const Run run = it->second;
            Remove(run.offset, std::min(run.end, end) - it->first);
            it = runs.erase(it);
            if (run.end > end) {
                runs.emplace_hint(it, end, run);
                return;
            }
        }
    }

    /// The distance most mapped pages have, 0 with none mapped.
    [[nodiscard]] u64 Most() const {
        return most_pages != 0 ? most : 0;
    }
    [[nodiscard]] u64 MostPages() const {
        return most_pages;
    }
    [[nodiscard]] u64 MappedPages() const {
        return mapped_pages;
    }
    [[nodiscard]] std::size_t Distances() const {
        return pages_at.size();
    }

    /// The distances that cover most pages, at most `count` of them.
    [[nodiscard]] std::vector<Share> Largest(std::size_t count) const {
        std::map<u64, Share> shares;
        for (const auto& [begin, run] : runs) {
            auto& share = shares.try_emplace(run.offset, Share{run.offset, 0, begin, 0}).first->second;
            share.pages += run.end - begin;
            if (run.end - begin > share.run_pages) {
                share.begin = begin;
                share.run_pages = run.end - begin;
            }
        }
        std::vector<Share> sorted;
        for (const auto& [offset, share] : shares) {
            sorted.push_back(share);
        }
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const Share& a, const Share& b) { return a.pages > b.pages; });
        sorted.resize(std::min(sorted.size(), count));
        return sorted;
    }

private:
    struct Run {
        u64 end;
        u64 offset;
    };

    void Add(u64 offset, u64 pages) {
        mapped_pages += pages;
        const u64 now = pages_at[offset] += pages;
        if (offset == most || now > most_pages) {
            most = offset;
            most_pages = now;
        }
    }

    void Remove(u64 offset, u64 pages) {
        mapped_pages -= pages;
        const auto it = pages_at.find(offset);
        it->second -= pages;
        const u64 left = it->second;
        if (left == 0) {
            pages_at.erase(it);
        }
        if (offset != most) {
            return;
        }
        most_pages = left;
        for (const auto& [other, count] : pages_at) {
            if (count > most_pages) {
                most = other;
                most_pages = count;
            }
        }
    }

    /// First page of each piece with one distance.
    std::map<u64, Run> runs;
    std::map<u64, u64> pages_at;
    u64 mapped_pages{};
    u64 most{};
    u64 most_pages{};
};

} // namespace Common

// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How an indirect draw's arguments get to ExecuteIndirect. By default the draw's record is rebuilt in
// a buffer of ours (IndirectArgumentRing): a copy of what the CPU knows, a wait for it, and the copies
// of the guest's words, the number of draws among them. With boot.cfg "indirect_direct=1" the guest's
// own memory is used where nothing of the record is missing from it, and where something is, the copies
// never overlap, so none waits for another. Free of D3D12 so it can be tested on its own
// (tools/xbox/tests/indirect-path.cpp).

#include "common/common_types.h"

namespace D3D12 {

enum class IndirectPath : u8 {
    Rebuilt, ///< everything through our buffer
    Short,   ///< our buffer, but its parts written once and the count read from the guest's
    Guest,   ///< no copy at all
};

struct IndirectDraw {
    bool enabled{};         ///< the switch, and no capture that looks at the records
    bool indexed{};
    bool include_count{};
    bool reads_numbers{};   ///< a shader reads the draw's first vertex, base instance or index
    bool args_readable{};   ///< the arguments' buffer is in a state ExecuteIndirect reads
    bool count_readable{};  ///< the count's too
    u32 max_draws{};
    u64 args_offset{};
    u64 count_offset{};
    u64 stride{};           ///< of the guest's records, in bytes
};

[[nodiscard]] constexpr IndirectPath ChooseIndirectPath(const IndirectDraw& draw) {
    const u64 record = (draw.indexed ? 5 : 4) * sizeof(u32);
    if (!draw.enabled || draw.max_draws == 0 ||
        (draw.include_count && (!draw.count_readable || draw.count_offset % 4 != 0))) {
        return IndirectPath::Rebuilt;
    }
    if (!draw.reads_numbers && draw.args_readable && draw.args_offset % 4 == 0 &&
        (draw.max_draws == 1 || draw.stride == record)) {
        return IndirectPath::Guest;
    }
    return draw.max_draws == 1 ? IndirectPath::Short : IndirectPath::Rebuilt;
}

} // namespace D3D12

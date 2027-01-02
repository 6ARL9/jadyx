// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the cheats page calls a cheat. The database has its names in English, often short ones; with
// the interface in Spanish those of Bayonetta 3 are shown in Spanish. A cheat is still saved and
// looked for by the name in its file.

#include <array>
#include <atomic>
#include <string_view>
#include <utility>

namespace Jadyx::Cheats {

/// The interface is in Spanish. Set when a page of cheats opens.
inline std::atomic<bool> spanish_names{false};

inline constexpr std::array<std::pair<std::string_view, std::string_view>, 33> SpanishNames{{
    {"#1 invincible ON", "#1 Invencible"},
    {"#2 invincible OFF", "#2 Invencible: quitar"},
    {"#3 Inf HP", "#3 Vida infinita"},
    {"#4 inf magic", "#4 Magia infinita"},
    {"#5 2x damage", "#5 Daño x2"},
    {"#6 4x damage", "#6 Daño x4"},
    {"#7 damage restoration", "#7 Daño normal"},
    {"#8 inf jump", "#8 Saltos infinitos"},
    {"#9 Inf props", "#9 Los objetos no bajan"},
    {"#10 Inf material", "#10 Los materiales no bajan"},
    {"#11 Inf Halo", "#11 Halos infinitos"},
    {"#12 8x Halo", "#12 Halos ganados x8"},
    {"#13 8x Seed", "#13 Semillas ganadas x8"},
    {"#14 8x combo", "#14 Combo x8"},
    {"#15 All cloth unlocked", "#15 Todos los trajes"},
    {"#16 Unlock all weapons", "#16 Todas las armas"},
    {"#17 Unlock all accessories", "#17 Todos los accesorios"},
    {"#18 Unlock all summoned beasts", "#18 Todos los demonios"},
    {"#19 Instant mana recovery", "#19 La magia se recupera al instante"},
    {"#20 automatic witch time", "#20 Tiempo brujo automático"},
    {"#21 Witch heart", "#21 Corazón de bruja"},
    {"#22 Pearl of the Moon", "#22 Perla lunar"},
    {"#23 Movement speed 1.5x", "#23 Velocidad al moverse x1,5"},
    {"#24 Movement speed 2x", "#24 Velocidad al moverse x2"},
    {"#25 movement speed reset", "#25 Velocidad normal"},
    {"#26 Inf bullets/bows", "#26 Munición infinita"},
    {"#27 Inf Attack BUFF", "#27 El ataque aumentado no se acaba"},
    {"#28 Inf Battle time", "#28 El tiempo del combate no corre"},
    {"#29 Inf Rage", "#29 Furia infinita"},
    {"#30 Challenge mode inf time", "#30 Desafíos sin límite de tiempo"},
    {"#31 Witch mechanism inf time", "#31 Mecanismos de bruja sin límite de tiempo"},
    {"#32 timer working again", "#32 Los relojes vuelven a correr"},
    {"#33 Skill restrictions lifted", "#33 Habilidades sin restricciones"},
}};

[[nodiscard]] inline std::string_view ShownName(std::string_view name) {
    if (spanish_names.load(std::memory_order_relaxed)) {
        for (const auto& [english, spanish] : SpanishNames) {
            if (english == name) return spanish;
        }
    }
    return name;
}

} // namespace Jadyx::Cheats

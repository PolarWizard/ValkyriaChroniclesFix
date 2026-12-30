/*
 * MIT License
 *
 * Copyright (c) 2025 Dominik Protasewicz
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/**
 * @file battle_options.cpp
 * @brief Options that change the rules of battles.
 */

#include <algorithm>

#include "battle_options.hpp"
#include "fixed_step.hpp"

using FixedStep::field;

namespace
{
    constexpr i32 maxEnemyLevel = 25;   ///< The bonus ends here. Aces get five more levels from the game after that.

    BattleOptions::Options options{};

    /**
     * @brief Raises the level of enemies (`enemyLevelBonus`).
     *
     * @details
     * How was this found?
     * `FUN_005ef8c0` sets up a unit when a battle starts. It takes the level of the unit's class from the stage's data:
     * from `+0x130` for the player's side, from `+0xd4` for the enemy's. The side is at `[ebp+0x08]`: its stage at `+0x00`,
     * 0 if there is none, and which side it is at `+0x08`, 1 for the enemy.
     *
     * Why it works:
     * The hook sits where the paths for the sides meet again, with the level in ECX. The game goes on to work out
     * health, aim and evasion from the level. Tanks have no level, and units with stats of their own, such as named
     * characters, do not come here.
     *
     * @return void
     */
    void raiseEnemyLevels(Utils::ModuleInfo& module) {
        Utils::SignatureHook hook {
            .tag = __func__,
            .signature = "8B 8C 90 D4 00 00 00    EB 07    8B 8C 90 30 01 00 00    8B 55 0C",
            .offset = 0x10
        };
        Utils::injectHook(options.enemyLevelBonus > 0, module, hook,
            [](SafetyHookContext& ctx) {
                uintptr_t side = field<uintptr_t>(ctx.ebp, 0x08);
                if (field<uintptr_t>(side, 0x00) != 0 && field<i32>(side, 0x08) == 1) {
                    i32 level = static_cast<i32>(ctx.ecx);
                    ctx.ecx = (std::max)(level, (std::min)(level + options.enemyLevelBonus, maxEnemyLevel));
                }
            }
        );
    }

    /**
     * @brief Allows more turns for each rank (`rankExtraTurns`).
     *
     * @details
     * How was this found?
     * `FUN_0060b740` finds the rank after a battle. It compares the turns with four numbers of the stage: `+0x14` for A,
     * `+0x18` for B, `+0x1c` for C and `+0x20` for D, which is also the last turn of the battle. The book compares the
     * best turn it has saved with the same numbers (`FUN_005a7e80`).
     *
     * Why it works:
     * `FUN_005e0b60` and `FUN_005e0bf0` run once for each of these records when the game loads them. The hooks change the
     * record (ESI) there, so all screens agree. Saves only hold the turns.
     *
     * @return void
     */
    void allowMoreTurns(Utils::ModuleInfo& module) {
        auto extend = [](SafetyHookContext& ctx) {
            i32 last = field<i32>(ctx.esi, 0x20);
            for (uintptr_t rank : { 0x14, 0x18, 0x1c }) {
                i32& turns = field<i32>(ctx.esi, rank);
                if (turns > 0) {
                    turns = (std::max)(turns, (std::min)(turns + options.rankExtraTurns, last));
                }
            }
        };
        Utils::SignatureHook hook {
            .tag = __func__,
            .signature = "68 1F 27 00 00    E8 ?? ?? ?? ??    83 C4 10    89 37",
            .offset = 0x0D
        };
        Utils::SignatureHook hookBoth {
            .tag = __func__,
            .signature = "68 1F 27 00 00    E8 ?? ?? ?? ??    83 C4 10    89 77 04    89 37",
            .offset = 0x0D
        };
        Utils::injectHook(options.rankExtraTurns > 0, module, hook, extend);
        Utils::injectHook(options.rankExtraTurns > 0, module, hookBoth, extend);
    }
}

void BattleOptions::install(Utils::ModuleInfo& module, const Options& chosen) {
    options = chosen;
    raiseEnemyLevels(module);
    allowMoreTurns(module);
}

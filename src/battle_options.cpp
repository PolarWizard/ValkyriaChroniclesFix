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

    /**
     * @brief The weapon that a unit fires at soldiers who move, or 0. The same choice as in the game's `FUN_005fbdc0`.
     */
    uintptr_t reactionWeapon(uintptr_t unit) {
        for (uintptr_t slot = 0; slot < 5; slot++) {
            uintptr_t weapon = field<uintptr_t>(unit, 0x90 + slot * 4);
            if (weapon != 0 && field<u32>(field<uintptr_t>(weapon, 0x08), 0x6c) != 0) {
                return weapon;
            }
        }
        return 0;
    }

    /**
     * @brief Shows on the command map where the enemies you can see fire at soldiers who move (`showEnemyRanges`).
     *
     * @details
     * How was this found?
     * The game has a function for this that never runs, `FUN_004eaa80`, for its debug switch "Draw Interception Area". For
     * each enemy it has `FUN_004eac70` draw a red area as wide as its view and as far as its weapon reaches, up to the first
     * obstacle. It belongs to `SlgSystemStateSelectUnit`, the state of the command map, but its slot in the class's table is
     * one that no part of the game calls. `FUN_00488840` decides in battle whether a unit fires at one that moves.
     *
     * Why it works:
     * - Slot 9 of the table (`0x008e46d8`) is called to draw the object (`FUN_008172b0`) and empty here. The function goes
     *   there. It takes no arguments and only draws while the map is open.
     * - Bit 15 of the object's flags (`+0x20`) turns drawing off. The constructor (`FUN_004ea4d0`) clears another bit there,
     *   the patch makes it clear this one too.
     * - The function leaves out units that the 3D view does not show, which are all of them on the map. The hook `seen`
     *   replaces the result of that test by the unit's own flags: 0x20000000 is set while the other side sees the unit
     *   (`FUN_0047bac0`, cleared in `FUN_0047be60`), 0x20 and 0x40000 are for units in hiding. It also leaves out units
     *   that never fire at one that moves, and those without a first weapon (`+0x90`) or without a model of their own
     *   (`[+0x278]`), on which the function would crash. Two guns of the big tank in chapter 16 have no such model.
     * - The function takes the reach of the first weapon. That is the cannon of a tank, which fires at soldiers with its
     *   machine gun. The hook `reach` puts in the right one (`[esp+0x4c]`), with the size of both units as in battle.
     * - The function draws steps of 6.1 degrees, but one or two too few at one edge. The hook `width` rounds up (EAX).
     *
     * @return void
     */
    void drawEnemyRanges(Utils::ModuleInfo& module) {
        if (!options.showEnemyRanges) {
            return;
        }
        Utils::SignatureHook seen {
            .tag = __func__,
            .signature = "FF D2    85 C0    74 4F    8B 86 94 02 00 00    8B 48 04    F6 41 44 46",
            .offset = 0x02
        };
        Utils::SignatureHook reach {
            .tag = __func__,
            .signature = "D9 5C 24 4C    74 13    8B 13    8B 42 50    8B CB    FF D0    C7 83 64 01 00 00",
            .offset = 0x04
        };
        Utils::SignatureHook width {
            .tag = __func__,
            .signature = "89 54 24 48    3B C7    0F 8E ?? ?? ?? ??    D9 84 24 88 00 00 00",
            .offset = 0
        };
        // `and dword [esi+0x20], 0xf7ffffff; mov [esi], table`
        std::string constructor = "81 66 20 FF FF FF F7    C7 06 ?? ?? ?? ??    C7 46 60 ?? ?? ?? ??    C7 86 80 00 00 00 ?? ?? ?? ??    C7 46 04 53 53 53 55";
        // `FUN_004eaa60`, which ends with a jump to `FUN_004eaa80`.
        std::string draw = "A1 ?? ?? ?? ??    85 C0    74 14    8B 88 6C 02 00 00    E8 ?? ?? ?? ??    85 C0    74 05    E9";
        uintptr_t flags = Utils::patternScan(module.address, constructor);
        uintptr_t function = Utils::patternScan(module.address, draw);
        if (flags == 0 || function == 0) {
            LOG("Did not find the class of the command map");
            return;
        }
        bool hooked = Utils::injectHook(true, module, seen,
            [](SafetyHookContext& ctx) {
                uintptr_t unit = field<uintptr_t>(ctx.esi, 0x294);
                u32 state = field<u32>(field<uintptr_t>(unit, 0x04), 0x44);
                uintptr_t models = field<uintptr_t>(ctx.esi, 0x278);
                ctx.eax = (state & 0x20040020) == 0x20000000 && field<uintptr_t>(unit, 0x90) != 0 && reactionWeapon(unit) != 0 &&
                    models != 0 && field<uintptr_t>(models, 0) != 0;
            }
        ) && Utils::injectHook(true, module, reach,
            [](SafetyHookContext& ctx) {
                constexpr f32 soldierRadius = 4.0f;
                uintptr_t weapon = reactionWeapon(field<uintptr_t>(ctx.ebx, 0x294));
                field<f32>(ctx.esp, 0x4c) = field<f32>(field<uintptr_t>(weapon, 0x08), 0xbc) + field<f32>(ctx.ebx, 0x2ec) + soldierRadius;
            }
        ) && Utils::injectHook(true, module, width,
            [](SafetyHookContext& ctx) {
                // EDX is what is left of the angle. The function draws one step less than EAX says.
                ctx.eax += ctx.edx != 0 ? 2 : 1;
            }
        );
        if (!hooked) {
            return;
        }
        function += 0x20;
        std::string bit = "7F";
        std::string address = Utils::bytesToString({ reinterpret_cast<u8*>(&function), sizeof(function) });
        Utils::patch(flags + 0x04, bit);
        Utils::patch(field<uintptr_t>(flags, 0x09) + 0x24, address);
    }
}

void BattleOptions::install(Utils::ModuleInfo& module, const Options& chosen) {
    options = chosen;
    raiseEnemyLevels(module);
    allowMoreTurns(module);
    drawEnemyRanges(module);
}

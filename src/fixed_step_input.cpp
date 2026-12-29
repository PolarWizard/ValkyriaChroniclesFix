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
 * @file fixed_step_input.cpp
 * @brief Keeps the speed of turning and aiming when the logic runs at another rate than 60 steps per second.
 */

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        /// 1 + 0.8 + 0.8^2 + ..., one summand for each 1/60 s of a step.
        constexpr f32 turnFactor = [] {
            f32 sum = 0.0f;
            for (f32 part = 1.0f, time = 0.0f; time < stepTime; time += 1.0f) {
                sum += part;
                part *= 0.8f;
            }
            return sum;
        }();

        /// How much further ahead the spring of the player's tank pulls, see below. Measured: 1.22 at 30 steps per second.
        constexpr f32 driveLead = 1.0f + 0.22f * (stepTime - 1.0f);

        /// Converts speeds per 1/60 s to speeds per step.
        void perStep(uintptr_t record, std::initializer_list<uintptr_t> speeds) {
            for (uintptr_t offset : speeds) {
                field<f32>(record, offset) *= stepTime;
            }
        }

        constexpr i32 turnUpdates = static_cast<i32>(8 / stepTime + 0.5f);      ///< The turn to a target, 8 at 60 FPS.

        uintptr_t runSteps;         ///< `FUN_0055aeb0`: one step of the list at EAX.
        bool (*isEnemyPhase)();     ///< `FUN_005cb070`.

        /// Does the steps that this update is short of. The game does the last one itself.
        void catchUp(uintptr_t object, bool (*isWaiting)(uintptr_t)) {
            for (f32 time = 1.0f; time < stepTime && isWaiting(object) && !isEnemyPhase(); time += 1.0f) {
                __asm {
                    mov eax, object
                    add eax, 0x80
                    call runSteps
                }
            }
        }

        /**
         * @brief Makes getting into and out of aim as fast as at 60 FPS.
         *
         * @details
         * The game counts updates there, not time. The camera on its way is not affected, it uses the time step.
         *
         * How was this found?
         * Two objects do one step of a list per update, with `FUN_0055aeb0`: the attack state (list `0x017534c0`, update
         * `FUN_004e75a0`) and its `SlgScopeMain` (list `0x01753f18`, update `FUN_0050bcf0`). It takes them 9 updates until
         * the object that aims exists, and 6 to get back to action mode. In both, the list is at `+0x80`, the current step
         * at `+0xe4` and the first one at `+0xc4`, with the progress at `+0x08` of a step.
         * - Attack state: `+0x228` is the `SlgScopeMain`, `+0x22c` whether the player shot, `+0x264` is set for an
         *   interception.
         * - `SlgScopeMain`: `+0xf0` is 2 while the player aims, `+0x20c` whether the player shot. Bit
         *   `0x08000000` at `+0x08` says that it is done.
         *
         * The object that aims, updated by `FUN_00503c70`, turns to the target in 8 updates, counted down at `+0x2d4`, and
         * waits 5 more at `+0x1a0`. `FUN_00500830` starts the turn and also corrects it after each update, then with the
         * updates that are left. `FUN_005007e0` and `FUN_00509700` turn to where no target is. `+0x144` is the wait after
         * the camera changed the shoulder. `FUN_00501ff0` gives the soldier 20 updates to raise the weapon, counted at
         * `+0x140`, and then lets `+0x2cc` fall by 0.05 per update.
         *
         * Why it works:
         * The steps before and after aiming do not wait for anything else, so several of them fit into one update. What
         * follows a shot, and all that the enemy does, keeps one step per update: evasion depends on it.
         */
        void hookAimWaits() {
            static uintptr_t attackVtable, scopeVtable;
            attackVtable = field<uintptr_t>(find("C7 06 ?? ?? ?? ??    C7 46 60 ?? ?? ?? ??    89 45 E0    C7 00 ?? ?? ?? ??    C7 46 04 53 53 41 54"), 0x02);
            scopeVtable = field<uintptr_t>(find("C7 07 ?? ?? ?? ??    C7 47 60 ?? ?? ?? ??    C7 06 ?? ?? ?? ??    E8 ?? ?? ?? ??    8B 4D F4    8B C7    5F"), 0x02);
            const uintptr_t scopeUpdate = find("8D 4E 60    FF D2    8D 86 80 00 00 00    5E    E9") + 0x05;
            runSteps = scopeUpdate + 0x0c + field<u32>(scopeUpdate, 0x08);
            const uintptr_t phase = find("E8 ?? ?? ?? ??    85 C0    74 13    8B 97 E4 00 00 00    C7 42 08 06 00 00 00");
            isEnemyPhase = reinterpret_cast<bool (*)()>(phase + 0x05 + field<u32>(phase, 0x01));

            hook(field<uintptr_t>(attackVtable, 0x04), [](SafetyHookContext& ctx) {
                if (field<uintptr_t>(ctx.ecx, 0x00) == attackVtable) {
                    catchUp(ctx.ecx, [](uintptr_t state) {
                        const uintptr_t scope = field<uintptr_t>(state, 0x228);
                        const bool isScopeDone = scope == 0 || ((field<u32>(scope, 0x08) & 0x08000000) != 0 && field<i32>(scope, 0x20c) == 0);
                        const i32 progress = field<i32>(state, 0xcc);
                        const bool hasShot = progress == 6 && field<uintptr_t>(state, 0xe4) == state + 0xc4 && field<i32>(state, 0x22c) != 0;
                        return isScopeDone && field<i32>(state, 0x264) == 0 && !hasShot && (progress <= 6 || progress == 0x22);
                    });
                }
            });
            hook(scopeUpdate, [](SafetyHookContext& ctx) {
                if (field<uintptr_t>(ctx.esi, 0x00) == scopeVtable) {
                    catchUp(ctx.esi, [](uintptr_t scope) {
                        return field<i32>(scope, 0xf0) != 2 && field<i32>(scope, 0x20c) == 0;
                    });
                }
            });

            hook(find("39 4D 10    75 06    89 8B D4 02 00 00"), [](SafetyHookContext& ctx) {
                i32& turn = field<i32>(ctx.ebp, 0x10);
                if (turn == 8) {
                    turn = field<i32>(ctx.ebx, 0x2d4) = turnUpdates;
                }
            });
            constexpr auto shortenTurn = [](SafetyHookContext& ctx) {
                field<i32>(ctx.esp, 0x00) = turnUpdates;
            };
            hook(find("6A 08    56    E8 ?? ?? ?? ??    5E    5D    C2 08 00") + 0x02, shortenTurn);
            hook(find("6A 08    8D 97 70 01 00 00    51") + 0x02, shortenTurn);
            hook(find("8B 83 A0 01 00 00    3B C6    7E 09    48"), [](SafetyHookContext& ctx) {
                i32& wait = field<i32>(ctx.ebx, 0x1a0);
                wait = (std::max)(wait - (static_cast<i32>(stepTime) - 1), 0);
            });
            hook(find("FF 86 40 01 00 00    83 BE 28 03 00 00 00"), [](SafetyHookContext& ctx) {
                field<i32>(ctx.esi, 0x140) += static_cast<i32>(stepTime) - 1;
            });
            hook(find("D9 86 CC 02 00 00    DC 25"), [](SafetyHookContext& ctx) {
                field<f32>(ctx.esi, 0x2cc) -= 0.05f * (stepTime - 1.0f);
            });
            hook(find("D9 83 44 01 00 00    DC 25"), [](SafetyHookContext& ctx) {
                field<f32>(ctx.ebx, 0x144) -= stepTime - 1.0f;
            });
            hook(find("D9 86 44 01 00 00    DC 25"), [](SafetyHookContext& ctx) {
                field<f32>(ctx.esi, 0x144) -= stepTime - 1.0f;
            });
        }
    }

    /**
     * @brief Makes turning, aiming, the scope's zoom and the map cursor as fast as they are at 60 FPS.
     *
     * @details
     * The game adds a fixed angle per update for a stick, a key or the d-pad. With fewer updates per second, all of it
     * gets slower: at 30 steps, half as fast. The mouse is the opposite. Its counts since the last update already grow
     * with the length of the step, and the game multiplies them by the time step once more.
     *
     * The player's tank drives as fast as at 60 FPS as well, and gets as far on one action gauge as before.
     *
     * Not covered, at 30 steps: closing a window with a question takes 0.1 to 0.2 s longer, because the game counts updates
     * there, in steps that all windows share. The body of a tank turns faster at first and slower later than at 60 FPS. The
     * Shamrock turns more slowly and drives about 9% slower, and in reverse the Edelweiss starts faster. A tank of the
     * computer is up to 17% too slow or 8% too fast, depending on its speed. A notch of the mouse wheel holds the zoom
     * button for one step, so it zooms the scope by twice as much.
     *
     * How was this found?
     * The speeds come from three records of the battle parameters (`[0x01b83eb4]`), in degrees or units per update:
     * - `+0x1130`, aiming: `+0x38` infantry and tanks with the d-pad, `+0x3c` with stick, keys or mouse, `+0x40` the
     *   scope's zoom, `+0x48` and `+0x4c` yaw, `+0x50` and `+0x54` pitch of weapons with a curved shot. Read by
     *   `FUN_00507a00` (infantry), `FUN_0050a140` (tanks) and `FUN_00503690` (zoom).
     * - `+0x1350`, action mode: `+0x04` the camera (`FUN_0044d2a0`), and the view around a unit (`FUN_004e9410`).
     * - `+0x13b0`, command mode: `+0x0c` the cursor (`FUN_00512ce0`).
     * Each record has a function that the game calls with the freshly loaded data: `FUN_005e0a70`, `FUN_005dfba0` and
     * `FUN_005dfbc0`. The hooks are where the record is in EAX, EDI and ECX.
     *
     * The mouse is read in `FUN_00823390`. `0x00823444` stores its scale, time step * 0.016, at `[esp+0x1c]`.
     *
     * A soldier turns by a fifth of the angle that is left in each update, and does not walk before the rest is below 60
     * degrees. `FUN_004ccc60` has this fifth in EAX at `0x004cccda`.
     *
     * The body of a tank follows a heading that `FUN_004d0540` keeps at most 2 degrees ahead of it, at `[ebx+0x160]`. At
     * `0x004d0889` EAX is how far the heading has to move to get there. The game multiplies it by the time step.
     *
     * A tank is a physics body on a spring. In each update the game puts the other end of the spring ahead of the body, and
     * this lead decides the speed. For the player's tank (`FUN_004d0540`) it is the speed at `[ebx+0x148]` times
     * `FUN_004d03c0`, called behind `0x004d09c0`: a table of the time step, 1.25 for 1 and 1.7 for 2, meant to give the same
     * speed at any frame rate. The gauge pays for the distance driven, whatever the lead is.
     *
     * Why it works:
     * All readers of these fields add them once per update, so scaling them where they are loaded reaches every
     * input device. The turn towards a target that the game makes by itself is up to [`hookAimWaits`].
     * The mouse is added to the stick before the speed is applied. Dividing its scale by the time step twice makes it
     * a speed per 1/60 s as well: the same counts turn by the same angle as at 60 FPS.
     *
     * A soldier has four fifths of the angle left after 1/60 s, and turns a fifth of that in the next 1/60 s. The sum for
     * one step is [`turnFactor`] times the first fifth.
     *
     * With a time step of 2, the heading of a tank moves twice as far as it has to, and back again in the next step: the
     * body shakes. Divided by the time step beforehand, it gets where the game wants it, as with a time step of 1.
     *
     * The physics always runs in steps of 1/60 s, so with a time step of 2 the same lead pulls for two of them. The table
     * makes up for too little of that. [`driveLead`] is measured with the Edelweiss, against the unmodified game at 60 FPS
     * on the same ground.
     */
    const Channel inputChannel {
        .install = [] {
            hookAimWaits();
            hook(find("8B 40 0C    D9 40 30    8B 0D ?? ?? ?? ??    DC C8    89 81") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.eax, { 0x38, 0x3c, 0x40, 0x48, 0x4c, 0x50, 0x54 });
            });
            hook(find("8B 78 0C    81 C6 50 13 00 00") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.edi, { 0x04 });
            });
            hook(find("8B 48 0C    8B 15 ?? ?? ?? ??    89 8A B0 13 00 00") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.ecx, { 0x0c });
            });
            hook(find("D9 5C 24 1C    89 86 78 25 00 00") + 0x04, [](SafetyHookContext& ctx) {
                field<f32>(ctx.esp, 0x1c) /= stepTime * stepTime;
            });
            hook(find("85 C0    75 05    B8 B6 00 00 00    50    8B 45 08") + 0x09, [](SafetyHookContext& ctx) {
                ctx.eax = static_cast<i32>(static_cast<i32>(ctx.eax) * turnFactor);
            });
            hook(find("89 44 24 14    DB 44 24 14    D8 0D ?? ?? ?? ??    E8 ?? ?? ?? ??    8B 8B 60 01 00 00"), [](SafetyHookContext& ctx) {
                ctx.eax = static_cast<i32>(static_cast<i32>(ctx.eax) / stepTime);
            });
            hook(find("D9 05 ?? ?? ?? ??    51    D9 1C 24    E8 ?? ?? ?? ??    D8 8B 48 01 00 00"), [](SafetyHookContext& ctx) {
                field<f32>(ctx.ebx, 0x148) *= driveLead;
            });
        },
        .capture = [] {},
        .open = [](f32, bool) {},
        .close = [] {},
        .forget = [] {},
    };
}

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

        /// Converts speeds per 1/60 s to speeds per step.
        void perStep(uintptr_t record, std::initializer_list<uintptr_t> speeds) {
            for (uintptr_t offset : speeds) {
                field<f32>(record, offset) *= stepTime;
            }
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
     * Not covered: at 30 steps it takes 0.3 s longer to get into aim, because the game counts updates there, and tanks drive
     * about 12% slower, both as in the unmodified game at 30 FPS. The body of a tank turns about 20% faster, for an unknown
     * reason. A notch of the mouse wheel holds the zoom button for one step, so it zooms the scope by twice as much.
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
     * Why it works:
     * All readers of these fields add them once per update, so scaling them where they are loaded reaches every
     * input device. The turn towards a target that the game makes by itself uses other values and stays as it is.
     * The mouse is added to the stick before the speed is applied. Dividing its scale by the time step twice makes it
     * a speed per 1/60 s as well: the same counts turn by the same angle as at 60 FPS.
     *
     * A soldier has four fifths of the angle left after 1/60 s, and turns a fifth of that in the next 1/60 s. The sum for
     * one step is [`turnFactor`] times the first fifth.
     *
     * With a time step of 2, the heading of a tank moves twice as far as it has to, and back again in the next step: the
     * body shakes. Divided by the time step beforehand, it gets where the game wants it, as with a time step of 1.
     */
    const Channel inputChannel {
        .install = [] {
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
        },
        .capture = [] {},
        .open = [](f32, bool) {},
        .close = [] {},
        .forget = [] {},
    };
}

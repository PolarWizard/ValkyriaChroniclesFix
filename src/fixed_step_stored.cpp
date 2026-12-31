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
 * @file fixed_step_stored.cpp
 * @brief Gives animations and timers the right time step where they read a wrong one or none.
 */

#include <windows.h>
#include <array>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        const f32 fullStep = stepTime;  ///< What the patched instructions read. It has to stay in memory.
        const f32* timeStep = nullptr;  ///< `0x01a7c5ac`: the time step of the running step.

        /// What animations that count updates move by in a step, as far as in 1/30 s at 60 FPS.
        const f64 waterStep = 1.0 * stepTime;
        const f64 dashStep = 0.2 * stepTime;
        /// A little more than twice 0.1: the path starts again above 1, and has to get there in 5 steps. 5 times 0.2 is just 1.
        const f64 pathStep = 0.1000001 * stepTime;
    }

    /**
     * @brief Corrects the objects that take a speed from the time step once and keep it, and the letters of the loading screen.
     *
     * @details
     * The letters of "Now Loading" are written at `0x005e7149`: `FUN_005e70f0` adds 0.1 time steps to `+0x90` of
     * `VlLoading` in each update, and 120 is one word. While loading, a pass has 20 updates. The unmodified game waits
     * between two passes, so a word takes a second at every frame rate. Here nothing waits, and a second had up to 17 words.
     * With the time since the last pass as the step it takes a second again.
     *
     * Behind a black screen or an opaque fade the steps are shorter, see `shortestStep` in fixed_step.cpp. An object that
     * starts there keeps the speed for that short step, but goes on in full ones. The title screen took 16 s to build up at
     * 240 Hz instead of 2 s, and after loading a battle some models moved at half speed.
     *
     * How was this found?
     * `0x01a7c5ac` has about 230 readers. Most add it to a timer in each update. These store it, or a product of it:
     * - Interface animations: `0x00589a3c`, where `FUN_005898d0` starts one. It stores length / duration * step / 60 at
     *   `+0xa4`. `FUN_00589d20` adds that times the direction (`+0xa0`) to the position in each update.
     * - Models: `0x0056e96d`, stored at `+0xd78`. Motions in talk scenes: `0x005ddc72`, the time to blend into one:
     *   `0x00631156`.
     * - `VlSprite`, speed at `+0xb4`: message windows (`0x005ea7ac`, `0x005ea809`, `0x005ea871`), command lists
     *   (`0x005d9005`, `0x005d90a1`, `0x005d90f7`, `0x005d994e`), and two signs in battles (`0x005caa57`, `0x004ebdaa`).
     * - Battle: how long a notice (`0x00585d97`) and the unit cursor (`0x0052fed5`) stay, the pause between the enemy's
     *   radio messages (`0x00477acc`) and the drive of the Marmot (`0x0053df78`).
     *   A motion of a character that goes on after a pause (`0x0064933c`), and its cloth's restart (`0x00648e7d`).
     * - The sky (`0x005506ab`) and scrolling textures (`0x00552f1a`), stored at `+0x184` and behind it.
     * - The clock of the controller's vibration, set once at the start: `0x00613f57`.
     *
     * Why it works:
     * They read the full step instead: the address in the instruction, behind the 2 bytes of the opcode, is
     * replaced. In the shortened steps they are too fast then, but are not visible. Only an interface animation can be the
     * one picture on a black screen, and runs there for a second. So a hook at `0x00589d3a` takes back what is too much in a
     * short step, just before the game adds the speed. The object is in ECX, the position at `+0x60` of `[ecx+0x9c]`.
     *
     * Three animations add a constant in each update, so the unmodified game shows them faster the higher the frame rate.
     * They read twice the constant, for their speed at 60 FPS. The channels blend them between two steps:
     * - Water: `0x005cf745` adds 1 to the time its shader gets.
     * - The dashes from an enemy who fires at the unit that moves: `0x0047947b` takes 0.2 from `+0xac` of
     *   `SlgScoutDirection`. 1 is the distance of two dashes.
     * - The dashes on the path of a throw: `0x004f804b` adds 0.1 to `+0x104` of `SlgScInterfaceGrenade`, for a path that
     *   has changed. For one that has not, `0x004f7f1d` takes 0.1 from the texture position of its vertices.
     *
     * Not covered, because they never start behind a black screen: bullets (`0x00447a5e`) and the frame around the picture
     * at the start and end of an action (`0x004e85a8`, `0x004e8664`, `0x004e98b5`).
     *
     * Call this last: it throws if something is not found, before it has changed anything.
     */
    void fixTimeSteps() {
        const std::array signatures {
            "D9 05 ?? ?? ?? ??    DC 3D ?? ?? ?? ??    DE F9    D9 9E A4 00 00 00",         // interface animation
            "D9 05 ?? ?? ?? ??    C7 80 7C 0D 00 00 01 00 00 00",                           // model
            "D9 05 ?? ?? ?? ??    33 C0    DC 0D ?? ?? ?? ??    D9 5D 08",                  // motion in a talk scene
            "D9 05 ?? ?? ?? ??    DC 35 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    DE F9",         // blend into it
            "D9 05 ?? ?? ?? ??    8B 46 6C    83 88 B0 00 00 00 01",                        // message window
            "D9 05 ?? ?? ?? ??    8B 50 60    8B 52 64    51    8B 8E A4 00 00 00",
            "D9 05 ?? ?? ?? ??    8B 50 60    8B 52 64    51    8B 8E A8 00 00 00",
            "D9 05 ?? ?? ?? ??    51    DC 0D ?? ?? ?? ??    33 C9    33 D2",               // command list
            "D9 05 ?? ?? ?? ??    51    DC 0D ?? ?? ?? ??    B9 01 00 00 00",
            "D9 05 ?? ?? ?? ??    51    DC 0D ?? ?? ?? ??    33 C9    3B BE A4 00 00 00",
            "D9 05 ?? ?? ?? ??    51    DC 0D ?? ?? ?? ??    B9 02 00 00 00",
            "D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    51    33 C9    85 C0",               // signs in battles
            "D9 05 ?? ?? ?? ??    8B 14 85 ?? ?? ?? ??    DC 0D",
            "D9 05 ?? ?? ?? ??    89 BE 60 01 00 00    DC 0D",                              // notice
            "D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    33 C9    89 48 5C",                  // unit cursor
            "D9 05 ?? ?? ?? ??    68 ?? ?? ?? ??    DC 3D",                                 // radio
            "D9 05 ?? ?? ?? ??    BE 01 00 00 00    DC 0D",                                 // Marmot
            "D9 05 ?? ?? ?? ??    8B 43 0C    DC 35",                                       // motion after a pause
            "D9 05 ?? ?? ?? ??    8B 80 1C 02 00 00    DC 35",                              // and after its cloth's restart
            "D9 05 ?? ?? ?? ??    D8 0D ?? ?? ?? ??    8B 55 D0    89 96",                  // sky
            "D9 05 ?? ?? ?? ??    D8 0D ?? ?? ?? ??    8B 4D D0",                           // scrolling texture
            "D9 05 ?? ?? ?? ??    51    DC 3D ?? ?? ?? ??    D9 5D F0",                     // vibration
        };
        std::vector<std::pair<uintptr_t, const void*>> operands;    // and what each has to read
        for (const char* signature : signatures) {
            operands.emplace_back(find(signature) + 0x02, &fullStep);
        }
        timeStep = field<const f32*>(operands[0].first, 0);
        operands.emplace_back(find("D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    D8 86 90 00 00 00    D9 9E 90 00 00 00") + 0x02, &loadingStep);
        operands.emplace_back(find("D9 83 60 05 00 00    DC 05 ?? ?? ?? ??    D9 9B 60 05 00 00") + 0x08, &waterStep);
        operands.emplace_back(find("D9 81 AC 00 00 00    DC 25 ?? ?? ?? ??    D9 99 AC 00 00 00") + 0x08, &dashStep);
        operands.emplace_back(find("D9 46 10    DD 05 ?? ?? ?? ??    DC E9    D9 C9    D9 5E 10") + 0x05, &pathStep);
        operands.emplace_back(find("D9 83 04 01 00 00    DC 05 ?? ?? ?? ??    D9 5C 24 28") + 0x08, &pathStep);

        static SafetyHookMid animationHook;
        animationHook = safetyhook::create_mid(find("D9 81 A4 00 00 00    8B 81 9C 00 00 00    D8 89 A0 00 00 00"), [](SafetyHookContext& ctx) {
            f32 speed = field<f32>(ctx.ecx, 0xa4) * field<f32>(ctx.ecx, 0xa0);
            field<f32>(field<uintptr_t>(ctx.ecx, 0x9c), 0x60) -= speed * (1.0f - *timeStep / fullStep);
        });
        if (!animationHook) {
            throw std::runtime_error("cannot hook the interface animations");
        }

        for (const auto& [operand, value] : operands) {
            std::string bytes = Utils::bytesToString(std::span(reinterpret_cast<const u8*>(&value), sizeof(value)));
            Utils::patch(operand, bytes);
        }
    }
}

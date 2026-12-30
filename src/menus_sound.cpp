/*
 * MIT License
 *
 * Copyright (c) 2024 Dominik Protasewicz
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
 * @file menus_sound.cpp
 * @brief The mouse wheel in menus, and the volume of movies and voices.
 */

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "menus_sound.hpp"

namespace
{
    Utils::ModuleInfo module(GetModuleHandle(nullptr));

    constexpr u32 up = 1, down = 2;     ///< Directions in the button fields of a pad.

    template <typename T>
    T& field(uintptr_t object, uintptr_t offset) {
        return *reinterpret_cast<T*>(object + offset);
    }

    /// The absolute address in an instruction, `offset` behind the start of a signature. Null if it is not found.
    template <typename T>
    T* findOperand(std::string signature, uintptr_t offset) {
        uintptr_t address = Utils::patternScan(module.address, signature);
        return address != 0 ? field<T*>(address, offset) : nullptr;
    }
}

/**
 * @brief Moves through menus with the mouse wheel, one row for each notch.
 *
 * @details
 * How was this found?
 * `FUN_007f8360` updates a pad and puts what was just pressed, or repeated because it is held, into `+0x60`. The menus read
 * their directions there (`FUN_0058b080`). `FUN_0058c890` sends message 0x101 with the pad to the one menu that has the
 * focus (virtual function `+0x5c`, called at `0x0058c92b`). The input server (pad `+0x14`) has the movement of the wheel
 * since the last update at `+0x2510`, positive for up and 120 for a notch.
 *
 * Why it works:
 * The wheel is a pressed direction of the pad, but only during that call. What reads the pad by itself, such as the zoom
 * of the scope or the command map, never sees it. A menu takes one row in a step, so the rest of a fast turn waits for the
 * next steps. Pressing a button drops it.
 *
 * The list of saves is no such menu. `FUN_00401df0` draws and handles it in every frame. At `0x0040204c` EBX is the
 * list and `[ebp+0x1c]` what is held: 1 for up, 2 for down. It takes that only while it shows the list (`+0x1a0` is 1),
 * completely faded in (`+0x1b8` is 1) and not moving (`+0x1c8` is 0). Notches that come in between wait for that. The
 * wheel is set to 0 once it is counted, because there can be several frames for one update of the input.
 *
 * @return void
 */
void addMenuWheel() {
    static uintptr_t pad = 0;   ///< Not null during the call.
    static u32 directions;      ///< What the pad has without the wheel.
    static uintptr_t server = 0;
    // `call edx; pop edi; mov esp, ebp; pop ebp; ret 4`. The branches around the call end behind it as well.
    Utils::SignatureHook after {
        .tag = __func__,
        .signature = "C7 45 F8 01 01 00 00    FF D2    5F    8B E5",
        .offset = 0x09
    };
    Utils::SignatureHook before {
        .tag = __func__,
        .signature = "8B 11    8B 52 5C    89 45 FC    8D 45 F8    50    C7 45 F8 01",
        .offset = 0
    };
    Utils::SignatureHook saves {
        .tag = __func__,
        .signature = "8B 45 1C    32 C9    39 83 AC 01 00 00",
        .offset = 0
    };
    bool hooked = Utils::injectHook(true, module, after,
        [](SafetyHookContext&) {
            if (pad != 0) {
                field<u32>(pad, 0x60) = directions;
                pad = 0;
            }
        }
    );
    Utils::injectHook(hooked, module, before,
        [](SafetyHookContext& ctx) {
            static i32 turned = 0;  ///< A wheel without notches reports smaller movements.
            server = field<uintptr_t>(ctx.eax, 0x14);
            if (field<u32>(ctx.eax, 0x60) != 0) {
                turned = 0;
            }
            // More than five rows would go on for too long after a wheel that spins freely.
            turned = std::clamp(turned + field<i32>(server, 0x2510), -5 * WHEEL_DELTA, 5 * WHEEL_DELTA);
            if (std::abs(turned) < WHEEL_DELTA) {
                return;
            }
            pad = ctx.eax;
            directions = field<u32>(pad, 0x60);
            field<u32>(pad, 0x60) |= turned > 0 ? up : down;
            turned -= turned > 0 ? WHEEL_DELTA : -WHEEL_DELTA;
        }
    );
    Utils::injectHook(hooked, module, saves,
        [](SafetyHookContext& ctx) {
            static i32 turned = 0;
            const uintptr_t list = ctx.ebx;
            u32& held = field<u32>(ctx.ebp, 0x1c);
            if (server == 0 || field<i32>(list, 0x1a0) != 1 || held != 0) {
                turned = 0;
                return;
            }
            turned += std::exchange(field<i32>(server, 0x2510), 0);
            if (std::abs(turned) >= WHEEL_DELTA && field<f32>(list, 0x1b8) == 1.0f && field<f32>(list, 0x1c8) == 0.0f) {
                held = turned > 0 ? up : down;
                turned -= turned > 0 ? WHEEL_DELTA : -WHEEL_DELTA;
            }
        }
    );
}

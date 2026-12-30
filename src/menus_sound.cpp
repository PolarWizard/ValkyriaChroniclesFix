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
 * @brief The mouse wheel, the stick and held buttons in menus, and the volume of movies and voices.
 */

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "fixed_step.hpp"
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
 * completely faded in (`+0x1b8` is 1) and not moving (`+0x1c8` and its goal `+0x1cc` are 0). Notches that come in between
 * wait for that. Above 1000 FPS, a move can still be at 0 in the frame after its start. There can be several frames for one
 * update of the input and, below 30 FPS, two updates for one frame, so the list has a count of its own, `frameWheel`.
 *
 * The same hook stops a fault of the game: the list repeats what is held every 0.1 s after 0.4 s, also A and B (3 and 4). A
 * button held a little too long answered the question whether to overwrite a save, or loaded one. `+0x1b4` is the time since
 * the last repeat in ms. At 0 it never gets that far. A new press does not depend on it.
 *
 * @return void
 */
void addMenuWheel() {
    static uintptr_t pad = 0;   ///< Not null during the call.
    static u32 directions;      ///< What the pad has without the wheel.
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
            const uintptr_t server = field<uintptr_t>(ctx.eax, 0x14);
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
            constexpr u32 accept = 3, back = 4;
            static i32 turned = 0;
            const uintptr_t list = ctx.ebx;
            u32& held = field<u32>(ctx.ebp, 0x1c);
            if (held == accept || held == back) {
                field<i32>(list, 0x1b4) = 0;
            }
            if (field<i32>(list, 0x1a0) != 1 || held != 0) {
                turned = 0;
                return;
            }
            turned = std::clamp(turned + std::exchange(FixedStep::frameWheel, 0), -5 * WHEEL_DELTA, 5 * WHEEL_DELTA);
            const bool moving = field<f32>(list, 0x1c8) != 0.0f || field<f32>(list, 0x1cc) != 0.0f;
            if (std::abs(turned) >= WHEEL_DELTA && field<f32>(list, 0x1b8) == 1.0f && !moving) {
                held = turned > 0 ? up : down;
                turned -= turned > 0 ? WHEEL_DELTA : -WHEEL_DELTA;
            }
        }
    );
}

/**
 * @brief Takes only the stronger direction of the left stick in menus.
 *
 * @details
 * A stick pushed right and a little down counted as both. A menu then moved a row down instead of changing the choice.
 *
 * How was this found?
 * Menus get their direction from `FUN_0058b080`. At `0x0058b096` ESI is the pad and EDX what was just pressed or repeated on
 * the sticks: 1 for up, 2 for down, 4 for left and 8 for right of the left one. It is at pad `+0xb4` (side) and `+0x8c`
 * (height). The d-pad and the arrow keys are in ECX.
 *
 * Why it works:
 * The directions of the weaker axis are left out in every update, because the second one can come a few updates after the
 * first. The game reports a direction only once, when it leaves the dead zone. If the stick rolls on from right to down, down
 * therefore waits until it is the stronger one. The limit of a half keeps out what a stick does on its way back. `+0x4c` is
 * what is held. The keys that move the stick are equally strong on both axes and stay as they are.
 *
 * @return void
 */
void fixMenuStick() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "0B 56 54    0B 4E 50    57    8B FA    8B F1    33 C0",
        .offset = 0x06
    };
    Utils::injectHook(true, module, hook,
        [](SafetyHookContext& ctx) {
            static u32 waiting = 0;
            const f32 side = std::abs(field<f32>(ctx.esi, 0xb4));
            const f32 height = std::abs(field<f32>(ctx.esi, 0x8c));
            const u32 weaker = side > height ? 0x3 : height > side ? 0xc : 0;
            waiting = (waiting | (ctx.edx & weaker)) & field<u32>(ctx.esi, 0x4c);
            if ((std::max)(side, height) > 0.5f) {
                ctx.edx |= waiting & ~weaker;
                waiting &= weaker;
            }
            ctx.edx &= ~weaker;
        }
    );
}

/**
 * @brief Plays movies as loud as the higher of the two volume settings, for music and for effects.
 *
 * @details
 * Movies always played at full volume. The help text of both settings says so and stays: it comes from the game's files.
 *
 * How was this found?
 * `FUN_005ebb20` updates the movie player. At `0x005ebbc7` ESI is the player and `+0x30` its handle of the movie library. A
 * movie has up to three sound tracks of two channels each. Their handle is at `+0x58c` of the movie, attached by
 * `FUN_00726af0`, and `FUN_00726a00` sets the volume of all three, which it keeps from `+0x1f4` on. A movie without tracks
 * plays through the handle that `FUN_00729930` returns. `FUN_007935a0` sets the volume of one of those, as the game does for
 * music and voices, and keeps it at `+0x40`. Volumes are in 1/10 dB, and the game uses -960 as silence.
 * `0x00580588` loads the two settings, 0 to 100.
 *
 * Why it works:
 * The volume is compared in every update, so it is right as soon as the movie has a sound. With one setting at 100 it is
 * 0 dB, as before. With only the music off, the voices in a movie can still be heard.
 *
 * @return void
 */
void fixMovieVolume() {
    using SetVolumeFn = void(__cdecl*)(uintptr_t sound, i32 volume);
    static i32* music = nullptr;
    static i32* effects = nullptr;
    static uintptr_t (__cdecl* soundOf)(uintptr_t movie) = nullptr;
    static SetVolumeFn setVolume = nullptr;
    static SetVolumeFn setTrackVolumes = nullptr;
    auto scan = [](std::string signature) { return Utils::patternScan(module.address, signature); };
    std::string settings = "DB 05 ?? ?? ?? ??    DD 05 ?? ?? ?? ??    89 4D DC    89 75 F0    DC F9    8B CE    33 D2    D9 C9    "
                           "D9 9B 78 ED 01 00    DA 3D";
    music = findOperand<i32>(settings, 0x02);
    effects = findOperand<i32>(settings, 0x22);
    soundOf = reinterpret_cast<decltype(soundOf)>(scan(
        "8B 4C 24 04    51    E8 ?? ?? ?? ??    83 C4 04    83 F8 01    74 10    68 ?? ?? ?? ??    E8 ?? ?? ?? ??    83 C4 04    "
        "33 C0    C3    89 4C 24 04    E9"));
    setVolume = reinterpret_cast<SetVolumeFn>(scan(
        "56    E8 ?? ?? ?? ??    8B 44 24 0C    8B 74 24 08    50    E8 ?? ?? ?? ??    83 C4 04    5E    E9"));
    setTrackVolumes = reinterpret_cast<SetVolumeFn>(scan(
        "53    8B 5C 24 08    56    57    8B 7C 24 14    33 F6    8D 49 00    57    56    53    E8"));
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "83 C4 04    89 86 A8 00 00 00    83 F8 02    7C 07    81 4E 08 00 00 00 20",
        .offset = 0
    };
    bool found = music != nullptr && soundOf != nullptr && setVolume != nullptr && setTrackVolumes != nullptr;
    Utils::injectHook(found, module, hook,
        [](SafetyHookContext& ctx) {
            const uintptr_t movie = field<uintptr_t>(ctx.esi, 0x30);
            if (movie == 0) {
                return;
            }
            const i32 percent = (std::max)(*music, *effects);
            const i32 volume = percent > 0 ? (std::max)(std::lround(200.0 * std::log10(percent / 100.0)), -960L) : -960;
            if (uintptr_t tracks = field<uintptr_t>(movie, 0x58c); tracks != 0 && field<i32>(tracks, 0x1f4) != volume) {
                setTrackVolumes(tracks, volume);
            }
            if (uintptr_t sound = soundOf(movie); sound != 0 && field<i16>(sound, 0x40) != volume) {
                setVolume(sound, volume);
            }
        }
    );
}

/**
 * @brief Makes the voices in talks and battles quieter than the rest (`voiceVolume`).
 *
 * @details
 * How was this found?
 * The table at `0x01a80e2c` has the four sound streams: 0 and 1 are music, 2 and 3 voices. No setting of the game affects
 * voices. `FUN_007fc150` sets the volume of the stream at ECX. It takes a gain `g` from 0 to 1 and makes it
 * `-96 * (1 - g)^2` dB, but 0 is silence. `FUN_007fc570` turns the volume of the stream at ESI back into a gain, which is at
 * `[esp]` at its end, `0x007fc5d5`. The game fades from that value.
 *
 * Why it works:
 * A voice gets the same number of dB quieter each time its gain is set, and the gain is what the game has set when it is
 * read. A voice at 0 percent still plays, so the game can wait for its end. There is no more than 100 percent, because the
 * game plays most voices less than 3 dB below the loudest volume.
 *
 * @return void
 */
void setVoiceVolume(i32 percent) {
    static uintptr_t* streams = nullptr;
    static f32 quieter = 0.0f;  ///< In 96 dB.
    if (percent >= 100) {
        return;
    }
    quieter = percent > 0 ? static_cast<f32>(std::log10(100.0 / percent) * 20.0 / 96.0) : 1.0f;
    streams = findOperand<uintptr_t>("8B 04 BD ?? ?? ?? ??    85 C0    74 17    83 60 08 F7", 0x03);
    constexpr auto changeGain = [](uintptr_t stream, f32& gain, f32 change) {
        if ((stream == streams[2] || stream == streams[3]) && gain > 0.0f) {
            const f32 below = 1.0f - (std::min)(gain, 1.0f);
            gain = 1.0f - std::sqrt(std::clamp(below * below + change, 0.0f, 1.0f));
        }
    };
    Utils::SignatureHook read {
        .tag = __func__,
        .signature = "83 C4 04    D9 1C 24    D9 04 24    59    C3",
        .offset = 0x06
    };
    Utils::SignatureHook write {
        .tag = __func__,
        .signature = "83 EC 08    56    8B 71 18    85 F6    0F 84 8E 00 00 00",
        .offset = 0
    };
    bool hooked = Utils::injectHook(streams != nullptr, module, read,
        [](SafetyHookContext& ctx) {
            changeGain(ctx.esi, field<f32>(ctx.esp, 0x00), -quieter);
        }
    );
    Utils::injectHook(hooked, module, write,
        [](SafetyHookContext& ctx) {
            changeGain(ctx.ecx, field<f32>(ctx.esp, 0x04), quieter);
        }
    );
}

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
 * @file interp_look.cpp
 * @brief Lets the camera follow the player's input in the step that reads it.
 */

#include <array>

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        uintptr_t* battle = nullptr;        ///< `0x01b834d4`: SlgSystem, its SlgCameraSystem is at `+0x138`.
        uintptr_t* attackCamera = nullptr;  ///< `0x01989eb8`: the camera of an attack, moves the SlgCameraSystem.
        uintptr_t* mapCursor = nullptr;     ///< `0x01b83510`: SlgCommandCursor, the cursor of the command map.
        uintptr_t* backTask = nullptr;      ///< `0x019943dc`: the thread that updates effects next to each round of tasks.
        uintptr_t updateAttackCamera = 0;   ///< `FUN_0043cf10`, object in EAX.
        uintptr_t updateCamera = 0;         ///< `FUN_0044cab0`, object in EDI.
        uintptr_t updateUnits = 0;          ///< `0x00483f76`: behind the update of the cameras.
        uintptr_t cursorTest = 0;           ///< `0x0044d580`: does the camera follow the cursor?

        bool due = false;           ///< The cameras still have to be updated in this step.
        bool aiming = false;        ///< The aim was updated in the last step.
        bool cursorHeld = false;    ///< The cursor's flag 4 when the step started.

        using Pose = std::array<u8, 0x54>;  ///< Eye, target, up and roll of the camera at SlgCameraSystem `+0x90`.
        Pose startPose{};           ///< The pose when the step started.
        Pose ownPose{};             ///< The pose that the last update of the cameras left.

        Pose currentPose() {
            uintptr_t system = *battle != 0 ? field<uintptr_t>(*battle, 0x138) : 0;
            uintptr_t camera = system != 0 ? field<uintptr_t>(system, 0x90) : 0;
            return camera != 0 ? field<Pose>(camera, 0x50) : Pose{};
        }

        /// The game's semaphore, by its virtual functions.
        struct Semaphore {
            virtual void destroy() = 0;
            virtual void acquire(i32 timeout) = 0;
            virtual void release() = 0;
        };

        /// Waits until the effect thread is done with this round, as the game does at the end of a round.
        void waitForEffects() {
            if (*backTask != 0) {
                Semaphore* idle = field<Semaphore*>(*backTask, 0x14);
                idle->acquire(-1);
                idle->release();
            }
        }

        /// Updates the cameras, as the game does at the start of a step.
        void follow() {
            if (!due) {
                return;
            }
            due = false;
            if (currentPose() != startPose) {
                return;     // a scripted scene has moved the camera in this step
            }
            uintptr_t attack = *attackCamera;
            uintptr_t camera = *battle != 0 ? field<uintptr_t>(*battle, 0x138) : 0;
            __asm {
                mov eax, attack
                test eax, eax
                jz noAttack
                call updateAttackCamera
            noAttack:
                mov edi, camera
                test edi, edi
                jz noCamera
                call updateCamera
            noCamera:
            }
            ownPose = currentPose();
        }

        /**
         * @brief Updates the cameras of a battle after the input of a step instead of before it.
         *
         * @details
         * A step first moves the cameras, then reads the look and aim input into the camera's angles. The picture of a
         * step so shows the angles of the step before: 1/30 s of input delay.
         *
         * How was this found?
         * By logging the order of a step. `FUN_00584bf0` calls `FUN_00483f50`, which updates the cameras and then the
         * units. After it the first round of tasks (`FUN_00817e20`) runs, where `FUN_0044d2a0` turns the camera and
         * `FUN_00512ce0` moves the map cursor. The aim turns in the second round (`FUN_00817dc0`), in `FUN_00503c70`.
         *
         * Why it works:
         * The cameras are updated at most once per step, from the same values, only sooner after these have changed: at the end of
         * the first round, or right after the aim. So whatever reads a camera before that point still finds the one it
         * found there without this change: shots do not change. What comes later, as the markers and the direction a
         * soldier runs in, fits the picture of the same step. When an aim has just ended, the update runs in `capture`.
         *
         * The cameras are updated at the start of the step, as in the original, if something else moved the camera since
         * the last update (the opening of a story battle), or if the camera of an attack was just set up (state 2000 at
         * `+0xd8`). Without the second rule a hit would no longer cut to the target. If something else moves the camera
         * before the late update, the update of that step is left out, and the next step starts with one.
         *
         * The effect thread reads the camera during the second round and makes its view matrix if it has changed, so the
         * update after the aim waits for it.
         *
         * The camera follows the map cursor only while flag 4 of the cursor (`+0xe0`) is clear. The cursor sets it in the
         * first round and clears it at the end of a step, so the value from the start of the step is used.
         */
        void updateCamerasLate() {
            uintptr_t start = find("55    8B EC    A1 ?? ?? ?? ??    53    56    57    85 C0    74 05    E8 ?? ?? ?? ??    8B 45 08    8B B8 38 01 00 00");
            uintptr_t tasksEnd = find("FF D2    85 DB    74 07    8B F3    E8") + 0x06;
            uintptr_t aimEnd = find("8B CB    FF D0    8B C8    8D 87 80 00 00 00    E8 ?? ?? ?? ??    5F    5E    5B    8B E5    5D    C2 04 00") + 0x11;
            uintptr_t cursor = find("8B 0D ?? ?? ?? ??    83 FA 02    75 19    8B 15");
            battle = field<uintptr_t*>(find("A1 ?? ?? ?? ??    85 C0    74 06    50    E8 ?? ?? ?? ??    8B 86 C0 00 00 00"), 0x01);
            attackCamera = field<uintptr_t*>(start, 0x04);
            mapCursor = field<uintptr_t*>(cursor, 0x02);
            backTask = field<uintptr_t*>(tasksEnd, 0x09);
            updateAttackCamera = Utils::resolveRelative(start + 0x0f, 1, 5);
            updateCamera = Utils::resolveRelative(start + 0x21, 1, 5);
            updateUnits = start + 0x26;
            cursorTest = cursor + 0x46;

            hook(start + 0x0b, [](SafetyHookContext& ctx) {
                due = true;
                cursorHeld = *mapCursor != 0 && (field<u32>(*mapCursor, 0xe0) & 4) != 0;
                startPose = currentPose();
                if (startPose != ownPose || (*attackCamera != 0 && field<i32>(*attackCamera, 0xd8) == 2000)) {
                    follow();
                }
                ctx.eip = updateUnits;
            });
            hook(tasksEnd, [](SafetyHookContext&) {
                if (!aiming) {
                    follow();
                }
                aiming = false;
            });
            hook(aimEnd, [](SafetyHookContext&) {
                aiming = true;
                waitForEffects();
                follow();
            });
            hook(cursorTest, [](SafetyHookContext& ctx) {
                ctx.eip = cursorTest + (cursorHeld ? 0x09 : 0x5a);
            });
        }
    }

    const Channel lookChannel {
        .install = updateCamerasLate,
        .capture = follow,
        .open = [](f32, bool) {},
        .close = [] {},
        .forget = [] {},
    };
}

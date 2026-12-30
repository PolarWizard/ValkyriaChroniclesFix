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
 * @brief Keeps the speed of turning and aiming, and short presses, when the logic runs at another rate than 60 steps per
 * second. Corrects what the game reads from its input devices.
 */

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <xinput.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>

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

        /**
         * @brief Turns the gun of the player's tank as fast as at 60 FPS, like the aim it follows.
         *
         * @details
         * The gun adds a fixed angle per update, 2.5 degrees for the Edelweiss. A shot waits until it has arrived.
         *
         * How was this found?
         * `FUN_00612270` starts a turn of one part of a gun, and `FUN_006120b0` adds the speed (`+0x50`) in each update
         * until the goal (`+0x54`) is reached. The third argument is the speed. If it is 0, the part's own speed
         * (`+0x64`) counts, which comes from the weapon. Only the player's aim, the return of a gun after an attack or an
         * interception, the recoil and two guns that are part of a map pass 0. Interceptions and the enemy's attacks
         * pass a speed for the turn to their target.
         *
         * Why it works:
         * The hook sits behind the choice of the speed, which is in EAX. The recoil (`+0x48` is 2) and the enemy phase
         * keep their speed. The game stops the part at the goal whatever the speed is. It also shoots after 120 updates
         * of waiting (`0x0050aa42`). Half a turn takes 36 of them with the Edelweiss, so that limit stays.
         */
        void hookGunTurn() {
            hook(find("8B 45 10    89 73 54    85 C0    75 03    8B 43 64    8B 7D 0C    83 FF FF") + 0x0d, [](SafetyHookContext& ctx) {
                if (field<i32>(ctx.ebp, 0x10) == 0 && field<i32>(ctx.ebx, 0x48) != 2 && !isEnemyPhase()) {
                    ctx.eax = static_cast<uintptr_t>(static_cast<i32>(ctx.eax) * stepTime);
                }
            });
        }

        /// The buttons of one device, one bit each.
        template <size_t size>
        struct Buttons {
            std::array<u8, size> last{};        ///< Down in the last step.
            std::array<u8, size> released{};    ///< Up at the end of the last step, for the game or in fact, or since then.
            std::array<u8, size> pressed{};     ///< Went down after that.
            std::array<u8, size> ignored{};     ///< Counts as up until it is up.

            Buttons() {
                released.fill(0xff);
            }

            void add(const u8* state) {
                for (size_t i = 0; i < size; i++) {
                    ignored[i] &= state[i];
                    const u8 down = state[i] & ~ignored[i];
                    pressed[i] |= down & released[i];
                    released[i] |= ~down;
                }
            }

            /// Everything that is not down in the game now has to be let go before it counts.
            void ignoreNew() {
                for (size_t i = 0; i < size; i++) {
                    ignored[i] = ~last[i];
                    pressed[i] = 0;
                }
            }

            /// Makes every press and every release last a step. A press right after a release waits for the next one.
            void step(u8* state) {
                add(state);
                for (size_t i = 0; i < size; i++) {
                    const u8 up = ~state[i] | ignored[i];
                    state[i] = (last[i] & ~released[i]) | (pressed[i] & ~last[i]);
                    pressed[i] &= last[i];
                    last[i] = state[i];
                    released[i] = ~state[i] | up;
                }
            }
        };

        /// What the input devices did since the last step.
        struct Devices {
            uintptr_t server = 0;   ///< `[0x01a773e4]`: keyboard at `+0x2504`, mouse at `+0x251c`.
            DWORD (WINAPI** getPadState)(DWORD, XINPUT_STATE*) = nullptr;   ///< Import slot of XInputGetState.
            std::array<bool, 4> connected{};
            std::array<Buttons<4>, 4> pads;
            Buttons<256> keyboard;
            Buttons<8> mouse;
            std::array<Buttons<132>, 20> controllers;   ///< Read through DirectInput, see [`controllerButtons`].
            std::array<bool, 20> reported{};    ///< Those controllers have sent a report since they were acquired.
            std::array<u8, 4> dpads{};      ///< Those of the controller that the game looks at now.
            LONG x = 0, y = 0, wheel = 0;   ///< Reading the mouse sets its counts back to 0.
            i32 wheelReads = 0;     ///< Reads in which the wheel had moved.
            const std::array<u32, 4>* keyboardId = nullptr;
            std::array<u32, 4>* lastUsed = nullptr;     ///< Id of the device whose buttons the game shows.
            const u8* windowActive = nullptr;   ///< `0x0097d148`.
        } devices;

        /// Ignores what was pressed while another window had the focus, such as the click that gave it back.
        void ignoreOtherWindows() {
            static bool wasActive = true;
            const bool isActive = *devices.windowActive != 0;
            if (isActive && !wasActive) {
                // The game loses these two with the focus and has seen all their buttons up since.
                devices.mouse = {};
                devices.controllers.fill({});
                devices.keyboard.ignoreNew();
                devices.mouse.ignoreNew();
                std::ranges::for_each(devices.pads, &Buttons<4>::ignoreNew);
                std::ranges::for_each(devices.controllers, &Buttons<132>::ignoreNew);
            }
            wasActive = isActive;
        }

        /// Tab, Enter, Escape and Space pressed together with Alt are for Windows. In the game they are X, Start, B and A.
        void ignoreWindowsKeys(const u8* keys) {
            if (((keys[DIK_LMENU] | keys[DIK_RMENU]) & 0x80) != 0) {
                for (u8 key : { DIK_TAB, DIK_RETURN, DIK_ESCAPE, DIK_SPACE }) {
                    devices.keyboard.ignored[key] = 0xff;
                }
            }
        }

        /// Shows the keys instead of a controller's buttons when the mouse is used.
        void mouseUsed(const DIMOUSESTATE2& state) {
            // The ids of the two sets of keys end with 0. No controller's id does.
            if (devices.lastUsed->back() == 0) {
                return;
            }
            const bool clicked = std::ranges::any_of(state.rgbButtons, [](BYTE button) { return button != 0; });
            // A controller that rumbles on the desk moves the mouse a little, so it only counts while nothing else is used.
            const bool moved = std::abs(state.lX) + std::abs(state.lY) > 2 || state.lZ != 0;
            const bool othersIdle = field<u64>(devices.server, 0x2568) == 0 && field<u64>(devices.server, 0x2570) == 0;
            if (clicked || (moved && othersIdle)) {
                *devices.lastUsed = *devices.keyboardId;
            }
        }

        f32 wheelZoom = 1.0f;   ///< How much of a step the zoom button is held, if only the wheel holds it.

        /// The buttons and triggers of a pad as 4 bytes. A trigger is down above 190, as in the game (`0x008236ab`).
        u8* padButtons(XINPUT_STATE& state) {
            for (BYTE* trigger : { &state.Gamepad.bLeftTrigger, &state.Gamepad.bRightTrigger }) {
                *trigger = *trigger > 190 ? 255 : 0;
            }
            return reinterpret_cast<u8*>(&state.Gamepad);
        }

        constexpr uintptr_t controllerList = 0x259c;    ///< In the server: a device at `+0`, its DIJOYSTATE2 at `+0x24`.
        constexpr uintptr_t controllerSize = 0x13c;

        /// The buttons of a DirectInput controller and behind them its d-pads: one bit each for up, right, down and left.
        std::array<u8, 132> controllerButtons(const DIJOYSTATE2& state) {
            std::array<u8, 132> buttons{};
            std::ranges::copy(state.rgbButtons, buttons.begin());
            for (size_t i = 0; i < 4; i++) {
                if (state.rgdwPOV[i] < 36000) {
                    const DWORD eighth = (state.rgdwPOV[i] + 2250) / 4500 % 8;
                    buttons[128 + i] = 1 << (eighth / 2) | 1 << ((eighth + 1) / 2 % 4);
                }
            }
            return buttons;
        }

        /// Whether controller `i` has sent a report. Until then its state is empty: axes at 0, nothing pressed.
        bool hasReported(size_t i, const DIJOYSTATE2& state) {
            constexpr DIJOYSTATE2 empty{ .rgdwPOV = { 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff } };
            return devices.reported[i] = devices.reported[i] || std::memcmp(&state, &empty, sizeof(state)) != 0;
        }

        /// The axes of a DirectInput device and where they rest.
        struct Axes {
            GUID id;
            i32 settling = stepsPerSecond / 2;  ///< Reads that may come before the device's first report.
            std::array<LONG, 6> rest{};
            std::array<bool, 6> moved{};
        };

        /**
         * @brief Leaves an axis in the centre until it moves.
         *
         * @details
         * Pedals, throttles and the like can rest at the end of an axis. The game took that for a stick that is held all the
         * time. An axis that has moved once stays as it is, so a stick works from its first movement on.
         *
         * Known limit: a pedal that was used once is passed on from then on, also where it rests.
         */
        void centreRestingAxes(uintptr_t controller, DIJOYSTATE2& state, bool reported) {
            static std::vector<Axes> known;
            const GUID& id = field<GUID>(controller, 0x14);
            auto axes = std::ranges::find(known, id, &Axes::id);
            if (axes == known.end()) {
                axes = known.insert(axes, Axes{ .id = id });
            }
            const bool settled = axes->settling == 0;
            axes->settling -= !settled;
            std::span values(&state.lX, axes->rest.size());
            for (size_t i = 0; i < values.size(); i++) {
                if (!settled) {
                    axes->rest[i] = values[i];
                }
                else if (reported && std::abs(values[i] - axes->rest[i]) > 0xccc) {     // the game's dead zone
                    axes->moved[i] = true;
                }
                if (!axes->moved[i]) {
                    values[i] = 0;
                }
            }
        }
    }

    void sampleInput() {
        if (devices.server == 0) {
            return;
        }
        for (DWORD i = 0; i < devices.pads.size(); i++) {
            // Asking for a pad that is not there can take long.
            if (XINPUT_STATE state; devices.connected[i] && (*devices.getPadState)(i, &state) == ERROR_SUCCESS) {
                devices.pads[i].add(padButtons(state));
            }
        }
        const u32 controllers = (std::min)(field<u32>(devices.server, 0x2598), static_cast<u32>(devices.controllers.size()));
        for (u32 i = 0; i < controllers; i++) {
            auto* controller = field<IDirectInputDevice8A*>(devices.server, controllerList + i * controllerSize);
            if (DIJOYSTATE2 state; controller != nullptr && SUCCEEDED(controller->Poll()) &&
                SUCCEEDED(controller->GetDeviceState(sizeof(state), &state)) && hasReported(i, state)) {
                devices.controllers[i].add(controllerButtons(state).data());
            }
        }
        auto* keyboard = field<IDirectInputDevice8A*>(devices.server, 0x2504);
        if (u8 keys[256]; keyboard != nullptr && SUCCEEDED(keyboard->GetDeviceState(sizeof(keys), keys))) {
            ignoreWindowsKeys(keys);
            devices.keyboard.add(keys);
        }
        auto* mouse = field<IDirectInputDevice8A*>(devices.server, 0x251c);
        if (DIMOUSESTATE2 state; mouse != nullptr && SUCCEEDED(mouse->GetDeviceState(sizeof(state), &state))) {
            devices.mouse.add(state.rgbButtons);
            devices.x += state.lX;
            devices.y += state.lY;
            devices.wheel += state.lZ;
            devices.wheelReads += state.lZ != 0;
        }
    }

    bool isFunctionKeyDown(i32 number) {
        constexpr std::array<u8, 12> codes { DIK_F1, DIK_F2, DIK_F3, DIK_F4, DIK_F5, DIK_F6, DIK_F7, DIK_F8, DIK_F9, DIK_F10, DIK_F11, DIK_F12 };
        auto* keyboard = devices.server != 0 ? field<IDirectInputDevice8A*>(devices.server, 0x2504) : nullptr;
        u8 keys[256];
        return keyboard != nullptr && SUCCEEDED(keyboard->GetDeviceState(sizeof(keys), keys)) && (keys[codes[number - 1]] & 0x80) != 0;
    }

    /**
     * @brief Makes turning, aiming, the scope's zoom and the map cursor as fast as they are at 60 FPS, and keeps presses
     * that are shorter than a step.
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
     * computer is up to 17% too slow or 8% too fast, depending on its speed.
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
     * `FUN_00823390` reads every device once per step, and only what is down at that moment counts. At 30 steps, half of
     * the presses that last 1/60 s were lost. The hooks are behind the calls that read an Xbox pad (`0x008234eb`, number in
     * EDI), any other controller (`0x00823894`, its entry in the list of the server is 0x28 before EBP), the keyboard
     * (`0x00823c63`) and the mouse (`0x00823ffe`), the last two with the state at EBX. The wheel holds
     * the zoom button for one step (`0x00824038`). The right stick, which keys can move too, does the same and is at
     * server `+0x2574`. `FUN_00503690` has stored the new zoom at `[esi+0xe8]` at `0x0050375f`, the old one is at
     * `[ebp-0x0c]`.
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
     *
     * [`sampleInput`] reads the devices between the steps. A button that went down and up again since the last step is
     * down for one step, so the game sees one press. One that was down in the last step is not held any longer. If it was
     * released and pressed again since then, it is up for one step and down in the next: the game sees two presses. For any
     * movement of the wheel, however small, the game zooms as far as in one update. So the zoom is that of 1/60 s for each
     * read in which the wheel had moved, up to the length of the step.
     *
     * The game shows the buttons of the device used last, whose id is at `[0x01b84720]`. Keys and controllers set it
     * (`0x00823ef2` for the keys), but the mouse does not, so the buttons of a controller stayed. [`mouseUsed`] sets it too.
     *
     * When a stick or the keys go straight to the opposite direction, `FUN_00570ac0` keeps the old direction for two
     * updates, so that a stick that swings back does not turn the soldier. At `0x00570c66` ECX is the sample before the last
     * one, which it compares with, and EDI the last one. There are no others. With the last one it is one step, which is as
     * long as two updates at 60 FPS.
     *
     * The window procedure keeps whether the window has the focus at `0x0097d148`. The game still makes three steps after it
     * has lost it, so [`ignoreOtherWindows`] sees every change.
     *
     * The game compares the angle of a d-pad with the direction of a button (`0x00823b69`, the d-pad's number in ECX), so a
     * diagonal was no direction at all. The hook answers with that direction if it is one of the two that are pressed.
     *
     * When a device comes or goes, `FUN_00823390` opens all of them again (`0x0082348f`) and then left without reading any,
     * so everything held was up for a step and pressed again after it. The hook on that jump (`0x0082349b`) goes on with
     * the normal reading instead. The keyboard and the mouse are ready by then. The controllers have to be acquired first, and
     * their state is empty until the first report, which most send every few ms. One that only reports changes still counts
     * as let go until it does.
     */
    const Channel inputChannel {
        .install = [] {
            hookAimWaits();
            hookGunTurn();
            hook(find("8B 40 0C    D9 40 30    8B 0D ?? ?? ?? ??    DC C8    89 81") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.eax, { 0x38, 0x3c, 0x40, 0x48, 0x4c, 0x50, 0x54 });
            });
            hook(find("8B 78 0C    81 C6 50 13 00 00") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.edi, { 0x04 });
            });
            hook(find("8B 48 0C    8B 15 ?? ?? ?? ??    89 8A B0 13 00 00") + 0x03, [](SafetyHookContext& ctx) {
                perStep(ctx.ecx, { 0x0c });
            });
            static uintptr_t readDevices;
            readDevices = find("C6 05 ?? ?? ?? ?? 00    E9 ?? ?? ?? ??    8B 0D") + 0x0c;
            hook(readDevices - 0x05, [](SafetyHookContext& ctx) {
                for (u32 i = 0; i < field<u32>(ctx.esi, 0x2598); i++) {
                    if (auto* controller = field<IDirectInputDevice8A*>(ctx.esi, controllerList + i * controllerSize)) {
                        controller->Acquire();
                    }
                }
                devices.reported = {};
                if (field<u32>(ctx.esi, 0x2598) != 0) {
                    Sleep(10);
                }
                ctx.eip = readDevices;
            });
            uintptr_t pad = find("50    89 48 08    57    89 48 0C    FF 15 ?? ?? ?? ??    85 C0    0F 85");
            devices.getPadState = *reinterpret_cast<decltype(devices.getPadState)*>(pad + 0x0a);
            hook(pad + 0x0e, [](SafetyHookContext& ctx) {
                devices.connected[ctx.edi] = ctx.eax == ERROR_SUCCESS;
                if (ctx.eax == ERROR_SUCCESS) {
                    devices.pads[ctx.edi].step(padButtons(field<XINPUT_STATE>(ctx.esi, 0x2528 + ctx.edi * 0x10)));
                }
            });
            // fixDeviceChangeFreeze has already changed the jump, 0F 88, to 0F 84.
            hook(find("E8 ?? ?? ?? ??    85 C0    0F ?? ?? ?? ?? ??    BB FE FF FF FF") + 0x05, [](SafetyHookContext& ctx) {
                const uintptr_t controller = ctx.ebp - 0x28;
                const size_t i = (controller - ctx.esi - controllerList) / controllerSize;
                devices.dpads = {};
                if (i >= devices.controllers.size()) {
                    return;
                }
                if (ctx.eax == 0) {
                    devices.reported[i] = false;    // it was only acquired
                    return;
                }
                auto& state = field<DIJOYSTATE2>(controller, 0x24);
                centreRestingAxes(controller, state, hasReported(i, state));
                auto buttons = controllerButtons(state);
                devices.controllers[i].step(buttons.data());
                std::copy_n(buttons.begin(), 128, state.rgbButtons);
                std::copy_n(buttons.begin() + 128, 4, devices.dpads.begin());
            });
            hook(find("8B 54 8D 1C    3B 50 08    75 ??    8B 07") + 0x04, [](SafetyHookContext& ctx) {
                const DWORD wanted = field<DWORD>(ctx.eax, 0x08);
                if (ctx.ecx < devices.dpads.size() && wanted < 36000 && wanted % 9000 == 0) {
                    ctx.edx = (devices.dpads[ctx.ecx] & 1 << (wanted / 9000)) != 0 ? wanted : 0xffffffff;
                }
            });
            hook(find("53    68 00 01 00 00    50    FF D2    85 C0") + 0x09, [](SafetyHookContext& ctx) {
                if (SUCCEEDED(ctx.eax)) {
                    ignoreWindowsKeys(reinterpret_cast<u8*>(ctx.ebx));
                    devices.keyboard.step(reinterpret_cast<u8*>(ctx.ebx));
                }
            });
            devices.windowActive = field<const u8*>(find("C6 05 ?? ?? ?? ?? 01    EB 2A    81"), 0x02);
            const uintptr_t keyUsed = find("A1 ?? ?? ?? ??    8B 0D ?? ?? ?? ??    8B 15 ?? ?? ?? ??    A3 ?? ?? ?? ??    A1 ?? ?? ?? ??    89 0D ?? ?? ?? ??    89 15 ?? ?? ?? ??    A3 ?? ?? ?? ??    43    83 FB 18");
            devices.keyboardId = field<const std::array<u32, 4>*>(keyUsed, 0x01);
            devices.lastUsed = field<std::array<u32, 4>*>(keyUsed, 0x12);
            hook(find("53    6A 14    50    FF D2    85 C0") + 0x06, [](SafetyHookContext& ctx) {
                if (SUCCEEDED(ctx.eax)) {
                    auto& state = *reinterpret_cast<DIMOUSESTATE2*>(ctx.ebx);
                    devices.mouse.step(state.rgbButtons);
                    devices.wheelReads += state.lZ != 0;
                    state.lX += devices.x;
                    state.lY += devices.y;
                    state.lZ += devices.wheel;
                    frameWheel += state.lZ;
                    mouseUsed(state);
                    if (state.lZ != 0 && field<i16>(ctx.esi, 0x2574) == 0) {
                        wheelZoom = (std::min)(static_cast<f32>(devices.wheelReads), stepTime) / stepTime;
                    }
                }
                devices.x = devices.y = devices.wheel = 0;
                devices.wheelReads = 0;
            });
            hook(find("8B CA    C1 E1 04    03 CF    D9 01    D9 C1    DA E9") + 0x07, [](SafetyHookContext& ctx) {
                ctx.ecx = ctx.edi;
            });
            hook(find("D9 9E E8 00 00 00    D9 86 E8 00 00 00    DD 05") + 0x06, [](SafetyHookContext& ctx) {
                f32 before = field<f32>(ctx.ebp - 0x0c, 0);
                f32& zoom = field<f32>(ctx.esi, 0xe8);
                zoom = before + (zoom - before) * wheelZoom;
            });
            hook(find("D9 5C 24 1C    89 86 78 25 00 00") + 0x04, [](SafetyHookContext& ctx) {
                devices.server = ctx.esi;
                ignoreOtherWindows();
                wheelZoom = 1.0f;
                // The wheel and the scaled movement. Only a mouse that can be read sets them, else the last ones stayed.
                field<i32>(ctx.esi, 0x2510) = 0;
                field<f32>(ctx.esi, 0x2520) = field<f32>(ctx.esi, 0x2524) = 0.0f;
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

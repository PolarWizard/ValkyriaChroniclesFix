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
 * @file fixed_step.cpp
 * @brief The clock of the fixed logic step, and the frames drawn between two steps.
 */

#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    uintptr_t* canvasList = nullptr;
    bool fastForward = false;

    namespace
    {
        constexpr i32 maxSteps = 4;     ///< Steps per drawn frame at most. A longer debt is dropped.
        constexpr u32 fullStep = 60000 / stepsPerSecond;    ///< The time step in 1/1000 of 1/60 s, as the main loop has it.
        constexpr u32 hiddenStep = 60000 / 240;             ///< The same while nothing can be seen, see [`Shown`].
        constexpr std::array channels { &lookChannel, &cameraChannel, &modelChannel, &effectChannel, &ribbonChannel, &hudChannel, &inputChannel };

        std::vector<SafetyHookMid> hooks;
        SafetyHookInline renderHook;
        i32 hideHudKey = 0;     ///< F1 to F12 as 1 to 12, 0 for none.

        /// The game's own objects and functions, found by [`install`].
        struct Game {
            BOOL (WINAPI** queryCounter)(LARGE_INTEGER*) = nullptr; ///< Import slot of QueryPerformanceCounter.
            void (__cdecl* endScene)() = nullptr;   ///< `FUN_00815bd0`: ends the scene, keeps the draw lists.
            IDirect3DDevice9** device = nullptr;    ///< `0x01b841d4`.
            uintptr_t* renderer = nullptr;          ///< `0x01b843c0`.
            uintptr_t* frameMemory = nullptr;       ///< `0x01b84444`: vertices and matrices of one frame.
            u32* arenaUsed = nullptr;               ///< `0x01a7f268`: bytes used of the draw arena.
            u32* frameCounter = nullptr;            ///< `0x01a7f28c`: its lowest bit picks one of two vertex buffers.
            u32* fastForward = nullptr;             ///< `0x01b83e9c`: up to 20 updates per pass, while loading.
            uintptr_t* battle = nullptr;            ///< `0x01b83eb4`.
            uintptr_t* battleSystem = nullptr;      ///< `0x01b834d4`: its state is at +0xec.
            i32 (__cdecl* isEnemyPhase)() = nullptr;    ///< `FUN_005cb070`: the computer plays its turn. Needs a battle.
            i32 (__cdecl* isInEvent)() = nullptr;   ///< `FUN_0043c970`: a scripted scene or talk runs.
            uintptr_t* sceneServer = nullptr;       ///< `0x0198a33c`: `ShEnvServer`, the HUD's layer is at `+0x84`.
            uintptr_t* battleSwitches = nullptr;    ///< `0x01b8340c`: the debug switches of a battle, 0 outside of battles.
            uintptr_t* scene = nullptr;             ///< `0x01994458`: the 3D view, drawn on the screen unless `+0x3cc` is 0.
            uintptr_t* fade = nullptr;              ///< `0x01a3ba74`: `VlSimpleFade`, the fade of the whole screen.
            uintptr_t* loadingPicture = nullptr;    ///< `0x01b83ec0`: `VlLoading`, the picture of "Now Loading". May be 0.
            uintptr_t* resourceServer = nullptr;    ///< `0x0198a3c0`: loads models, pictures and scripts. Busy: `0x80000000` in `+0x08`.
            i32 (__cdecl* updateFiles)() = nullptr; ///< `FUN_008081e0`: goes on with every file being read.
            i32 (__stdcall* updateTasks)(uintptr_t) = nullptr;  ///< `FUN_0057b980`: goes on with every task of a server.
            std::array<f32*, 2> timeSteps{};        ///< `0x01a7c5ac` and `0x01a79cdc`.
            uintptr_t app = 0;                      ///< The main loop's application object.
            uintptr_t limiterEnd = 0;               ///< `0x00821be1`: behind the limiter's waiting loop.
            uintptr_t presentEnd = 0;               ///< `0x00821d6c`: behind the main loop's Present.
            uintptr_t flipEnd = 0;                  ///< `0x005cf73f`: behind the flip of the water targets.
        } game;

        /// The last measurements of something, zeros at first.
        template <size_t Size>
        struct Recent {
            std::array<i64, Size> values{};
            size_t next = 0;

            void add(i64 value) {
                values[next] = value;
                next = (next + 1) % Size;
            }

            /// The value that `rank` others are not above. A few outliers do not change it.
            i64 ranked(size_t rank) const {
                auto sorted = values;
                std::ranges::sort(sorted);
                return sorted[rank];
            }
        };

        /// What the last step has drawn, which decides how long the next one is.
        enum class Shown {
            nothing,    ///< Nothing at all, or an opaque fade in front of everything.
            picture,    ///< One picture: a black one, a logo or a movie.
            scene,
        };

        /// All times are in ticks of the performance counter.
        struct Clock {
            i64 frequency = 0;
            i32 speed = 1;          ///< How many times as fast the steps follow each other, see [`wantsFastForward`].
            i64 stepPeriod = 0;
            i64 framePeriod = 0;    ///< The shortest time between two frames, by the option `cap`. 0 without one.
            i64 stepDue = 0;        ///< When the next step is due. The last one was due a step period earlier.
            i64 frameStart = 0;     ///< When to start drawing the frame being prepared.
            i64 frameDue = 0;       ///< The time that frame shows, see [`expectFrame`].
            i64 lastFrame = 0;      ///< The time the frame before it showed.
            i64 firstFrame = 0;     ///< The time the first frame of the last step showed.
            i64 stepStart = 0;      ///< When the running step has started.
            i64 passStart = 0;      ///< When the last pass of the main loop has begun.
            i32 frames = 0;         ///< Frames drawn in the running step.
            bool skipFrame = false; ///< The running step is not presented.
            bool presented = false; ///< [`render`] has presented all frames of the running step.
            bool recorded = false;  ///< The channels recorded the last step.
            Shown shown = Shown::scene;
            Recent<3> firstTimes;   ///< How long the first frame of a step took, from its start to the next one's.
            Recent<5> frameTimes;   ///< The same for the other frames.
            Recent<16> stepTimes;   ///< How long the steps took until they could be drawn.
        } clock;

        /// What [`install`] got for the faster enemy turns.
        struct EnemyTurn {
            i32 speed = 1;
            uintptr_t* pads = nullptr;
            u32* activePad = nullptr;
        } enemyTurn;

        /**
         * @brief Whether the next step belongs to an enemy turn that the player wants to go faster.
         *
         * @details
         * The button is R1 of the virtual pad (`0x800` in the held buttons at `+0x48`), so it follows the player's key
         * settings. In the player's own turn the game only looks at new presses of it, so holding it for too long does
         * nothing. In scripted talks the turn keeps its speed, because the voices do too. State 7 is the end of the battle
         * (`SlgSystemStateEndBattle`): after a defeat it stays the enemy turn behind the Game Over menu.
         */
        bool wantsFastForward() {
            if (enemyTurn.speed <= 1 || *game.fastForward != 0) {
                return false;
            }
            uintptr_t battle = *game.battle;
            uintptr_t stage = battle != 0 ? field<uintptr_t>(battle, 0x13b4) : 0;
            if (stage == 0 || field<uintptr_t>(stage, 0x6f8) == 0 || game.isEnemyPhase() == 0 || game.isInEvent() != 0) {
                return false;
            }
            if (*game.battleSystem == 0 || field<i32>(*game.battleSystem, 0xec) == 7) {
                return false;
            }
            uintptr_t pad = enemyTurn.pads[*enemyTurn.activePad];
            return pad != 0 && (field<u32>(pad, 0x48) & 0x800) != 0;
        }

        i64 now() {
            LARGE_INTEGER counter;
            (*game.queryCounter)(&counter);
            return counter.QuadPart;
        }

        /**
         * @brief Waits until `due`: short naps, and a spin for the last 1.5 ms, which a nap could miss. Reads the input
         * devices every 4 ms, or once if there is no time to wait.
         *
         * @details
         * Windows older than 10 1803 has no high-resolution timer. The game has set the system timer to 1 ms
         * (`timeBeginPeriod` at `0x007e49ba`), so `Sleep(1)` is close enough there.
         */
        void waitUntil(i64 due) {
            static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            auto timeLeft = [due] {
                static i64 nextSample = 0;
                if (i64 time = now(); time >= nextSample) {
                    nextSample = time + clock.frequency / 250;
                    sampleInput();
                }
                return due - now();
            };
            for (i64 left = timeLeft(); left > 0; left = timeLeft()) {
                LARGE_INTEGER nap { .QuadPart = -5000 };   // 0.5 ms from now
                if (left * 2000 < clock.frequency * 3) {
                    YieldProcessor();
                }
                else if (timer != nullptr && SetWaitableTimer(timer, &nap, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer, INFINITE);
                }
                else {
                    Sleep(1);
                }
            }
        }

        /**
         * @brief What the last step has drawn.
         *
         * @details
         * A fade that is not at its usual depth (`+0x88`, usually `+0x90`) may be behind a text or a picture.
         */
        Shown whatIsShown() {
            u32 items = 0;
            forEachItem([&items](uintptr_t, uintptr_t) { items++; });
            if (items <= 1) {
                return items == 0 ? Shown::nothing : Shown::picture;
            }
            uintptr_t fade = *game.fade;
            bool hidden = fade != 0 && field<u32>(fade, 0x94) >= 0xff000000 && field<f32>(fade, 0x88) == field<f32>(fade, 0x90);
            return hidden ? Shown::nothing : Shown::scene;
        }

        /**
         * @brief How long the next step is, in 1/1000 of 1/60 s.
         *
         * @details
         * With one picture there is nothing to blend, so a step is as long as a frame at the refresh rate of the launcher.
         * While nothing can be seen, the game mostly waits: a scene ends and the next one starts one stage per update, and
         * the music fades out over 30 updates. So these steps are as short as possible. Timers keep their speed, because
         * the time step is as short as the step. While the game loads, nothing waits, so the steps stay as at 60 FPS.
         *
         * @param refreshPeriod The time between two frames at the refresh rate of the launcher.
         */
        u32 nextStep(u32 refreshPeriod) {
            if (clock.shown == Shown::nothing) {
                return *game.fastForward != 0 ? 1000 : hiddenStep;
            }
            return clock.shown == Shown::picture ? (std::min)(fullStep, refreshPeriod) : fullStep;
        }

        /**
         * @brief Fades the picture of "Now Loading" out in as many steps as at 60 FPS.
         *
         * @details
         * It lies in front of the fade. `FUN_005e70f0` takes the rate at `+0x8c` times the time step from its alpha, which
         * is 15 updates at 60 FPS, while the next scene waits for a number of updates. With the shorter steps the scene
         * would appear behind the picture. The game sets the rate anew whenever it shows or hides the picture.
         */
        void fadeLoadingPicture() {
            uintptr_t picture = *game.loadingPicture;
            if (clock.shown == Shown::nothing && picture != 0 && field<u32>(picture, 0x84) == 2) {
                field<f32>(picture, 0x8c) = 1000.0f / (15.0f * hiddenStep);
            }
        }

        /// Calls a virtual function of the application object.
        void callApp(uintptr_t slot) {
            reinterpret_cast<i32(__thiscall*)(uintptr_t)>(field<uintptr_t>(field<uintptr_t>(game.app, 0), slot))(game.app);
        }

        void setTimeSteps(f32 value) {
            for (f32* step : game.timeSteps) {
                *step = value;
            }
        }

        /**
         * @brief What beginning another scene or drawing changes, although the draw lists still depend on it.
         */
        struct DrawState {
            static constexpr std::array<uintptr_t, 4> memoryFields { 0x08, 0x0c, 0x1c, 0x20 };
            using Attributes = std::array<u8, 0xe0>;    ///< Canvas `+0x100`: attribute and light stacks.

            std::array<u32, 4> memory{};
            u32 arenaUsed = 0;
            u32 frameCounter = 0;
            std::vector<std::pair<uintptr_t, Attributes>> canvases;

            void save() {
                for (size_t i = 0; i < memory.size(); i++) {
                    memory[i] = field<u32>(*game.frameMemory, memoryFields[i]);
                }
                arenaUsed = *game.arenaUsed;
                frameCounter = *game.frameCounter;
                canvases.clear();
                for (uintptr_t canvas = *canvasList; canvas != 0; canvas = field<uintptr_t>(canvas, 0x4c)) {
                    canvases.emplace_back(canvas, field<Attributes>(canvas, 0x100));
                }
            }

            void restore() const {
                for (size_t i = 0; i < memory.size(); i++) {
                    field<u32>(*game.frameMemory, memoryFields[i]) = memory[i];
                }
                *game.arenaUsed = arenaUsed;
                *game.frameCounter = frameCounter;
                for (const auto& [canvas, attributes] : canvases) {
                    field<Attributes>(canvas, 0x100) = attributes;
                }
            }
        } drawState;

        IDirect3DQuery9* mark = nullptr;    ///< The end of the last frame on the graphics card.

        /// Runs before the game resets or frees the device: a reset fails and Direct3D crashes while `mark` exists.
        void releaseMark(SafetyHookContext&) {
            if (mark != nullptr) {
                std::exchange(mark, nullptr)->Release();
            }
        }

        /**
         * @brief Waits until the graphics card has finished the frame before the one that has just been presented.
         *
         * @details
         * Without this, up to six frames wait for a busy graphics card, so each is shown much later than it was meant for.
         * With one waiting, the card still never runs out of work.
         */
        void waitForGraphicsCard() {
            IDirect3DQuery9* before = std::exchange(mark, nullptr);
            if (SUCCEEDED((*game.device)->CreateQuery(D3DQUERYTYPE_EVENT, &mark))) {
                mark->Issue(D3DISSUE_END);
            }
            if (before != nullptr) {
                while (before->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) {
                    YieldProcessor();
                }
                before->Release();
            }
        }

        /**
         * @brief Measures the frame that has just been presented. The next one can start now, but not before the time the
         * option `cap` allows.
         *
         * @param first Whether it was the first one of its step.
         */
        void endFrame(bool first) {
            i64 start = (std::max)(clock.frameStart + clock.framePeriod, now());
            i64 frameTime = start - clock.frameStart;
            if (first) {
                clock.firstTimes.add(frameTime);
            }
            if (!first || frameTime > clock.stepPeriod * 3 / 4) {   // so long that there may be no other frames
                clock.frameTimes.add(frameTime);
            }
            clock.frameStart = start;
        }

        /**
         * @brief The time the next frame has to show, so that things move as far as the time it is on the screen.
         *
         * @details
         * Present waits for the display or the graphics card, so a frame can take longer than `framePeriod`. How long the
         * last ones took is known when the next one starts. The display shows them evenly even if Present returns a little
         * early or late, so a small error is made up slowly. One of more than 2/5 of a frame is not noise: a frame may take
         * half or twice as long from now on. It is made up at once.
         * The step runs within its first frame. If that makes the frame late every time, it shows a later time.
         */
        i64 expectFrame(bool first) {
            i64 frameTime = clock.frameTimes.ranked(2);
            i64 late = clock.frameStart - (clock.frameDue + frameTime);
            i64 due = clock.frameStart - (std::abs(late) > frameTime * 2 / 5 ? 0 : late - late / 4);
            if (first) {
                due += std::clamp(clock.firstTimes.ranked(0) - frameTime, 0LL, clock.stepPeriod);
            }
            return (std::max)(due, clock.frameDue);
        }

        /// How long after a frame that shows the last step in full the next step is due: room for small errors.
        i64 margin() {
            return clock.stepPeriod / 64;
        }

        /**
         * @brief Moves the steps so that the last frame of each shows it in full, if a step is a whole number of frames.
         *
         * @details
         * Otherwise a late frame decides how old the picture is from then on, up to one frame. The last step tells whether
         * a whole number fits. The steps move by 2% of their length at most, which cannot be seen and keeps the speed of the
         * game when frames are late all the time.
         */
        void alignStep() {
            i64 span = clock.frameDue - clock.firstFrame;
            if (clock.frames == 0 || std::abs(span - clock.stepPeriod) > clock.stepPeriod / 100) {
                return;
            }
            i64 frameTime = span / clock.frames;
            i64 early = (clock.stepDue - clock.frameDue - margin()) % frameTime;
            if (early > frameTime / 2) {
                early -= frameTime;
            }
            clock.stepDue -= std::clamp(early, -clock.stepPeriod / 50, clock.stepPeriod / 50);
        }

        /**
         * @brief Goes on with loading between two steps, for as long as there is something to load and at most 4 ms.
         *
         * @details
         * The game loads one thing after another, and each takes a few updates: open, read, close, unpack, create. With 30
         * updates a second, the pictures of a talk and the models of a room would come later than at 60 FPS.
         * Only these two updates run here, so nothing else in the game moves on. The order of loading stays the same,
         * because the server still loads one thing at a time.
         */
        void load() {
            uintptr_t server = *game.resourceServer;
            i64 end = now() + clock.frequency / 250;
            while (server != 0 && (field<u32>(server, 0x08) & 0x80000000) != 0 && now() < end) {
                game.updateFiles();
                game.updateTasks(server);
                SwitchToThread();   // to the thread that reads
            }
        }

        /**
         * @brief Decides what the next pass of the main loop is for, and waits until it is time for it.
         *
         * @details
         * The step a frame needs runs shortly before the frame starts, so that the frame is not late by the length of the
         * step. How long that is differs between scenes and PCs, so it is measured: only 2 of the last 16 steps took longer.
         * A faster enemy turn has shorter times between its steps. The time step stays 2, so each does what it always does.
         */
        void beginStep(SafetyHookContext& ctx) {
            i64 time = now();
            game.app = field<uintptr_t>(ctx.esp, 0x44);
            fastForward = wantsFastForward();
            clock.speed = fastForward ? enemyTurn.speed : 1;
            clock.stepPeriod = clock.frequency / (stepsPerSecond * clock.speed);
            u32 refreshPeriod = field<u32>(ctx.esp, 0x14);
            u32 passTime = nextStep(refreshPeriod);
            bool loading = *game.fastForward != 0;
            f32 sinceLastPass = static_cast<f32>(time - clock.passStart) * 60.0f / static_cast<f32>(clock.frequency);
            loadingStep = loading ? std::clamp(sinceLastPass, 0.0f, stepTime) : static_cast<f32>(passTime) / 1000.0f;
            musicFade = 8.0f * 1000.0f / static_cast<f32>((std::min)(fullStep, refreshPeriod));  // the steps while it fades
            clock.passStart = time;
            if (loading || !clock.recorded) {
                for (const Channel* channel : channels) {
                    channel->forget();
                }
            }
            clock.recorded = false;

            if (loading) {
                clock.frameStart = clock.frameDue = time;
            }
            else if (clock.presented) {
                if (time - clock.frameStart > clock.frequency / 500) {
                    clock.frameStart = time;    // the end of the last pass took long, so the frame starts later
                }
                clock.frameDue = expectFrame(true);
            }
            else if (!clock.skipFrame) {
                // After loading, and after a step without canvases, which draws once at any frame rate.
                clock.frameStart = clock.frameDue = (std::max)({ clock.frameStart + clock.framePeriod, clock.stepDue, time });
            }
            clock.presented = false;
            if (loading || clock.frameDue - clock.stepDue >= maxSteps * clock.stepPeriod) {
                // In a faster enemy turn a frame can always be that late, so as many steps as possible are made up.
                clock.stepDue = clock.frameDue - (clock.speed > 1 ? (maxSteps - 1) * clock.stepPeriod : 0);
            }
            clock.stepDue += passTime * clock.frequency / (60000 * clock.speed);
            clock.skipFrame = clock.stepDue <= clock.frameDue;
            if (!clock.skipFrame) {
                if (passTime == fullStep) {
                    alignStep();
                }
                clock.firstFrame = clock.frameDue;
            }
            clock.frames = 0;
            if (!loading) {
                load();
            }
            waitUntil(clock.frameStart - clock.stepTimes.ranked(13) - clock.frequency / 2000);
            clock.stepStart = now();

            ctx.esi = passTime;
            ctx.eip = game.limiterEnd;
        }

        /**
         * @brief Turns the draw lists into Direct3D calls, without the HUD while `hideHudKey` is held in a battle.
         *
         * @details
         * `FUN_0056bba0` skips a layer whose field `+0x244` is 0. The game hides the HUD's layer with it too, in
         * `FUN_006336a0`. Here it is 0 only while a frame is drawn, so the game does not notice.
         * The book, story scenes, videos and talks in a battle are in that layer as a whole, and without it the screen is
         * black. So the key does nothing outside of battles, nor while `FUN_005d18b0` leaves the 3D view out for a talk.
         */
        void drawLists() {
            bool hide = hideHudKey != 0 && *game.battleSwitches != 0 && *game.scene != 0 && field<u32>(*game.scene, 0x3cc) != 0 &&
                isFunctionKeyDown(hideHudKey);
            uintptr_t hud = hide ? field<uintptr_t>(*game.sceneServer, 0x84) : 0;
            if (hud == 0) {
                renderHook.unsafe_call<void>();
                return;
            }
            u32 shown = std::exchange(field<u32>(hud, 0x244), 0);
            renderHook.unsafe_call<void>();
            field<u32>(hud, 0x244) = shown;
        }

        /// Draws the lists once, as they are at `clock.frameDue`.
        void drawFrame() {
            f32 step = *game.timeSteps[0];  // of the running step, which can be a shorter one
            f32 ticks = static_cast<f32>(clock.frequency) / (60.0f * static_cast<f32>(clock.speed));
            f32 sinceLast = static_cast<f32>(clock.frameDue - clock.lastFrame) / ticks;
            f32 timeLeft = static_cast<f32>(clock.stepDue - margin() - clock.frameDue) / ticks;
            f32 alpha = std::clamp(1.0f - timeLeft / step, 0.0f, 1.0f);
            clock.lastFrame = clock.frameDue;

            // When loading starts, the last frame can have been meant for a later time than this one. The save list counts
            // the milliseconds in unsigned numbers, so a negative step stops the game for almost a minute.
            setTimeSteps(std::clamp(sinceLast, 0.0f, maxSteps * stepTime));
            for (const Channel* channel : channels) {
                channel->open(alpha, cameraCut);
            }
            drawLists();
            frameWheel = 0;
            for (const Channel* channel : channels | std::views::reverse) {
                channel->close();
            }
            setTimeSteps(step);
        }

        /**
         * @brief Replaces `FUN_0056bb40`, which turns the finished draw lists of a step into Direct3D calls.
         *
         * @details
         * Draws and presents every frame that is due before the next step. How long Present waits is only known afterwards,
         * so the last frame is presented here too, and the main loop's Present is skipped.
         */
        void __cdecl render() {
            clock.shown = whatIsShown();
            fadeLoadingPicture();
            for (const Channel* channel : channels) {
                channel->capture();
            }
            clock.recorded = true;
            clock.stepTimes.add(now() - clock.stepStart);
            if (clock.skipFrame) {
                return;
            }
            drawState.save();
            while (true) {
                waitUntil(clock.frameStart);
                drawFrame();
                if (*game.fastForward != 0) {
                    return;     // the pass may not be over, so the game presents
                }
                game.endScene();
                callApp(0x24);
                callApp(0x28);  // Present
                clock.presented = true;
                waitForGraphicsCard();
                endFrame(clock.frames++ == 0);
                i64 next = expectFrame(false);
                if (next >= clock.stepDue) {
                    return;
                }
                callApp(0x38);  // window messages
                if (field<u32>(game.app, 0x3c) != 0 || field<u32>(game.app, 0x40) != 0 ||
                    field<u32>(*game.renderer, 0x98) != 0 || field<u32>(*game.renderer, 0x9c) != 0) {
                    return;     // the main loop has to exit or to reset the device now
                }
                clock.frameDue = next;
                field<u32>(game.app, 0x438) = 0;    // clear the render targets
                callApp(0x18);                      // begin a scene
                drawState.restore();
            }
        }
    }

    uintptr_t find(std::string signature) {
        uintptr_t address = Utils::patternScan(GetModuleHandle(nullptr), signature);
        if (address == 0) {
            throw std::runtime_error("did not find '" + signature + "'");
        }
        return address;
    }

    void hook(uintptr_t address, safetyhook::MidHookFn callback) {
        auto created = SafetyHookMid::create(address, callback, SafetyHookMid::StartDisabled);
        if (!created) {
            throw std::runtime_error(std::format("cannot hook {:x}", address - reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr))));
        }
        hooks.push_back(std::move(*created));
    }

    /**
     * @brief Runs the game logic 30 times a second and draws as many frames as the PC can, or as the option `cap` allows.
     *
     * @details
     * The unmodified main loop (`FUN_00821960`) runs one update and draws one frame per pass, and passes the refresh
     * rate's period to the game as its time step. Timers that count updates then run faster the higher the frame rate,
     * and below 30 FPS the whole game slows down, because the time step is at most 2 (1/30 s).
     *
     * With this, a pass of the main loop is one logic step with the time step 2. The frames between two steps are drawn
     * inside the pass, from the same draw lists. If the PC is too slow, up to 3 steps in a row are not drawn, so the
     * game keeps its speed. A longer delay, such as loading, is dropped.
     *
     * How was this found?
     * A pass calls five virtual functions of the application object: `+0x18` begins a scene, `+0x1c` updates and draws,
     * `+0x20` ends the scene and empties the draw lists, `+0x28` presents. Drawing has two halves in `FUN_00584bf0`:
     * `0x00817d20` walks the game's objects and fills the lists of each canvas, then `FUN_0056bb40` turns the lists into
     * Direct3D calls. Counters that belong to the game's speed (text, HUD) sit in the first half. The hooks:
     * - `0x00821ba3`, in the limiter's waiting loop. The period is at `[esp+0x14]` in 1/60000 s, the application object
     *   at `[esp+0x44]`. At `0x00821be1` ESI becomes the time step.
     * - `FUN_0056bb40`, called from `0x00584eca` and `0x00584f8a` without arguments.
     * - `0x00821d63`, Present in the main loop, skipped in a step that is not drawn or has presented its frames already.
     * - `0x00821d9b`, where the main loop begins to reset the device, and `FUN_00825720`, which frees it. Both need the
     *   mark of [`waitForGraphicsCard`] to be gone.
     * - `0x005cf72f`, where each update flips the two water targets. The one not drawn to is the picture of the frame
     *   before, so a step that is not drawn must not flip them.
     * - `0x00821a4a` limits the refresh rate to 150. Only the steps on a black screen follow it now, so the limit is raised.
     * - `FUN_005ba810` searches the enemy's route: it tries 800 neighbours per update (`0x005bb2c5`) and gives up after 240
     *   updates (`0x005ba8aa`). Twice as many tries and half the updates find the same routes in the same time as at
     *   60 FPS.
     * - "Game Over" (`FUN_006cabf0`) stays for 30 updates (`0x006cacc7`) and then for 60 (`0x006cad6f`). Half as many take
     *   as long as at 60 FPS.
     *
     * Why it works:
     * Drawing builds its matrices beside the ones in the lists and never changes the lists: a second call gives the same
     * picture. In between, `FUN_00815bd0` ends the scene without emptying the lists, and the scene that begins next
     * takes back what [`DrawState`] saved. Every frame is finished before the game frees the objects it has deleted
     * (`0x0058504a`). Overlays that age while drawing read the time step, which is the real time since the last frame
     * for as long as the frame is drawn.
     *
     * While `0x01b83e9c` is set, the game runs up to 20 updates per pass to load faster. Such a pass draws once and
     * nothing waits, see [`loadingStep`]. Before and after, some steps on a black screen only count up to the next stage.
     * They are shorter, see [`nextStep`]. The fade is found in the update of `VlSimpleMovie` (`0x00607599`): its colour is at
     * `+0x94`.
     * What the game loads while it runs is loaded between the steps too, see [`load`]. The unmodified game calls
     * `FUN_008081e0` at `0x00821065` and `FUN_0057b980` in `FUN_0057b400`, the server's own update, both once per update.
     */
    void install(i32 cap, i32 enemyTurnSpeed, uintptr_t* pads, u32* activePad, i32 hideHudKey) {
        FixedStep::hideHudKey = hideHudKey;
        auto operand = []<typename T>(T*& pointer, uintptr_t address) { pointer = *reinterpret_cast<T**>(address); };
        try {
            uintptr_t limiter = find("3B 44 24 18    73 21    8B 54 24 14    2B D0    6B D2 7D");
            uintptr_t present = find("8B 16    8B 42 28    8B CE    FF D0    8B 5C 24 14");
            uintptr_t render = find("53    8B 1D ?? ?? ?? ??    56    57    33 F6    8D BB 80 00 00 00");
            uintptr_t flip = find("8B 83 98 03 00 00    48    83 E0 01    89 83 98 03 00 00    D9 83 60 05 00 00");
            uintptr_t refreshLimit = find("81 F9 96 00 00 00    76 07    B9 96 00 00 00");
            uintptr_t routeTries = find("81 7C 24 44 20 03 00 00    0F 8D");
            uintptr_t routeUpdates = find("81 BE AC 02 00 00 F0 00 00 00    7E");
            uintptr_t gameOverStart = find("C7 87 8C 00 00 00 1E 00 00 00");
            uintptr_t gameOverEnd = find("C7 87 8C 00 00 00 3C 00 00 00");
            uintptr_t timeStep = find("D9 15 ?? ?? ?? ??    D9 1D ?? ?? ?? ??    D9 05 ?? ?? ?? ??    D8 15");
            uintptr_t end = find("51    E8 ?? ?? ?? ??    E8 ?? ?? ?? ??    83 3D ?? ?? ?? ?? 00    C7 05 ?? ?? ?? ?? 00 00 00 00");
            // The second call empties the lists: `push ebx; push edi; mov edi, [canvasList]`.
            uintptr_t emptyLists = Utils::resolveRelative(end + 0x06, 1, 5);
            operand(game.sceneServer, render + 0x03);
            if (hideHudKey != 0) {
                operand(game.battleSwitches, find("8B 3D ?? ?? ?? ??    85 C0    74 35    8B 4C 24 1C    8B 11    D9 42 08") + 0x02);
                operand(game.scene, find("A1 ?? ?? ?? ??    85 C0    74 0D    83 B8 CC 03 00 00 00") + 0x01);
            }
            game.limiterEnd = limiter + 0x3e;
            game.presentEnd = present + 0x09;
            game.flipEnd = flip + 0x10;
            game.endScene = reinterpret_cast<void(__cdecl*)()>(Utils::resolveRelative(end + 0x01, 1, 5));
            operand(game.arenaUsed, end + 0x14);
            operand(canvasList, emptyLists + 0x04);
            operand(game.timeSteps[0], timeStep + 0x02);
            operand(game.timeSteps[1], timeStep + 0x08);
            operand(game.queryCounter, find("8D 44 24 1C    50    FF 15 ?? ?? ?? ??    80 3D") + 0x07);
            uintptr_t reset = find("A1 ?? ?? ?? ??    8B 10    50    8B 42 0C    FF D0    3B C5    74 07");
            uintptr_t freeDevice = find("55    33 ED    39 2D ?? ?? ?? ??    0F 84 B8 02 00 00    53    56    57");
            operand(game.device, reset + 0x01);
            operand(game.renderer, find("8B 35 ?? ?? ?? ??    39 AE 98 00 00 00    0F 85") + 0x02);
            operand(game.fastForward, find("55    8B EC    83 E4 F8    51    A1 ?? ?? ?? ??    53    56    57    8B F9    BB 14 00 00 00") + 0x08);
            operand(game.fade, find("8B 87 B4 02 00 00    83 E8 00    8B 0D ?? ?? ?? ??    56    8B 35") + 0x0b);
            operand(game.loadingPicture, find("C7 80 84 00 00 00 02 00 00 00    C3") - 0x28);
            operand(game.resourceServer, find("A1 ?? ?? ?? ??    C7 46 60 2C 00 00 00    85 C0") + 0x01);
            game.updateFiles = reinterpret_cast<i32(__cdecl*)()>(find("A1 ?? ?? ?? ??    53    8B 58 14    55    56    57"));
            game.updateTasks = reinterpret_cast<i32(__stdcall*)(uintptr_t)>(
                find("55    8B EC    83 EC 08    53    33 DB    56    57    89 5D F8    33 C0"));
            operand(game.frameMemory, find("A1 ?? ?? ?? ??    8B 48 08    2B 48 0C    89 48 28    3B 48 2C") + 0x01);
            operand(game.frameCounter, find("FF 05 ?? ?? ?? ??    E8 ?? ?? ?? ??    33 C0    39 05 ?? ?? ?? ??    74 05") + 0x02);

            try {
                uintptr_t phase = find("A1 ?? ?? ?? ??    85 C0    75 01    C3    8B 80 88 00 00 00    83 F8 FF    75 0D");
                game.isEnemyPhase = reinterpret_cast<i32(__cdecl*)()>(phase);
                operand(game.battle, phase + 0x24);
                game.isInEvent = reinterpret_cast<i32(__cdecl*)()>(
                    find("A1 ?? ?? ?? ??    85 C0    74 07    8B 80 8C 00 00 00    C3    33 C0    C3"));
                operand(game.battleSystem, find("A1 ?? ?? ?? ??    D9 EE    53    56    33 D2    83 B8 EC 00 00 00 07") + 0x01);
                if (pads == nullptr) {
                    throw std::runtime_error("did not find the pads");
                }
                enemyTurn = { enemyTurnSpeed, pads, activePad };
            }
            catch (const std::exception& e) {
                spdlog::error("fixedStep : {}; enemy turns cannot run faster", e.what());
            }

            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            clock.frequency = frequency.QuadPart;
            clock.framePeriod = cap == 0 ? 0 : clock.frequency / cap;

            hook(limiter, beginStep);
            hook(present, [](SafetyHookContext& ctx) {
                if (clock.skipFrame || clock.presented) {
                    ctx.eip = game.presentEnd;
                }
            });
            hook(flip, [](SafetyHookContext& ctx) {
                if (clock.skipFrame) {
                    ctx.eip = game.flipEnd;
                }
            });
            hook(reset, releaseMark);
            hook(freeDevice, releaseMark);
            renderHook = safetyhook::create_inline(render, FixedStep::render, safetyhook::InlineHook::StartDisabled);
            for (const Channel* channel : channels) {
                channel->install();
            }

            bool enabled = renderHook && renderHook.enable();
            for (SafetyHookMid& mid : hooks) {
                enabled = enabled && mid.enable();
            }
            if (!enabled) {
                throw std::runtime_error("cannot enable the hooks");
            }
            fixTimeSteps();
            std::string unlimited = "E8 03 00 00";  // 1000
            Utils::patch(refreshLimit + 0x02, unlimited);
            Utils::patch(refreshLimit + 0x09, unlimited);
            std::string twiceTheTries = "40 06 00 00";      // 1600
            std::string halfTheUpdates = "78 00 00 00";     // 120
            Utils::patch(routeTries + 0x04, twiceTheTries);
            Utils::patch(routeUpdates + 0x06, halfTheUpdates);
            std::string halfASecond = "0F 00 00 00";    // 15
            std::string oneSecond = "1E 00 00 00";      // 30
            Utils::patch(gameOverStart + 0x06, halfASecond);
            Utils::patch(gameOverEnd + 0x06, oneSecond);
            spdlog::info("fixedStep : {} steps per second, {}", stepsPerSecond, cap == 0 ? "no frame cap" : std::format("at most {} frames", cap));
        }
        catch (const std::exception& e) {
            hooks.clear();
            renderHook = {};
            spdlog::error("fixedStep : {}; the logic still follows the frame rate", e.what());
        }
    }
}

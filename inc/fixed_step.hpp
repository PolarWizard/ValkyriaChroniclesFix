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
 * @file fixed_step.hpp
 * @brief Runs the game logic at a fixed rate and draws at any rate.
 *
 * @details
 * `fixed_step.cpp` owns the clock and the hooks. What is drawn between two steps is up to the channels, one per
 * `interp_*.cpp`: each records its values once per step and blends them for each frame.
 */
#pragma once

#include "utils.hpp"

namespace FixedStep
{
    constexpr i32 stepsPerSecond = 30;                  ///< The logic rate. Every duration below follows from it.
    constexpr f32 stepTime = 60.0f / stepsPerSecond;    ///< The game's time step, in 1/60 s: 2 is its own maximum.

    /**
     * @brief One kind of drawn state that is blended between the last two steps.
     */
    struct Channel {
        void (*install)();      ///< Finds and hooks what the channel needs, with [`find`] and [`hook`].
        void (*capture)();      ///< Once per step, when the draw lists are complete, also when no frame shows the step.
        /// Before each frame: writes the values for `alpha`, 0 the step before and 1 the last one. `cut` is
        /// [`cameraCut`], after which the last step has to be drawn as it is.
        void (*open)(f32 alpha, bool cut);
        void (*close)();        ///< After each frame: puts the real values back.
        void (*forget)();       ///< The next step has nothing to do with the last one: drop what was recorded.
    };
    extern const Channel lookChannel;
    extern const Channel cameraChannel;
    extern const Channel modelChannel;
    extern const Channel effectChannel;
    extern const Channel ribbonChannel;
    extern const Channel hudChannel;
    extern const Channel inputChannel;

    /// Whether the camera jumped in the last step. Set by the camera channel's `capture`, which runs before those that use it.
    extern bool cameraCut;

    /// Whether the enemy turn runs faster now, because the player holds the button for it.
    extern bool fastForward;
    /// Whether the areas of the option `showEnemyRanges` are drawn. Set before [`install`].
    inline bool blendEnemyRanges = false;

    /// What the wheel moved since the last frame, for the list of saves, which the game handles once per frame.
    inline i32 frameWheel = 0;

    /// What the letters of the loading screen move by in an update: the time step, or while loading the time since the last pass.
    inline f32 loadingStep = stepTime;

    /// How many updates a fade of the music on a black screen takes: as many as fit in the time of 8 updates at 60 FPS.
    inline f32 musicFade = 8.0f;

    /// Reads the buttons between two steps, so that a step sees what was pressed and released again before it.
    void sampleInput();

    /// Whether F1 to F12 (`number` 1 to 12) is down now, also while another window has the focus. The game does not draw then.
    bool isFunctionKeyDown(i32 number);

    /// Gives instructions that read a wrong time step, or none, the right one. Throws if any of them is not found.
    void fixTimeSteps();

    /**
     * @brief Finds a signature. Throws if it is missing, which leaves the game as it was: see [`install`].
     */
    uintptr_t find(std::string signature);

    /**
     * @brief Adds a mid-function hook that [`install`] enables together with all others. Throws on failure.
     */
    void hook(uintptr_t address, safetyhook::MidHookFn callback);

    /// A field of a game object.
    template <typename T>
    T& field(uintptr_t object, uintptr_t offset) {
        return *reinterpret_cast<T*>(object + offset);
    }

    /// The first canvas, `[0x01a7eedc]`. The next one is at canvas `+0x4c`.
    extern uintptr_t* canvasList;

    /**
     * @brief Calls `visit(canvas, item)` for every entry of the draw lists.
     *
     * @details
     * Item: world matrix at `+0`, record at `+0x84`, draw callback at `+0x94` for a model, else at `+0x80`. The list is an
     * array at canvas `+0x1f4` with `+0x1fc` entries of `0xa0` bytes. It is complete in `capture` and stays until the
     * step ends.
     */
    template <typename Visit>
    void forEachItem(Visit&& visit) {
        for (uintptr_t canvas = *canvasList; canvas != 0; canvas = field<uintptr_t>(canvas, 0x4c)) {
            for (u32 i = 0; i < field<u32>(canvas, 0x1fc); i++) {
                visit(canvas, field<uintptr_t>(canvas, 0x1f4) + i * 0xa0);
            }
        }
    }

    /**
     * @brief Decouples the game logic from the frame rate, or changes nothing if any part of it is not found.
     *
     * @param cap The most frames per second, 0 for no limit.
     * @param enemyTurnSpeed How many times as fast enemy turns run while the player holds the button for it.
     * @param pads The game's virtual pads, null if they were not found.
     * @param activePad Which of them the player uses.
     * @param hideHudKey 1 to 12: frames are drawn without the HUD while F1 to F12 is held in a battle. 0: always with it.
     */
    void install(i32 cap, i32 enemyTurnSpeed, uintptr_t* pads, u32* activePad, i32 hideHudKey);
}

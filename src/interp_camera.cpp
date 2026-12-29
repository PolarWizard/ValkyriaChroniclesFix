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
 * @file interp_camera.cpp
 * @brief Draws the camera between the last two logic steps.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    bool cameraCut = false;

    namespace
    {
        uintptr_t* server = nullptr;    ///< `0x0198a33c`: ShEnvServer, owns the scenes and their cameras.
        uintptr_t* cutScene = nullptr;  ///< `0x01b83ffc`: its list at `+0x64` replaces the camera of talk scenes.

        using Point = std::array<f32, 4>;

        /// The part of a HyCamera (at `+0x50`) from which the game makes the view matrix.
        struct Pose {
            Point eye;
            Point finalEye;     ///< The same as `eye`, except after a motion that only gives a matrix.
            Point target;
            Point finalTarget;
            Point up;
            i32 roll;           ///< 65536 is a full turn.
            u32 changed;        ///< The view matrix has to be made again.
        };

        /// What a scene is seen through.
        struct View {
            uintptr_t scene;
            uintptr_t camera;
            uintptr_t screen;
            bool talk;                  ///< The camera of a talk scene.
            Pose pose;
            f32 fov;
            f32 moved = 0.0f;           ///< How far the eye and the target moved in this step, added up.
            const View* last = nullptr; ///< The same view in the step before, if it can be blended.
        };

        std::vector<View> views;
        std::vector<View> lastViews;

        f32 distance(const Point& a, const Point& b) {
            return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
        }

        /**
         * @brief Records what a scene, the scenes after it and those below it are seen through.
         *
         * @details
         * The same rules as in `FUN_0056bba0`, which draws them, and in `FUN_005d11b0`, which looks for a replacement.
         */
        void addViews(uintptr_t scene) {
            for (; scene != 0; scene = field<uintptr_t>(scene, 0x270)) {
                addViews(field<uintptr_t>(scene, 0x268));
                u32 cameraKind = field<u32>(scene, 0x24c);
                u32 screenKind = field<u32>(scene, 0x254);
                if (field<u32>(scene, 0x244) == 0 || (cameraKind == 1 && field<u32>(scene, 0x240) != 0)) {
                    continue;
                }
                uintptr_t camera = cameraKind == 3 ? field<uintptr_t>(scene, 0x25c) : field<uintptr_t>(*server, cameraKind == 1 ? 0x90 : 0x98);
                uintptr_t screen = screenKind == 3 ? field<uintptr_t>(scene, 0x260) : field<uintptr_t>(*server, screenKind == 1 ? 0x8c : 0x94);
                bool talk = false;
                for (uintptr_t cut = *cutScene != 0 ? field<uintptr_t>(*cutScene, 0x64) : 0; cut != 0; cut = field<uintptr_t>(cut, 0x28)) {
                    if (field<uintptr_t>(cut, 0) == scene && field<uintptr_t>(cut, 4) != 0 && field<uintptr_t>(cut, 8) != 0) {
                        camera = field<uintptr_t>(cut, 4);
                        screen = field<uintptr_t>(cut, 8);
                        talk = true;
                        break;
                    }
                }
                if (camera != 0 && screen != 0) {
                    views.push_back({ scene, camera, screen, talk, field<Pose>(camera, 0x50), field<f32>(screen, 0x54) });
                }
            }
        }

        /**
         * @brief Whether the camera jumped to another place instead of moving there.
         *
         * @details
         * A cut moves the camera far and much farther than the step before did. Moves are measured in distances between
         * eye and target, which stand for how far away the things in the picture are. Down a tank's gun the target is
         * only 1 unit away and the camera shakes by 5, hence the minimum of 20. Talk scenes come as close as 8 units.
         *
         * The limits come from the cameras of more than 200000 logged steps: the map, running, tanks, aiming, shots,
         * enemy phases, briefings and the openings of four battles.
         * - Cuts were a zoom by 1.42 or more, or a move by 0.26 or more that also changed the distance by 11% or more.
         *   Going to or from aiming starts with a move by up to 0.19.
         * - The player can turn the camera faster than that with the mouse, but the distance stays: it changed by 2% in
         *   a turn by 15 degrees and by 7% in one by 30 degrees, where the ground was in the way.
         * - The camera of a talk scene stands or drifts, by at most 0.05 per step. Its cuts were 0.17 or more, some at
         *   the same distance.
         * - A dive from the map to a unit ends at full speed with a move by 0.95. Only the step before tells it from a
         *   cut.
         *
         * Not recognized: the camera that watches an enemy run can hop around an obstacle, by 0.13 and 0.22 in the logs.
         * That is the same as a fast turn by the player, so it is blended within one step. A cut of one camera holds back
         * all blending for its step, also when only a portrait beside the main picture changed.
         */
        bool isCut(const View& view, const View& last) {
            f32 now = distance(view.pose.eye, view.pose.target);
            f32 before = distance(last.pose.eye, last.pose.target);
            f32 size = (std::max)({ now, before, view.talk ? 10.0f : 20.0f });
            f32 limit = view.talk ? 0.1f : std::abs(now - before) > 0.08f * size ? 0.22f : 1.0f;
            return std::abs(std::log(view.fov / last.fov)) > 0.3f || (view.moved > limit * size && view.moved > 3.0f * last.moved);
        }

        void capture() {
            views.swap(lastViews);
            views.clear();
            for (uintptr_t root : { 0x80, 0x84, 0x88 }) {
                addViews(field<uintptr_t>(*server, root));
            }
            cameraCut = false;
            for (View& view : views) {
                auto last = std::ranges::find(lastViews, view.scene, &View::scene);
                if (last == lastViews.end()) {
                    continue;
                }
                if (last->camera != view.camera || last->screen != view.screen) {
                    cameraCut = true;
                    continue;
                }
                view.moved = distance(view.pose.eye, last->pose.eye) + distance(view.pose.target, last->pose.target);
                cameraCut = cameraCut || isCut(view, *last);
                if (view.pose.eye == view.pose.finalEye && view.pose.target == view.pose.finalTarget) {
                    view.last = &*last;
                }
            }
        }

        void open(f32 alpha, bool cut) {
            if (cut) {
                return;
            }
            for (const View& view : views) {
                if (view.last == nullptr) {
                    continue;
                }
                const Pose& last = view.last->pose;
                Pose pose = view.pose;
                for (size_t i = 0; i < pose.eye.size(); i++) {
                    pose.eye[i] = std::lerp(last.eye[i], pose.eye[i], alpha);
                    pose.target[i] = std::lerp(last.target[i], pose.target[i], alpha);
                }
                pose.finalEye = pose.eye;
                pose.finalTarget = pose.target;
                pose.roll -= static_cast<i32>(static_cast<i16>(pose.roll - last.roll) * (1.0f - alpha));
                pose.changed = 1;
                field<Pose>(view.camera, 0x50) = pose;
                field<f32>(view.screen, 0x54) = std::lerp(view.last->fov, view.fov, alpha);
            }
        }

        void close() {
            for (const View& view : views) {
                if (view.last != nullptr) {
                    field<Pose>(view.camera, 0x50) = view.pose;
                    field<u32>(view.camera, 0xa4) = 1;
                    field<f32>(view.screen, 0x54) = view.fov;
                }
            }
        }

        /**
         * @brief Finds the scenes and their cameras.
         *
         * @details
         * Each scene (VlCanvasEnv) is seen through a camera and a screen. Most share those of the ShEnvServer, some have
         * their own, and talk scenes get theirs from a list in the cut scene object.
         *
         * How was this found?
         * `FUN_0056bb40`, the drawing half of a frame, passes the three scene trees at ShEnvServer `+0x80` to
         * `FUN_0056bba0`, which chooses a camera and a screen for each scene and draws it. Drawing a scene starts with
         * `FUN_005d11b0`, which looks the scene up in the cut scene's list. `FUN_00624ee0` searches the same list and
         * starts with its address.
         *
         * Why it works:
         * `FUN_00814bd0` makes the view matrix from eye, target, up and roll when `+0xa4` is set, and all passes of a
         * scene, also shadows, grass and trees, take the view from there and the field of view from the screen at
         * `+0x54`. The update of the game sees only the real values, because they are back before the drawing half ends.
         * The other values are left as they are: the up vector never changed in the logged steps, and the far distance, the
         * center and the zoom of a screen only jumped, when a scene or a portrait changed.
         */
        void findCameras() {
            server = *reinterpret_cast<uintptr_t**>(find("53    8B 1D ?? ?? ?? ??    56    57    33 F6    8D BB 80 00 00 00") + 0x03);
            cutScene = *reinterpret_cast<uintptr_t**>(find("A1 ?? ?? ?? ??    85 C0    74 1F    8B 40 64    33 C9    85 C0    74 16    39 10") + 0x01);
        }
    }

    const Channel cameraChannel {
        .install = findCameras,
        .capture = capture,
        .open = open,
        .close = close,
        .forget = [] { views.clear(); },
    };
}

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
 * @file interp_ribbons.cpp
 * @brief Draws the arcs between units, the path of a throw and the laser sight between the last two logic steps.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        struct Vertex {
            std::array<f32, 3> position;    ///< In the world.
            std::array<u8, 4> color;
            std::array<f32, 2> texture;     ///< Along the ribbon, and from one edge to the other.
        };
        static_assert(sizeof(Vertex) == 0x18);

        /**
         * @brief How many points a ribbon may gain or lose in one step and still be stretched from its old length.
         *
         * @details
         * An obstacle in the way of a throw cuts the path short at once: from 71 to 4 points in the logs. Otherwise a path
         * changed by up to 9 while the player aimed fast, and an arc by up to 5 while the soldier ran. How far the ends move
         * tells nothing: the far end of a path goes as fast as the aim.
         */
        constexpr size_t maxChange = 10;

        /// Two vertices per point of a curve.
        struct Ribbon {
            Vertex* live = nullptr;         ///< Where the game reads them.
            std::vector<Vertex> last;
            std::vector<Vertex> before;     ///< The ribbon of the step before at the same points, empty if there is none.
        };

        std::map<uintptr_t, uintptr_t> records;     ///< Collected while the game fills the draw lists: record by object.
        std::map<uintptr_t, Ribbon> ribbons;        ///< Of the last step, by object.
        uintptr_t* currentCanvas = nullptr;         ///< `0x01a7eed8`.

        void add(uintptr_t object) {
            uintptr_t canvas = *currentCanvas;
            uintptr_t item = field<uintptr_t>(canvas, 0x1f4) + (field<u32>(canvas, 0x1fc) - 1) * 0xa0;
            records[object] = field<uintptr_t>(item, 0x84);
        }

        /// The vertex between `a` and `b`. `turns` is added to the texture position of both.
        Vertex blend(const Vertex& a, const Vertex& b, f32 alpha, f32 turns = 0.0f) {
            Vertex out;
            for (size_t i = 0; i < out.position.size(); i++) {
                out.position[i] = std::lerp(a.position[i], b.position[i], alpha);
            }
            for (size_t i = 0; i < out.color.size(); i++) {
                out.color[i] = static_cast<u8>(std::lerp(static_cast<f32>(a.color[i]), static_cast<f32>(b.color[i]), alpha) + 0.5f);
            }
            out.texture = { std::lerp(a.texture[0], b.texture[0], alpha) + turns, std::lerp(a.texture[1], b.texture[1], alpha) };
            return out;
        }

        /**
         * @brief The ribbon `old` at the points of `now`. The number of points changes with the length of the curve.
         *
         * @details
         * A path that was cut short, or is free again, has its new length at once. It still has to turn with the weapon at
         * its start, so its points keep their distance from there. Those behind the old end move along with it.
         */
        std::vector<Vertex> resample(const std::vector<Vertex>& old, const std::vector<Vertex>& now) {
            size_t points = now.size() / 2;
            size_t oldPoints = old.size() / 2;
            if (points < 2 || oldPoints < 2) {
                return {};
            }
            bool cut = (std::max)(points, oldPoints) - (std::min)(points, oldPoints) > maxChange;
            // The texture moves along and starts again after 1, where it looks the same: takes the shorter way there.
            f32 turns = std::round(now[0].texture[0] - old[0].texture[0]);
            std::vector<Vertex> out;
            for (size_t i = 0; i < points * 2; i++) {
                if (cut) {
                    size_t anchor = (std::min)(i, (oldPoints - 1) * 2 + i % 2);
                    Vertex vertex = now[i];
                    for (size_t axis = 0; axis < vertex.position.size(); axis++) {
                        vertex.position[axis] += old[anchor].position[axis] - now[anchor].position[axis];
                    }
                    out.push_back(vertex);
                    continue;
                }
                f32 at = static_cast<f32>(i / 2) * (oldPoints - 1) / (points - 1);
                size_t point = (std::min)(static_cast<size_t>(at), oldPoints - 2);
                const Vertex* from = &old[point * 2 + i % 2];
                out.push_back(blend(from[0], from[2], at - point, turns));
            }
            return out;
        }

        void capture() {
            std::map<uintptr_t, Ribbon> old = std::move(ribbons);
            ribbons.clear();
            for (const auto& [object, record] : records) {
                uintptr_t node = 0;
                for (uintptr_t list = field<uintptr_t>(record, 0x04); list != 0 && node == 0; list = field<uintptr_t>(list, 0x24)) {
                    node = field<uintptr_t>(list, 0x1c);
                }
                if (node == 0 || field<u32>(node, 0x6c) != sizeof(Vertex)) {
                    continue;
                }
                Ribbon& ribbon = ribbons[object];
                ribbon.live = field<Vertex*>(node, 0x5c);
                ribbon.last.assign(ribbon.live, ribbon.live + field<u32>(node, 0x60));
                if (auto before = old.find(object); before != old.end()) {
                    ribbon.before = resample(before->second.last, ribbon.last);
                }
            }
            records.clear();
        }

        void open(f32 alpha, bool cut) {
            for (const auto& [object, ribbon] : ribbons) {
                for (size_t i = 0; !cut && i < ribbon.before.size(); i++) {
                    ribbon.live[i] = blend(ribbon.before[i], ribbon.last[i], alpha);
                }
            }
        }

        void close() {
            for (const auto& [object, ribbon] : ribbons) {
                std::memcpy(ribbon.live, ribbon.last.data(), ribbon.last.size() * sizeof(Vertex));
            }
        }

        /**
         * @brief Finds the places where the game adds a ribbon to a draw list.
         *
         * @details
         * These ribbons are made anew in each step, in world space. Left as they are, they would shake against the soldier
         * they belong to and against the picture while the camera turns.
         *
         * How was this found?
         * The draw functions of three classes call `FUN_0080f2b0`, which adds an entry to the current canvas, and then
         * write the vertices. The hooks are behind that call. EAX is 0 if there was no room.
         * - `FUN_00479490`, `SlgScoutDirection`, the arcs from the selected unit to the enemies. The hook is at `0x00479665`,
         *   with the object at `[esp+0x38]`. There is one object for each pair of units.
         * - `FUN_004f7b40`, `SlgScInterfaceGrenade` (EBX), the path of a grenade, a mortar shell or a lance. The hook is at
         *   `0x004f7c85`.
         * - `FUN_004f8dd0`, `SlgScInterfaceLaserSight` (EBX). The hook is at `0x004f8f9d`.
         *
         * Why it works:
         * The entry's record has lists, the first at `+0x04` and the next at list `+0x24`. Only one has a node (`+0x1c`), with
         * the vertices at `+0x5c`, their number at `+0x60` and their size at `+0x6c`. Drawing only reads them. The points of an
         * arc or a path are evenly spaced, so a longer one has more of them, and the same share of the way is the same place
         * on the curve. An arc has two parts, and one shorter than 90 units has closer points. When it gets that short, the
         * points slide along the curve within a step, which leaves its shape as it is.
         */
        void installHooks() {
            uintptr_t arc = find("6A 02    C6 42 6B 03    E8 ?? ?? ?? ??    83 C4 04") + 0x0b;
            uintptr_t path = find("6A 02    66 89 48 60    E8 ?? ?? ?? ??    83 C4 04    6A 01    E8 ?? ?? ?? ??    8B 83 F8 00 00 00") + 0x0b;
            uintptr_t laser = find("6A 02    66 89 48 60    E8 ?? ?? ?? ??    83 C4 04    6A 01    E8 ?? ?? ?? ??    8B 83 98 00 00 00") + 0x0b;
            // `mov eax, [currentCanvas]; mov dword [edx+0x34], 0x200`
            currentCanvas = field<uintptr_t*>(path - 0x29, 0x01);

            hook(arc, [](SafetyHookContext& ctx) {
                if (ctx.eax != 0) {
                    add(field<uintptr_t>(ctx.esp, 0x38));
                }
            });
            for (uintptr_t address : { path, laser }) {
                hook(address, [](SafetyHookContext& ctx) {
                    if (ctx.eax != 0) {
                        add(ctx.ebx);
                    }
                });
            }
        }
    }

    const Channel ribbonChannel {
        .install = installHooks,
        .capture = capture,
        .open = open,
        .close = close,
        .forget = [] {
            records.clear();
            ribbons.clear();
        },
    };
}

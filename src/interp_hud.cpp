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
 * @file interp_hud.cpp
 * @brief Draws the HUD between the last two logic steps.
 */

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        using Matrix = std::array<f32, 16>;     ///< Row vectors: the position is in elements 12 to 14.
        using Corner = std::array<f32, 2>;
        using Place = std::array<f32, 3>;

        /// The start of a vertex. What follows, if anything, tells which part of a picture is shown.
        struct Vertex {
            Corner corner;
            f32 depth;
            std::array<u8, 4> color;    ///< Blue, green, red, alpha.
        };

        /**
         * @brief How far an element may jump in one step and still be blended, in units of the 1280x720 HUD.
         *
         * @details
         * A portrait that takes the place of another one jumps. What goes on moving as in the step before does not. At a
         * turn change the medallion of the turn counter and its digits jump by 190 and 208. A marker that starts to slide
         * with the command map moves by up to 170 in most of the logged steps, and by 230 in a few.
         */
        constexpr f32 maxJump = 180.0f;

        /// The same for what stands at a place in the world, in the world's units. On the screen it moves as fast as the
        /// player turns the camera, so there the distance tells nothing.
        constexpr f32 maxWorldJump = 600.0f / stepsPerSecond;

        /// Corners of a part of a sprite: each one is a rectangle.
        constexpr size_t partSize = 4;

        enum class Kind { sprite, text, lines, fade };

        /// An entry of a draw list that shows a sprite, a texture, a text, lines or the fade of the whole screen.
        struct Element {
            uintptr_t item = 0;
            Kind kind = Kind::sprite;           ///< `sprite` also stands for a texture.
            std::optional<Place> place;         ///< Where it is in the world, if the game projects it.
            Corner textPosition{};              ///< The position that is part of the text's vertices.
            std::vector<Corner> moved;          ///< The last step's move of each part's first corner.
            Matrix matrix{}, matrixBefore{};
            std::vector<Vertex> vertices, verticesBefore;
        };

        /// By object, and by how often the object was drawn before in the same step: the book draws some up to three times.
        using Elements = std::map<std::pair<uintptr_t, u32>, Element>;

        Elements walked;                        ///< Collected while the game fills the draw lists.
        Elements drawn;                         ///< Of the last step.
        std::map<uintptr_t, Place> places;      ///< The markers projected in this step, by sprite.
        uintptr_t* currentCanvas = nullptr;     ///< `0x01a7eed8`.
        uintptr_t* mapCursor = nullptr;         ///< `0x01b83510`: SlgCommandCursor, the cursor of the command map.

        void add(uintptr_t object, const Element& element) {
            u32 turn = 0;
            while (!walked.try_emplace({ object, turn }, element).second) {
                turn++;
            }
        }

        /// The entry that was added last.
        uintptr_t lastItem() {
            return field<uintptr_t>(*currentCanvas, 0x1f4) + (field<u32>(*currentCanvas, 0x1fc) - 1) * 0xa0;
        }

        /// Calls `visit(vertex)` for each vertex.
        template <typename Visit>
        void forEachVertex(const Element& element, Visit&& visit) {
            uintptr_t list = field<uintptr_t>(element.item, 0x84);
            bool manyLists = element.kind == Kind::text || element.kind == Kind::lines;
            if (manyLists) {
                list = field<uintptr_t>(list, 0x04);
            }
            for (; list != 0; list = manyLists ? field<uintptr_t>(list, 0x24) : 0) {
                for (uintptr_t node = field<uintptr_t>(list, 0x1c); node != 0; node = field<uintptr_t>(node, 0x74)) {
                    for (u32 i = 0; i < field<u32>(node, 0x60); i++) {
                        visit(field<Vertex>(field<uintptr_t>(node, 0x5c), i * field<u32>(node, 0x6c)));
                    }
                }
            }
        }

        /// How far the player has steered the map cursor in this step, 0 for everything else that stands at `place`.
        f32 steered(const Place& place) {
            uintptr_t cursor = *mapCursor;
            if (cursor == 0) {
                return 0.0f;
            }
            const Place& now = field<Place>(cursor, 0x100 + field<u32>(cursor, 0x1c0) * 0x10);
            if (place[0] != now[0] || place[2] != now[2]) {
                return 0.0f;
            }
            return std::hypot(field<f32>(cursor, 0x140), field<f32>(cursor, 0x148));
        }

        /// Whether something in the world went to another place, or passed from or to behind the camera. The height does not
        /// count: over a unit the map cursor is at the height of its marker, elsewhere on the ground.
        bool changedPlace(const Element& element, const Element& before) {
            if (!element.place || !before.place) {
                return element.place.has_value() != before.place.has_value();
            }
            const Place& a = *element.place;
            const Place& b = *before.place;
            return std::hypot(a[0] - b[0], a[2] - b[2]) > maxWorldJump + steered(a);
        }

        /// Sets where `element` was a step ago, or leaves it where it is if it has nothing to do with `before`. A sprite can
        /// have parts that jump while others stand still, as the medallion on the bar with the command points does.
        /// What was invisible and is more than half opaque now appears at once, or a Yes/No window comes after its text.
        void connect(Element& element, const Element& before) {
            Matrix from = before.matrix;
            f32 textX = before.textPosition[0] - element.textPosition[0];
            f32 textY = before.textPosition[1] - element.textPosition[1];
            from[12] += textX * from[0] + textY * from[4];
            from[13] += textX * from[1] + textY * from[5];
            bool sameParts = element.vertices.size() == before.vertices.size();
            bool byVertices = element.kind != Kind::text && !element.vertices.empty() && !before.vertices.empty();
            size_t parts = byVertices && sameParts ? (element.vertices.size() + partSize - 1) / partSize : 1;
            std::vector<bool> jumped(parts);
            for (size_t part = 0; part < parts; part++) {
                Corner moved{};
                Corner movedBefore = part < before.moved.size() ? before.moved[part] : Corner{};
                f32 jump = 0.0f;
                for (size_t i = 0; i < moved.size(); i++) {
                    moved[i] = element.matrix[12 + i] - from[12 + i];
                    if (byVertices) {
                        moved[i] += element.vertices[part * partSize].corner[i] - before.vertices[part * partSize].corner[i];
                    }
                    jump = (std::max)(jump, (std::min)(std::abs(moved[i]), std::abs(moved[i] - movedBefore[i])));
                }
                element.moved.push_back(moved);
                jumped[part] = !element.place && jump > maxJump;
            }
            if (changedPlace(element, before) || std::ranges::find(jumped, false) == jumped.end()) {
                return;
            }
            element.matrixBefore = from;
            for (size_t i = 0; sameParts && i < element.vertices.size(); i++) {
                if (parts == 1 || !jumped[i / partSize]) {
                    element.verticesBefore[i] = before.vertices[i];
                    if (before.vertices[i].color[3] == 0 && element.vertices[i].color[3] > 127) {
                        element.verticesBefore[i].color = element.vertices[i].color;
                    }
                }
            }
        }

        void capture() {
            for (auto& [key, element] : walked) {
                element.matrixBefore = element.matrix = field<Matrix>(element.item, 0);
                forEachVertex(element, [&](Vertex& vertex) { element.vertices.push_back(vertex); });
                element.verticesBefore = element.vertices;
                if (auto place = places.find(key.first); place != places.end()) {
                    element.place = place->second;
                }
                if (auto before = drawn.find(key); before != drawn.end()) {
                    connect(element, before->second);
                }
                else if (element.kind == Kind::fade && !drawn.empty()) {
                    // The game does not draw a clear fade. One that begins opaque has to hide everything at once.
                    for (Vertex& vertex : element.verticesBefore) {
                        vertex.color[3] = vertex.color[3] == 255 ? 255 : 0;
                    }
                }
            }
            drawn = std::move(walked);
            walked.clear();
            places.clear();
        }

        /// Writes each element as it was `back` steps before the last one, from 0 to 1.
        void write(f32 back) {
            for (auto& [key, element] : drawn) {
                for (size_t i = 0; i < element.matrix.size(); i++) {
                    field<Matrix>(element.item, 0)[i] = element.matrix[i] + back * (element.matrixBefore[i] - element.matrix[i]);
                }
                size_t n = 0;
                forEachVertex(element, [&](Vertex& vertex) {
                    const Vertex& last = element.vertices[n];
                    const Vertex& before = element.verticesBefore[n];
                    for (size_t i = 0; i < last.corner.size() && element.kind != Kind::text; i++) {
                        vertex.corner[i] = last.corner[i] + back * (before.corner[i] - last.corner[i]);
                    }
                    for (size_t i = 0; i < last.color.size(); i++) {
                        vertex.color[i] = static_cast<u8>(last.color[i] + back * (before.color[i] - last.color[i]) + 0.5f);
                    }
                    n++;
                });
            }
        }

        /**
         * @brief Finds the places where the game adds a sprite, a texture, a text or lines to a draw list.
         *
         * @details
         * The HUD is computed once per step. A unit marker is projected with the camera of its step, so between two
         * steps it would stand still while the camera turns: it would shake on the unit it belongs to.
         *
         * The mouse can move the cursor of the command map as far as it likes in one step. `FUN_00512ce0` adds what the player
         * steers (`+0x140`, 0 if nothing) to its place (`+0x100`, one for each zoom level, the current one is at `+0x1c0`). A
         * jump to another unit by a button is not steered.
         *
         * How was this found?
         * Nearly all HUD parts are drawn by one of three functions, which copy the matrix on top of the canvas's matrix stack
         * into a new entry of the draw list:
         * - `FUN_0080a400`, sprites (`HyObject2D`, in EDI). The hook is at `0x0080a513`.
         * - `FUN_0082ebd0`, textures such as portraits (four vertices, in EBP). The hook is at `0x0082ec60`.
         * - `FUN_00413240`, text (`GnuText`, at `[ebp+8]`). The hook is at `0x004132ee`, behind the call that adds the entry.
         * At the first two EAX is the new entry. The third one's is the last entry of the current canvas.
         *
         * The lines of sight on the command map (`SlgScoutDirection2D`, in EBX) are drawn by `FUN_0047a840`. It projects both
         * ends of a line, the selected unit's at `+0x90`, into vertices. The hook is at `0x0047ad20`, behind the call that
         * adds the entry.
         *
         * The fade of the whole screen is a rectangle that `FUN_00616df0` adds to the list. The hook is at `0x00616f2a`,
         * behind the call that does it, with the canvas in ESI.
         *
         * With `showEnemyRanges`, `FUN_004eaa80` draws the areas of all enemies as one such entry. The hook is at `0x004eab2d`,
         * behind the call that adds it. The areas stand still in the world, so all their moves are those of the camera.
         *
         * `FUN_0058d1b0` projects unit markers and small HP bars (EBX). The hook at `0x0058d22f` is at its end: the place in
         * the world is at `+0xc0`, the result at `+0x80`, the sprite at `+0x9c`. Behind the camera the result is (0, 0).
         *
         * Why it works:
         * The object is the same in every step, so it tells which entries belong together. Drawing reads the matrix at entry
         * `+0` and the vertices of the nodes at record `+0x1c`, which are copies made for this one entry. The record of a
         * text or of lines (`FUN_0080f2b0`) has lists of nodes, the first at `+0x04` and the next at list `+0x24`. Panels
         * slide by an animation that moves the vertices, markers and icons by their matrix. A text has its position
         * (`GnuText+0x24`) in its vertices, so its matrix is moved by the difference and the vertices stay. All of this is in
         * the HUD's own units before the centred 16:9 box is applied, so it is the same at any aspect ratio. The colour of a
         * vertex is at `+0x0c` and is blended too, so panels, texts and the screen fade evenly. Pictures are not blended: a
         * number changes at once.
         *
         * A few textures are drawn from vertices on the stack or from a constant, so only their order tells them apart.
         * If one goes, the next one slides to its place within a step.
         *
         * A released `HyObject2D` is freed at the end of the step (`FUN_007f1ea0`), after a step in which it was not
         * drawn, so a new one at the same address starts without a history. A text is freed at once, and the next subtitle
         * often gets the same address. `FUN_00412850`, the destructor of `GnuText`, is hooked at `0x00412871` to forget it.
         */
        void installHooks() {
            uintptr_t sprite = find("89 B0 84 00 00 00    8B 14 8D ?? ?? ?? ??    09 90 88 00 00 00    5E");
            uintptr_t texture = find("89 B0 84 00 00 00    8B 14 BD ?? ?? ?? ??    0B 90 88 00 00 00    57    89 90 88 00 00 00    B9 03");
            uintptr_t text = find("83 C4 04    6A 03    E8 ?? ?? ?? ??    83 C4 04    33 F6    BF 28 40 00 00");
            uintptr_t lines = find("83 C4 04    6A 03    E8 ?? ?? ?? ??    8B 44 24 60    83 C4 04    33 D2");
            uintptr_t fade = find("8D 45 A0    6A 07    50    E8 ?? ?? ?? ??    8B 86 E0 01 00 00") + 0x0b;
            uintptr_t project = find("D9 9B 84 00 00 00    5B    8B E5    5D    C3") + 0x06;
            uintptr_t textEnd = find("8B 7D 08    C7 07 ?? ?? ?? ??    33 D2") + 0x03;
            // The call before `text` starts with `push ebx; push ebp; mov ebp, [esp+0xc]; push edi; mov edi, [currentCanvas]`.
            currentCanvas = *reinterpret_cast<uintptr_t**>(Utils::resolveRelative(text - 0x05, 1, 5) + 0x09);

            mapCursor = field<uintptr_t*>(find("8B 0D ?? ?? ?? ??    83 FA 02    75 19    8B 15"), 0x02);

            hook(sprite, [](SafetyHookContext& ctx) {
                add(ctx.edi, { .item = ctx.eax });
            });
            hook(texture, [](SafetyHookContext& ctx) {
                add(ctx.ebp, { .item = ctx.eax });
            });
            hook(text, [](SafetyHookContext& ctx) {
                if (ctx.eax != 0) {
                    uintptr_t object = field<uintptr_t>(ctx.ebp, 0x08);
                    add(object, { .item = lastItem(), .kind = Kind::text, .textPosition = field<Corner>(object, 0x24) });
                }
            });
            hook(lines, [](SafetyHookContext& ctx) {
                if (ctx.eax != 0) {
                    add(ctx.ebx, { .item = lastItem(), .kind = Kind::lines, .place = field<Place>(ctx.ebx, 0x90) });
                }
            });
            if (blendEnemyRanges) {
                hook(find("83 C4 04    6A 04    E8 ?? ?? ?? ??    8B 35 ?? ?? ?? ??    33 FF"), [](SafetyHookContext& ctx) {
                    if (ctx.eax != 0) {
                        add(reinterpret_cast<uintptr_t>(currentCanvas), { .item = lastItem(), .kind = Kind::lines, .place = Place{} });
                    }
                });
            }
            hook(fade, [](SafetyHookContext& ctx) {
                if (ctx.eax != 0) {
                    add(ctx.esi, { .item = lastItem(), .kind = Kind::fade });
                }
            });
            hook(project, [](SafetyHookContext& ctx) {
                if (field<f32>(ctx.ebx, 0x84) != 0.0f) {
                    places[field<uintptr_t>(ctx.ebx, 0x9c)] = field<Place>(ctx.ebx, 0xc0);
                }
            });
            hook(textEnd, [](SafetyHookContext& ctx) {
                drawn.erase(drawn.lower_bound({ ctx.edi, 0 }), drawn.upper_bound({ ctx.edi, UINT_MAX }));
            });
        }
    }

    const Channel hudChannel {
        .install = installHooks,
        .capture = capture,
        .open = [](f32 alpha, bool cut) { write(cut ? 0.0f : 1.0f - alpha); },
        .close = [] { write(0.0f); },
        .forget = [] {
            walked.clear();
            drawn.clear();
            places.clear();
        },
    };
}

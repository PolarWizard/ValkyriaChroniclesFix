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
 * @file interp_effects.cpp
 * @brief Draws effects, scrolling textures, water, trees and grass between the last two logic steps.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <tuple>
#include <vector>

#include "fixed_step.hpp"

namespace FixedStep
{
    namespace
    {
        /// A time that a shader reads and that grows by a constant in each step.
        struct Clock {
            uintptr_t* owner = nullptr; ///< Where the game keeps the object with the time.
            uintptr_t offset;
            uintptr_t object = 0;
            f32 before = 0.0f;
            f32 last = 0.0f;
        };
        std::array<Clock, 3> clocks { {
            { .offset = 0x560 },    // water
            { .offset = 0x0d4 },    // trees
            { .offset = 0x2e0 },    // grass
        } };

        /// Three values of a particle that change when another one takes its place.
        using Identity = std::array<u32, 3>;

        enum class Kind : u32 { matrix, vertices, scroll };

        /// Kind, effect or model, number within the effect, particle.
        using Key = std::tuple<Kind, u32, u32, uintptr_t>;

        /// Data in the draw lists that is blended. The same key in the step before is the same thing.
        struct Piece {
            Key key;
            u8* live;                       ///< Where the game reads it.
            u32 size;
            u32 stride;                     ///< Bytes per vertex.
            size_t offset;                  ///< Its copy in `Step::bytes`.
            Identity drawn;                 ///< The particle when it was drawn.
            Identity recorded;              ///< The particle at the end of the step.
            const u8* before = nullptr;     ///< Its copy in the step before, null if it is new.
        };

        struct Step {
            std::vector<Piece> pieces;
            std::vector<u8> bytes;
        };
        Step last;
        Step before;

        /// A particle in the order the four vertices of each are written.
        struct Quad {
            uintptr_t particle;
            uintptr_t identity;     ///< Offset of its [`Identity`].
            Identity drawn;
        };

        /// Vertices that an effect has added to the draw lists.
        struct Node {
            uintptr_t address;
            u32 effect;
            uintptr_t item;
            size_t quadEnd;         ///< Its particles end here in `quads`.
        };
        std::vector<Quad> quads;
        std::vector<Node> nodes;
        u32 effect = 0;             ///< The effect being drawn, 0 for none.
        u32 effectCount = 0;
        uintptr_t* currentCanvas = nullptr;     ///< `0x01a7eed8`

        std::mutex animatedLock;                ///< Effects are updated on worker threads too.
        std::vector<u32> animated;              ///< Models whose texture offset picks a picture, by record `+0xfc`.

        /// Numbers an effect when it is first drawn. Its address will not do, the next effect gets the same one.
        void beginEffect(uintptr_t leaf) {
            u32& number = field<u32>(leaf, 0x114);
            if (number == 0) {
                number = ++effectCount;
            }
            effect = number;
        }

        void addQuad(uintptr_t particle, uintptr_t identity) {
            quads.push_back({ particle, identity, field<Identity>(particle, identity) });
        }

        /// The particle is the second argument of the function that draws it. Its position identifies it.
        template <uintptr_t position>
        void drawParticle(SafetyHookContext& ctx) {
            addQuad(field<uintptr_t>(ctx.esp, 8), position);
        }

        /// A particle system (ESI) writes the vertices of a particle (EDI). It can run on a worker thread.
        void emitParticle(SafetyHookContext& ctx) {
            if (field<u32>(ctx.esi, 0x0c) == 0) {
                for (u32 i = 0; i < field<u32>(ctx.esi, 0x04); i++) {
                    field<u32>(field<uintptr_t>(ctx.esi, 0x00) + i * 0x60, 0x0c) = 0;
                }
            }
            field<u32>(ctx.edi, 0x0c) = 1;
        }

        /// A particle system is drawn. One without vertices still has the marks of the last time.
        void drawSystem(SafetyHookContext& ctx) {
            uintptr_t system = field<uintptr_t>(ctx.esp, 4);
            u32 count = field<u32>(system, 0x0c) != 0 ? field<u32>(system, 0x04) : 0;
            for (u32 i = 0; i < count; i++) {
                uintptr_t particle = field<uintptr_t>(system, 0x00) + i * 0x60;
                if (field<u32>(particle, 0x0c) != 0) {
                    addQuad(particle, 0x40);
                }
            }
        }

        /// An effect sets the offset of its model's texture to a picture of an animation.
        void animateTexture(uintptr_t leaf) {
            uintptr_t model = field<uintptr_t>(field<uintptr_t>(leaf, 0x24), 0x08);
            std::scoped_lock lock(animatedLock);
            animated.push_back(field<u32>(model, 0x16c));
        }

        /// Vertices were added to the draw lists (EAX), for the item added last.
        void addNode(SafetyHookContext& ctx) {
            if (effect != 0) {
                uintptr_t canvas = *currentCanvas;
                uintptr_t item = field<uintptr_t>(canvas, 0x1f4) + (field<u32>(canvas, 0x1fc) - 1) * 0xa0;
                nodes.push_back({ ctx.eax, effect, item, quads.size() });
            }
        }

        void record(Key key, uintptr_t address, u32 size, u32 stride = 0, Identity drawn = {}, Identity recorded = {}) {
            u8* live = reinterpret_cast<u8*>(address);
            last.pieces.push_back({ key, live, size, stride, last.bytes.size(), drawn, recorded });
            last.bytes.insert(last.bytes.end(), live, live + size);
        }

        void recordEffects() {
            uintptr_t item = 0;
            u32 lastEffect = 0;
            u32 number = 0;
            size_t quad = 0;
            for (const Node& node : nodes) {
                number = node.effect == lastEffect ? number + 1 : 0;
                lastEffect = node.effect;
                if (node.item != item) {
                    item = node.item;
                    record({ Kind::matrix, node.effect, number * 2, 0 }, item, 0x40);
                }
                if (field<u32>(node.address, 0x70) == 1) {
                    record({ Kind::matrix, node.effect, number * 2 + 1, 0 }, node.address, 0x40);
                }
                uintptr_t vertices = field<uintptr_t>(node.address, 0x5c);
                u32 count = field<u32>(node.address, 0x60);
                u32 stride = field<u32>(node.address, 0x6c);
                if (quad == node.quadEnd && stride != 0x20) {   // 0x20: particles that are not known
                    record({ Kind::vertices, node.effect, number, 0 }, vertices, count * stride, stride);
                }
                if ((node.quadEnd - quad) * 4 != count) {
                    quad = node.quadEnd;
                }
                for (; quad < node.quadEnd; quad++) {
                    const Quad& q = quads[quad];
                    record({ Kind::vertices, node.effect, number, q.particle }, vertices, 4 * stride, stride,
                        q.drawn, field<Identity>(q.particle, q.identity));
                    vertices += 4 * stride;
                }
            }
            nodes.clear();
            quads.clear();
        }

        void recordScrolling() {
            std::scoped_lock lock(animatedLock);
            std::ranges::sort(animated);
            forEachItem([](uintptr_t, uintptr_t item) {
                if (field<uintptr_t>(item, 0x94) == 0) {
                    return;
                }
                for (uintptr_t part = field<uintptr_t>(item, 0x84); part != 0; part = field<uintptr_t>(part, 0xe4)) {
                    const auto& scroll = field<std::array<f32, 8>>(part, 0x34);
                    u32 model = field<u32>(part, 0xfc);
                    if (std::ranges::any_of(scroll, [](f32 value) { return value != 0.0f; }) &&
                        !std::ranges::binary_search(animated, model)) {
                        record({ Kind::scroll, model, 0, 0 }, part + 0x34, sizeof(scroll));
                    }
                }
            });
            animated.clear();
        }

        void capture() {
            for (Clock& clock : clocks) {
                uintptr_t object = *clock.owner;
                f32 value = object != 0 ? field<f32>(object, clock.offset) : 0.0f;
                // A clock that starts again has no step before.
                clock.before = object == clock.object ? (std::min)(clock.last, value) : value;
                clock.object = object;
                clock.last = value;
            }

            std::swap(before, last);
            last.pieces.clear();
            last.bytes.clear();
            recordEffects();
            recordScrolling();
            std::ranges::sort(last.pieces, {}, &Piece::key);
            for (Piece& piece : last.pieces) {
                auto old = std::ranges::lower_bound(before.pieces, piece.key, {}, &Piece::key);
                if (old != before.pieces.end() && old->key == piece.key && old->size == piece.size &&
                    old->stride == piece.stride && old->recorded == piece.drawn) {
                    piece.before = before.bytes.data() + old->offset;
                }
            }
        }

        void blendFloats(u8* out, const u8* from, const u8* to, size_t count, f32 alpha) {
            for (size_t i = 0; i < count; i++) {
                f32 a = reinterpret_cast<const f32*>(from)[i];
                f32 b = reinterpret_cast<const f32*>(to)[i];
                reinterpret_cast<f32*>(out)[i] = a + (b - a) * alpha;
            }
        }

        /// Some scrolling textures start again at 0 or 1, where they look the same: takes the shorter way there.
        void blendScroll(u8* out, const u8* from, const u8* to, f32 alpha) {
            for (size_t i = 0; i < 8; i++) {
                f32 b = reinterpret_cast<const f32*>(to)[i];
                f32 move = b - reinterpret_cast<const f32*>(from)[i];
                reinterpret_cast<f32*>(out)[i] = b - (move - std::round(move)) * (1.0f - alpha);
            }
        }

        /// Blends the elements, then gives the axes their length back, which they lose while turning.
        void blendMatrix(u8* out, const u8* from, const u8* to, f32 alpha) {
            auto axisLength = [](const u8* matrix, size_t axis) {
                const f32* v = reinterpret_cast<const f32*>(matrix) + axis * 4;
                return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            };
            blendFloats(out, from, to, 16, alpha);
            for (size_t axis = 0; axis < 3; axis++) {
                f32 length = axisLength(out, axis);
                f32 scale = length > 0.0f ? std::lerp(axisLength(from, axis), axisLength(to, axis), alpha) / length : 1.0f;
                for (size_t i = 0; i < 3; i++) {
                    reinterpret_cast<f32*>(out)[axis * 4 + i] *= scale;
                }
            }
        }

        /// Position, colour, texture position, which can be a frame of an animation and is not blended, and the rest.
        void blendVertex(u8* out, const u8* from, const u8* to, u32 stride, f32 alpha) {
            blendFloats(out, from, to, 3, alpha);
            for (size_t i = 0x0c; i < 0x10; i++) {
                out[i] = static_cast<u8>(from[i] + (to[i] - from[i]) * alpha + 0.5f);
            }
            blendFloats(out + 0x18, from + 0x18, to + 0x18, stride > 0x18 ? (stride - 0x18) / 4 : 0, alpha);
        }

        void open(f32 alpha, bool cut) {
            for (const Clock& clock : clocks) {
                if (clock.object != 0) {
                    field<f32>(clock.object, clock.offset) = std::lerp(clock.before, clock.last, alpha);
                }
            }
            alpha = cut ? 1.0f : alpha;     // sprites are turned towards the camera when they are recorded
            for (const Piece& piece : last.pieces) {
                if (piece.before == nullptr) {
                    continue;
                }
                const u8* now = last.bytes.data() + piece.offset;
                switch (std::get<Kind>(piece.key)) {
                case Kind::matrix:
                    blendMatrix(piece.live, piece.before, now, alpha);
                    break;
                case Kind::vertices:
                    for (u32 i = 0; i < piece.size; i += piece.stride) {
                        blendVertex(piece.live + i, piece.before + i, now + i, piece.stride, alpha);
                    }
                    break;
                case Kind::scroll:
                    blendScroll(piece.live, piece.before, now, alpha);
                    break;
                }
            }
        }

        void close() {
            for (const Clock& clock : clocks) {
                if (clock.object != 0) {
                    field<f32>(clock.object, clock.offset) = clock.last;
                }
            }
            for (const Piece& piece : last.pieces) {
                if (piece.before != nullptr) {
                    std::memcpy(piece.live, last.bytes.data() + piece.offset, piece.size);
                }
            }
        }

        void forget() {
            for (Clock& clock : clocks) {
                clock.object = 0;
            }
            last = {};
            nodes.clear();
            quads.clear();
            std::scoped_lock lock(animatedLock);
            animated.clear();
        }

        /**
         * @brief Finds the clocks and hooks what tells one effect and one particle from another.
         *
         * @details
         * Three kinds of motion are blended:
         * - Clocks: water `[0x01994458]+0x560`, trees `[0x01b833cc]+0xd4`, grass `[0x01b84088]+0x2e0`. Shaders get them
         *   while drawing.
         * - Texture offsets of models, such as skies and flowing surfaces.
         * - Effects: smoke, fire, explosions, tracers, sparks. Matrices, positions, sizes and colours.
         *
         * Effects whose quads belong to unknown particles are drawn as the last step left them. So are the fades of
         * whole models, and which picture of a texture animation is shown, by particles and by models.
         *
         * How was this found?
         * The clocks are the operands of the code that gives them to the shaders or advances them (`0x005cf73f`,
         * `0x0042ee23`, `0x006dbda8`). The tasks for skies (`FUN_00550a90`) and scrolling textures (`FUN_00553200`) add
         * constants to the offsets of a model. `FUN_00812300` copies those to `+0x34` (U) and `+0x44` (V) of the record
         * in the draw lists. The record's `+0xfc` is a buffer that each model has for itself. Two kinds of effects put a
         * picture of a texture animation there instead. They are hooked at `0x00702d62` (`_abmTexturePatternAnimation`,
         * leaf in EAX) and `0x006fb3de` (`_abmTexturePatternAnimationEasy`, leaf in ECX).
         *
         * An effect is a tree, and what is drawn is its leaves (`0x120` bytes, made by `FUN_006ebf20`). The hooks:
         * - `0x006ebfc9`, in the constructor (ESI). The leaf's `+0x114` is not used by the game and holds its number.
         * - `FUN_006ed1f0` draws a leaf, `0x006ef427` a leaf that is a sprite (EBX), `0x006e91f0` ends the whole tree.
         * - `0x007f5de1`, where vertices are added to the draw lists: matrix at `+0` if `+0x70` is 1, vertices at `+0x5c`,
         *   their count at `+0x60`, their size at `+0x6c`. A vertex is position, colour, texture position, and for
         *   particles the distance of the corner from the position.
         * - `FUN_006fe380`, `FUN_00701580`, `FUN_007085f0` draw one particle, then move it. `0x00437f60` draws one of a
         *   flame thrower (ESI).
         * - `0x007e9667`, where a particle system (`FUN_007e93f0`) writes a particle, and `FUN_0082eac0`, which draws the
         *   system. Particles at `+0`, their number at `+4`, vertices at `+8`, the number written at `+0xc`. The
         *   particle's `+0x0c` is only set when it is born and never read. It marks the ones written.
         *
         * Why it works:
         * The lists hold finished data in world space that drawing only reads, so the blended values can be written
         * there for a frame and taken back after it.
         *
         * Particles die and new ones take their place in memory, which must not be blended. A particle moves only when
         * it is drawn, so the position it is drawn at is, to the bit, the one the step before left. The other two kinds
         * have values that only change at their birth: the random acceleration of a flame (`+0x20`), and the number of
         * the life that a system's particle is in (`+0x40`).
         *
         * Trees sway while they are drawn, by their clock. Whether a gust starts is a matter of luck in each frame, at
         * `0x00434a0b`: a random number below 10/60 of the time since the last frame. The game's random numbers have 32768
         * values, too few for the short time at high frame rates: at 600 FPS there were twice as many gusts. A second
         * random number for the digits behind them (`[esp+0x38]`, 0 to 1) gives as many at every frame rate.
         */
        void installHooks() {
            auto operand = [](uintptr_t address) { return *reinterpret_cast<uintptr_t**>(address); };
            clocks[0].owner = operand(find("D9 41 34    A1 ?? ?? ?? ??    D9 98 D4 03 00 00    C2 08 00") + 0x04);
            clocks[1].owner = operand(find("85 F6    74 20    A1 ?? ?? ?? ??    D9 80 88 00 00 00") + 0x05);
            clocks[2].owner = operand(find("A1 ?? ?? ?? ??    8B 0D ?? ?? ?? ??    89 96 64 03 00 00    D9 98 E4 02 00 00") + 0x01);

            uintptr_t drawLeaf = find("55    8B EC    83 E4 F0    83 EC 74    53    8B 5D 08    F7 43 04 00 00 00 48");
            currentCanvas = operand(drawLeaf + 0x26);
            hook(find("C7 86 10 01 00 00 04 00 00 00    89 BE F4 00 00 00"), [](SafetyHookContext& ctx) {
                field<u32>(ctx.esi, 0x114) = 0;
            });
            hook(drawLeaf, [](SafetyHookContext& ctx) { beginEffect(field<uintptr_t>(ctx.esp, 4)); });
            hook(find("8B 1C C7    8B B3 C0 00 00 00    83 7E 74 00") + 0x03, [](SafetyHookContext& ctx) { beginEffect(ctx.ebx); });
            hook(find("C7 83 30 01 00 00 00 00 00 00    5F    5E    5B    8B E5    5D    C2 04 00"), [](SafetyHookContext&) { effect = 0; });
            hook(find("89 50 64    89 48 6C    85 F6    74 15    8B F8") + 0x03, addNode);

            hook(find("55    8B EC    83 E4 F0    8B 4D 08    D9 EE    8B 51 30    D9 E8    D9 45 10    83 EC 34    53"), drawParticle<0x20>);
            hook(find("55    8B EC    83 E4 F0    8B 4D 08    D9 EE    8B 51 30    D9 E8    D9 45 10    83 EC 34    83 BA"), drawParticle<0x20>);
            hook(find("55    8B EC    83 E4 F0    8B 55 08    D9 EE    8B 4A 30    D9 E8    D9 45 10    81 EC E4 00 00 00"), drawParticle<0x40>);
            hook(find("D9 46 04    D9 5C 24 04    D9 06    D9 1C 24    E8 ?? ?? ?? ??    8B 5D C8") + 0x0c, [](SafetyHookContext& ctx) {
                addQuad(ctx.esi, 0x20);
            });
            hook(find("89 53 0C    C7 43 2C 00 00 00 00    FF 46 0C    EB 06") + 0x03, emitParticle);
            hook(find("8B 15 ?? ?? ?? ??    53    8B 5C 24 08    57    33 FF    3B DF    75 05"), drawSystem);
            hook(find("8B 40 24    D9 46 48    8B 10    83 EC 08    D9 5C 24 04    8B C8    D9 46 44"), [](SafetyHookContext& ctx) {
                animateTexture(ctx.eax);
            });
            hook(find("D9 40 54    8B 49 24    8B 11    83 EC 08"), [](SafetyHookContext& ctx) { animateTexture(ctx.ecx); });
            hook(find("D9 44 24 38    D9 46 74    DC 35 ?? ?? ?? ??    D8 8E 00 01 00 00"), [](SafetyHookContext& ctx) {
                field<f32>(ctx.esp, 0x38) += static_cast<f32>(std::rand()) / RAND_MAX / RAND_MAX;
            });
        }
    }

    const Channel effectChannel {
        .install = installHooks,
        .capture = capture,
        .open = open,
        .close = close,
        .forget = forget,
    };
}

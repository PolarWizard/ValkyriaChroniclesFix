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
 * @file interp_models.cpp
 * @brief Draws the models between the last two logic steps.
 */

#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include "fixed_step.hpp"

using namespace DirectX;

namespace FixedStep
{
    namespace
    {
        /**
         * @brief Units per step, 60 m/s. A model that gets that fast in one step has jumped.
         *
         * @details
         * Parts of a rifle that swings back from aiming reach 13. Each part is a model of its own and decides for itself, so
         * with a lower limit the muzzle would leave the rifle. Units that a talk scene puts elsewhere move by as little as
         * 7, but there the camera cuts.
         */
        constexpr f32 maxMove = 600.0f / stepsPerSecond;

        uintptr_t modelItem = 0;    ///< `FUN_007e3270`, the draw callback of every item that is a model.

        /// Where the bones of a model are, relative to the model. Bone 0 is the root.
        struct Pose {
            u32 count;
            XMMATRIX* bones;
            u16* flags;
        };

        /// One record of a model item. Parts with bones of their own have further records in the same item.
        struct Model {
            u64 id;             ///< The canvas and the buffer for the finished bones, which each object has for itself.
            uintptr_t mesh;
            uintptr_t item;
            uintptr_t record;
            Pose* pose;         ///< The game's own pose.
            u32 count;          ///< Bones.
            size_t first;       ///< Its first bone in `Step::bones`, `from` and `drawn`.
            XMMATRIX world;
            XMVECTOR move;      ///< How far the bone that moved least went in the last step.
            Pose blended;       ///< What the game gets instead of `pose`. No bones: the last step is drawn as it is.
            bool newPose;       ///< Another animation started without a transition.
        };

        struct Step {
            std::vector<Model> models;
            std::vector<XMMATRIX> bones;
        };
        Step last;
        Step before;
        std::multimap<u64, const Model*> known;         ///< `before.models` by id. A model can be drawn twice in a step.
        std::vector<XMMATRIX> from;                     ///< The bones of `before`, relative to the models of `last`.
        std::vector<XMMATRIX> drawn;                    ///< The blended bones.

        /**
         * @brief Prepares a model for blending, unless it stands still or has jumped.
         *
         * @details
         * The world matrix stays the one of the last step, and the old bones are brought into its space. So every bone
         * moves on a straight line in the world. Blending the world matrix and the bones each on its own would go wrong
         * when the game moves a turn from one to the other, as at the end of a turning animation.
         */
        void prepare(Model& model, const Model& old) {
            const XMMATRIX* bones = &last.bones[model.first];
            const XMMATRIX* oldBones = &before.bones[old.first];
            bool sameWorld = std::memcmp(&model.world, &old.world, sizeof(XMMATRIX)) == 0;
            if (sameWorld && std::memcmp(bones, oldBones, model.count * sizeof(XMMATRIX)) == 0) {
                return;
            }
            // Relative to the model's position: far from the origin the product would lose precision.
            XMMATRIX world = model.world;
            XMMATRIX oldWorld = old.world;
            oldWorld.r[3] = XMVectorSetW(oldWorld.r[3] - world.r[3], 1.0f);
            world.r[3] = g_XMIdentityR3;
            XMVECTOR determinant;
            XMMATRIX change = oldWorld * XMMatrixInverse(&determinant, world);
            if (XMVectorGetX(determinant) == 0.0f) {
                return;
            }

            f32 least = INFINITY;
            u32 turnedBones = 0;
            for (u32 i = 0; i < model.count; i++) {
                XMMATRIX bone = sameWorld ? oldBones[i] : oldBones[i] * change;
                XMVECTOR move = XMVector3TransformNormal(bones[i].r[3] - bone.r[3], world);
                if (f32 distance = XMVectorGetX(XMVector3Length(move)); distance < least) {
                    least = distance;
                    model.move = move;
                }
                bool turned = false;    // by more than 90 degrees
                for (int axis = 0; axis < 3; axis++) {
                    turned |= XMVectorGetX(XMVector3Dot(bone.r[axis], bones[i].r[axis])) < 0.0f;
                }
                if (turned) {
                    if (i == 0 && model.count > 1) {
                        return;
                    }
                    turnedBones++;
                    // Spinning debris: the way there is not known, but the position still is.
                    bone = { bones[i].r[0], bones[i].r[1], bones[i].r[2], bone.r[3] };
                }
                from[model.first + i] = bone;
            }
            // As in the portrait of a potential's cut-in: 21% to 51% of the bones turned that far in the logs, and at most
            // 11% in a movement. In between, the limbs would fold. A soldier who is hit again can count as well.
            if (turnedBones > 1 && turnedBones * 7 > model.count) {
                model.newPose = true;
                return;
            }
            // A shell keeps its speed. A move that has nothing to do with the one before is a jump.
            if (least > maxMove && XMVectorGetX(XMVector3Length(model.move - old.move)) > least / 2) {
                return;
            }
            model.blended = { model.count, &drawn[model.first], model.pose->flags };
        }

        void capture() {
            std::swap(last, before);
            last.models.clear();
            last.bones.clear();
            forEachItem([](uintptr_t canvas, uintptr_t item) {
                if (field<uintptr_t>(item, 0x94) != modelItem) {
                    return;
                }
                for (uintptr_t record = field<uintptr_t>(item, 0x84); record != 0; record = field<uintptr_t>(record, 0xe4)) {
                    Pose* pose = field<Pose*>(record, 0xf8);
                    if (pose == nullptr) {
                        continue;
                    }
                    last.models.push_back({
                        .id = static_cast<u64>(canvas) << 32 | field<u32>(record, 0xfc),
                        .mesh = field<uintptr_t>(record, 0x08),
                        .item = item,
                        .record = record,
                        .pose = pose,
                        .count = pose->count,
                        .first = last.bones.size(),
                        .world = field<XMMATRIX>(item, 0),
                    });
                    last.bones.insert(last.bones.end(), pose->bones, pose->bones + pose->count);
                }
            });

            from.resize(last.bones.size());
            drawn.resize(last.bones.size());
            known.clear();
            for (const Model& model : before.models) {
                known.emplace(model.id, &model);
            }
            for (Model& model : last.models) {
                auto entry = known.lower_bound(model.id);   // the first one that is left
                if (entry == known.end() || entry->first != model.id) {
                    continue;
                }
                const Model& old = *entry->second;
                known.erase(entry);
                if (old.mesh == model.mesh && old.count == model.count) {
                    prepare(model, old);
                }
            }
            // The face has a record of its own and must not stay behind.
            for (const Model& changed : last.models) {
                if (!changed.newPose) {
                    continue;
                }
                for (Model& model : last.models) {
                    if (model.item == changed.item) {
                        model.blended = {};
                    }
                }
            }
        }

        void open(f32 alpha, bool cut) {
            if (cut) {
                return;
            }
            for (const Model& model : last.models) {
                if (model.blended.bones == nullptr) {
                    continue;
                }
                for (size_t i = model.first; i < model.first + model.count; i++) {
                    const XMMATRIX& a = from[i];
                    const XMMATRIX& b = last.bones[i];
                    drawn[i].r[3] = XMVectorLerp(a.r[3], b.r[3], alpha);
                    for (int axis = 0; axis < 3; axis++) {
                        // The straight line between two directions cuts the corner, which would shrink the bone.
                        XMVECTOR length = XMVectorLerp(XMVector3Length(a.r[axis]), XMVector3Length(b.r[axis]), alpha);
                        drawn[i].r[axis] = XMVector3Normalize(XMVectorLerp(a.r[axis], b.r[axis], alpha)) * length;
                    }
                }
                field<const Pose*>(model.record, 0xf8) = &model.blended;
            }
        }

        void close() {
            for (const Model& model : last.models) {
                field<Pose*>(model.record, 0xf8) = model.pose;
            }
        }
    }

    /**
     * @brief Blends every bone of every model.
     *
     * @details
     * All models go through one item type: soldiers, tanks, weapons, houses, debris, and the models in menus. The bones
     * are blended into a copy, and while a frame is drawn the model's record points to the copy. A model is drawn as the
     * last step left it if it is new, if it jumped, turned around or took another pose at once, or if the camera did.
     *
     * How was this found?
     * `FUN_00819540` adds an item to a canvas' draw list and copies the world matrix into it. Its four callers that draw
     * models (`0x00812880`, `0x00812930`, `0x00812a20`, `0x00812a90`) all set the callback `FUN_007e3270` at item `+0x94`
     * and let `FUN_00812470` build the record: mesh at `+0x08`, next record at `+0xe4`, pose at `+0xf8`, buffer for the
     * finished bones at `+0xfc`. The pose pointer itself is no identity, because objects moved by the physics swap
     * between two poses (`FUN_0041a870`).
     *
     * Why it works:
     * When the lists are drawn, the callback multiplies each bone of the pose with the world matrix and the canvas' view
     * matrix (`FUN_007e25a0`, bones at `0x007e2676`, flags at `0x007e25f8`) into the buffer that the shaders read. It
     * does this again for every frame, and only reads the pose.
     */
    const Channel modelChannel {
        .install = [] { modelItem = find("55    8B EC    83 E4 F8    83 EC 0C    53    8B 5D 08    56    57    8B BB 84 00 00 00    D9 47 04"); },
        .capture = capture,
        .open = open,
        .close = close,
        .forget = [] { last.models.clear(); },
    };
}

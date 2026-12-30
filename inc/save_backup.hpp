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
 * @file save_backup.hpp
 * @brief Keeps copies of the player's saves.
 */
#pragma once

/**
 * @brief Copies every save that has no copy yet from `savedata` to `savedata_backup`, and deletes the oldest copies.
 *
 * @details
 * A copy is `savedata_backup/<Steam id>/playdata001_<time of the save in UTC>.dat`, the same bytes as the save. Files
 * that do not have the size of a complete save are left out. Nothing in `savedata` is ever changed, and no folder is made
 * there: without Steam the game only finds its saves when `savedata` holds exactly one folder (`FUN_006e7ff0`).
 *
 * Errors are logged and never reach the game.
 */
void backupSaves();

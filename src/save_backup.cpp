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
 * @file save_backup.cpp
 * @brief Keeps copies of the player's saves.
 */

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <format>
#include <ranges>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "utils.hpp"
#include "save_backup.hpp"

namespace fs = std::filesystem;

namespace
{
    /// The three parts `FUN_006c20e0` writes: the text for the save list, its picture, and the game's state.
    constexpr uintmax_t saveSize = 0x800 + 0x38000 + 0x280000;
    /// Copies kept per Steam id. The game has 20 saves, so the copies that are never deleted always fit.
    constexpr size_t keptCopies = 60;
    /// With less free space than this nothing is copied: the copies must not take the space the next save needs.
    constexpr uintmax_t minFreeSpace = 100 * 1024 * 1024;

    /// The time a file was written, in UTC: local time would name the same save differently in summer and winter.
    std::string writeTime(const fs::path& file) {
        i64 ticks = fs::last_write_time(file).time_since_epoch().count();
        FILETIME fileTime { static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32) };
        SYSTEMTIME t {};
        FileTimeToSystemTime(&fileTime, &t);
        return std::format("{:04}-{:02}-{:02}_{:02}-{:02}-{:02}", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    }

    /// The names of the files in `folder` that match `pattern`.
    std::vector<std::string> list(const fs::path& folder, const char* pattern) {
        std::vector<std::string> names;
        std::regex regex(pattern, std::regex::icase);
        std::error_code ec;
        for (const fs::directory_entry& entry : fs::directory_iterator(folder, ec)) {
            std::wstring wide = entry.path().filename().wstring();
            // Both patterns are plain ASCII, any other character becomes one that does not match.
            std::string name(wide.size(), '?');
            std::ranges::transform(wide, name.begin(), [](wchar_t c) { return c < 0x80 ? static_cast<char>(c) : '?'; });
            if (entry.is_regular_file() && std::regex_match(name, regex)) {
                names.push_back(name);
            }
        }
        return names;
    }

    /// Copies the saves in `folder` to `backup`, both of one Steam id.
    void backupFolder(const fs::path& folder, const fs::path& backup) {
        std::set<std::string> kept;     // Copies that are not deleted, however old they are.
        for (const std::string& save : list(folder, R"(playdata\d+\.dat)")) {
            try {
                fs::path from = folder / save;
                if (fs::file_size(from) != saveSize) {
                    LOG("{} is not a complete save, not copied", save);
                    continue;
                }
                std::string name = std::format("{}_{}.dat", from.stem().string(), writeTime(from));
                kept.insert(name);
                if (fs::exists(backup / name)) {
                    continue;
                }
                if (fs::space(folder).available < minFreeSpace) {
                    spdlog::error("backupSaves : Less than 100 MB free on the disk, {} not copied", save);
                    continue;
                }
                fs::create_directories(backup);
                // The copy gets its name when it is complete, so a crash never leaves half a file that looks like a save.
                fs::copy_file(from, backup / "copy.tmp", fs::copy_options::overwrite_existing);
                fs::rename(backup / "copy.tmp", backup / name);
                LOG("Copied {} to {}", save, name);
            }
            catch (const std::exception& e) {
                spdlog::error("backupSaves : Could not copy {}: {}", save, e.what());
            }
        }

        std::vector<std::string> copies = list(backup, R"(playdata\d+_\d{4}-\d\d-\d\d_\d\d-\d\d-\d\d\.dat)");
        std::ranges::sort(copies, {}, [](const std::string& name) { return name.substr(name.find('_')); });
        size_t count = copies.size();
        // The newest copy of each save stays: if the save itself was cut off by a crash, it is the only good one.
        std::set<std::string> saves;
        for (const std::string& name : copies | std::views::reverse) {
            if (saves.insert(name.substr(0, name.find('_'))).second) {
                kept.insert(name);
            }
        }
        std::erase_if(copies, [&](const std::string& name) { return kept.contains(name); });
        for (size_t i = 0; i < copies.size() && count > keptCopies; i++) {
            std::error_code ec;
            // A copy that another program holds open is left for the next time.
            if (fs::remove(backup / copies[i], ec)) {
                count--;
            }
        }
    }
}

void backupSaves() {
    try {
        WCHAR exe[MAX_PATH] = { 0 };
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        fs::path game = fs::path(exe).parent_path();
        std::error_code ec;
        for (const fs::directory_entry& user : fs::directory_iterator(game / "savedata", ec)) {
            if (user.is_directory()) {
                backupFolder(user.path(), game / "savedata_backup" / user.path().filename());
            }
        }
    }
    catch (const std::exception& e) {
        spdlog::error("backupSaves : {}", e.what());
    }
}

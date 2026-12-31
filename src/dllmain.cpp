/*
 * MIT License
 *
 * Copyright (c) 2024 Dominik Protasewicz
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
 * @file dllmain.cpp
 * @brief Valkyria Chronicles Fix
 *
 * @details
 * Reference build: Steam `Valkyria.exe`, 32-bit, image base `0x00400000`. `FUN_`/`DAT_` names are Ghidra's
 * default labels for that build. Every patch locates its code by signature.
 *
 * How the game sizes its screen:
 * - **Screen struct.** `FUN_00404340` reads the resolution from `system_config.xml` and, on a screen wider
 *   than 16:9, fits a centered 16:9 box inside it. Render targets, `DisplayWidth`/`DisplayHeight`
 *   (`0x01a7fc20`/`0x01a7fc24`) and the UI screen table all derive from that box, and the final composite
 *   draws the frame at the box's offset. [`fixResolution`] widens the box to the full screen.
 * - **3D is Hor+.** The perspective builder (`FUN_0081bb90`) treats the FOV as vertical against
 *   `DisplayHeight`, so a wider frame shows more to the sides with the same vertical view.
 * - **UI screen table.** The static initializer `FUN_00844dc0` builds a HyScreen preset at `0x017542cc`
 *   from the box: viewport, center, 2D offset `(boxW - 1280) / 2` at `+0x44` and 2D scale `boxW / 1280`
 *   at `+0x4c`, `boxH / 720` at `+0x50`. Every HUD and menu is laid out in a virtual 1280x720 space and
 *   mapped to pixels by the 2D ortho of `FUN_0082a100`: `px = W/2 + sx * (x + offx - W/2)`.
 *   [`fixHud`] makes that mapping a centered, undistorted 16:9 box.
 * - **Pixel/virtual conversions.** A few draws compute a position in pixels and convert it to virtual
 *   units by dividing by the 2D scale, assuming `px = x * sx`. With the centered mapping those need the
 *   16:9 offset removed. The other fixes handle them one by one.
 */

// System includes
#include <windows.h>
#include <cfgmgr32.h>
#include <string>
#include <filesystem>
#include <fstream>
#include <format>
#include <cstdint>
#include <cmath>
#include <numbers>
#include <algorithm>
#include <array>
#include <vector>
#include <span>
#include <utility>
#include <bit>
#include <cstring>
#include <d3d9.h>
#include <objidl.h>
namespace Gdiplus {
    // gdiplus.h uses the min and max macros, which this build turns off.
    using std::min;
    using std::max;
}
#include <gdiplus.h>

// Local includes
#include "utils.hpp"
#include "fixed_step.hpp"
#include "save_backup.hpp"
#include "menus_sound.hpp"
#include "battle_options.hpp"
#include "sound_device.hpp"

// Version string
constexpr std::string VERSION = "2.2.0";

// .yml to struct
typedef struct resolution_t {
    i32 width;
    i32 height;
} resolution_t;

typedef struct yml_t {
    std::string name;
    bool masterEnable;
    resolution_t resolution;
    bool borderless;
    i32 cap;            ///< The most frames per second, 0 for no limit.
    bool hud;
    bool dxvk;
    bool skipLogo;
    bool saveBackups;
    i32 enemyTurnSpeed;
    i32 voiceVolume;
    i32 hideHudKey;     ///< 1 to 12 for F1 to F12, 0 for none.
    BattleOptions::Options battle;
} yml_t;

// Globals
namespace {
    Utils::ModuleInfo module(GetModuleHandle(nullptr));

    YAML::Node config;  ///< Loaded by `readYml`, which catches a missing or invalid file.
    yml_t yml{};

    /**
     * @brief The screen the game renders at, recorded by the resolution hook.
     *
     * @details
     * The resolution hook only runs on screens wider than 16:9, so `ultrawide` stays false at 16:9 and
     * narrower, and the ultrawide hooks then leave the game alone.
     */
    struct Screen {
        bool ultrawide = false;
        f32 width = 0.0f;       ///< Back-buffer width W.
        f32 height = 0.0f;      ///< Back-buffer height H.
        f32 width169 = 0.0f;    ///< Width of the centered 16:9 box, H * 16 / 9.
        f32 offset169 = 0.0f;   ///< Left edge of the centered 16:9 box, (W - W169) / 2.
        bool hudCentred = false;    ///< `fixHud` has centered the UI screen table.
    } screen;

    /// The largest texture current GPUs create under D3D9 (`D3DCAPS9::MaxTextureWidth`). The render targets are
    /// `W x W`, so wider screens keep the game's 16:9 box.
    constexpr i32 maxTextureSize = 16384;

    /**
     * @brief The screen struct `FUN_00404340` fills, located through the operands of its own stores.
     *
     * @details
     * `boxH` (`0x01b94830`) is the operand of the hooked `mov [boxH], esi`; the other fields sit at fixed
     * offsets from it: real width and height at -0xC/-0x8, box width at -0x4, the static-init guard at +0x14.
     */
    struct ScreenStruct {
        i32* width = nullptr;
        i32* height = nullptr;
        i32* boxWidth = nullptr;
        i32* boxHeight = nullptr;
        i32* squareWidth = nullptr;   ///< Render-target width `sqW` (+0x04).
        i32* squareHeight = nullptr;  ///< Render-target height `sqH` (+0x08).
        u32* guard = nullptr;
    } screenStruct;

    /**
     * @brief Engine objects located by signature before any hook is installed.
     *
     * @details
     * Several of these operands sit inside the bytes a later mid-hook overwrites, so they are all read once,
     * up front, from the pristine code.
     */
    struct Engine {
        uintptr_t* sceneServer = nullptr;   ///< ShEnvServer singleton (`0x0198a33c`); screen B is at +0x94.
        uintptr_t* currentEnv = nullptr;    ///< Current scene context (`0x01a7eed8`).
        f32* displaySize = nullptr;         ///< DisplayWidth, DisplayHeight (`0x01a7fc20`).
        uintptr_t* movie = nullptr;         ///< VlSimpleMovie instance (`0x01a3ba78`).
        uintptr_t* talkCuts = nullptr;      ///< Talk cut camera manager (`0x01b83ffc`): envs rendered into talk cuts.
        IDirect3DDevice9** device = nullptr;    ///< The game's D3D9 device (`0x01b841d4`).
        uintptr_t* pads = nullptr;          ///< The virtual pads (`0x0198a3b4`): held buttons at +0x48.
        u32* activePad = nullptr;           ///< Which of them is in use (`0x0198a3c4`).
    } engine;

    /// FUN_007f7190: appends a sprite quad to a 2D command, `(cmd, vertices, 4, 4, 0)`.
    using EmitQuadFn = void(__cdecl*)(uintptr_t, void*, i32, i32, i32);
    EmitQuadFn emitQuad = nullptr;

    /// A byte patch whose original bytes were matched by its signature, applied once the mode is known.
    struct BytePatch {
        uintptr_t address = 0;
        std::vector<u8> bytes;
    };
    /// Operand redirections applied once the resolution hook has seen an ultrawide screen (`fixTextLayout`,
    /// `fixTalkPanels`).
    std::vector<BytePatch> widePatches;

    /// A patch that points the 4-byte absolute operand at `address` to `value`.
    BytePatch pointerPatch(uintptr_t address, uintptr_t value) {
        std::vector<u8> bytes(sizeof(value));
        memcpy(bytes.data(), &value, sizeof(value));
        return { address, bytes };
    }

    /// Target of the `fld [DisplayWidth]` operands redirected by `fixTextLayout`; holds W169.
    f32 width169Operand = 0.0f;

    /// UI screen table y scale `boxH / 720`; the x scale `boxW / 1280` is the float right before it.
    f32* uiTableScaleY = nullptr;
    /// The save/load overlay's helper that draws an untextured black pixel quad: (x, y, w, h, z, alpha).
    using DrawBlackQuadFn = void(__stdcall*)(i32, i32, i32, i32, f32, f32);
    DrawBlackQuadFn drawBlackQuad = nullptr;
    /// The overlay's background alpha factor (`0x0174ad24`, 0.95).
    f32* saveLoadAlphaScale = nullptr;
    bool saveLoadBarsHooked = false;
    /// The launcher's "windowed" setting from `system_config.xml` (`0x01b940ac`), 1 for a windowed device.
    i32* windowedSetting = nullptr;
    /// The game's renderer (`0x01b843c0`); +0x80 is 1 while its device is windowed.
    uintptr_t* renderer = nullptr;
    /// FUN_004046f0: adds a main memory copy of a render target to the game's list, `(list, id, target)`.
    using CopyRenderTargetFn = void(__stdcall*)(uintptr_t, uintptr_t, uintptr_t);
    CopyRenderTargetFn copyRenderTarget = nullptr;
    /// SpeedGrass frustum inputs: `aspect * vfov` and `aspect`.
    f32* grassAngle = nullptr;
    f32* grassAspect = nullptr;

    /// What a button of a pad is set to in `input_config.xml`: 5 is a plain button, numbered by `index`.
    struct PadBinding {
        i32 type;
        i32 index;
        i32 direction;
    };
    /// FUN_006de4e0: the binding of `button` (0..23, A is 14) for a DirectInput pad, from the pad settings.
    using PadBindingFn = PadBinding*(__stdcall*)(void*, GUID, i32);
    PadBindingFn padBinding = nullptr;
    void* padSettings = nullptr;    ///< The pads of `input_config.xml` (`0x01b940b4`).

    /// The pictures of one button prompt on one DirectInput pad.
    struct PadPicture {
        u8* dds;    ///< A DDS file: 128 bytes of header, then BGRA pixels. Null without a picture.
        GUID pad;   ///< DirectInput product GUID, the USB vendor and product id are in `Data1`.
        u32 size;
    };

    /// One entry of the game's table of 168 button prompts, 24 buttons in 7 sizes (`0x01750640`).
    struct ButtonPrompt {
        i32 width;
        i32 height;
        i32 button;
        i32 id;
        u32 fixedPictures[6];   ///< Keyboard, second keyboard and Xbox pad: picture and size.
        PadPicture* first;      ///< One picture per DirectInput pad.
        PadPicture* last;
        u32 unused[2];
    };
    static_assert(sizeof(PadPicture) == 0x18 && sizeof(ButtonPrompt) == 0x38);
    ButtonPrompt* buttonPrompts = nullptr;

    /**
     * @brief Reads a 4-byte absolute operand from the instruction bytes of a signature match.
     *
     * @param sig IDA-style signature to scan for.
     * @param operandOffset Offset of the operand from the start of the match.
     * @return T The operand as a pointer, or nullptr if the signature was not found.
     */
    template <typename T>
    T* resolveOperand(std::string sig, uintptr_t operandOffset) {
        uintptr_t addr = Utils::patternScan(module.address, sig);
        return addr != 0 ? *reinterpret_cast<T**>(addr + operandOffset) : nullptr;
    }

    /**
     * @brief The horizontal offset the centered HUD adds to every virtual position.
     *
     * @details
     * Inlined, so that callbacks at sites with live x87 values never call a function returning in ST(0).
     *
     * @return f32 (W - W169) / 2 once `fixHud` has centered the UI table on an ultrawide screen, else 0.
     */
    __forceinline f32 hudOffset() {
        return screen.hudCentred ? screen.offset169 : 0.0f;
    }

    /**
     * @brief Writes a byte patch.
     */
    void applyBytePatch(const BytePatch& patch) {
        DWORD oldProtect;
        LPVOID addr = reinterpret_cast<LPVOID>(patch.address);
        VirtualProtect(addr, patch.bytes.size(), PAGE_EXECUTE_READWRITE, &oldProtect);
        memcpy(addr, patch.bytes.data(), patch.bytes.size());
        VirtualProtect(addr, patch.bytes.size(), oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), addr, patch.bytes.size());
    }

    /**
     * @brief How many pixels one pixel of the original 1280x720 picture covers, for effects sized in pixels.
     *
     * @details
     * Goes by the height, so it is the same for every aspect ratio. At least 1, which leaves lower resolutions alone.
     */
    __forceinline f32 pixelScale() {
        return (std::max)(static_cast<f32>(*screenStruct.boxHeight) / 720.0f, 1.0f);
    }

    /**
     * @brief The pixel x at which a screen's 2D map puts virtual x = 0: `DW/2 + s * (offx - DW/2)`.
     */
    __forceinline f32 originX(uintptr_t scr) {
        f32 dw = engine.displaySize[0];
        return dw / 2.0f + *reinterpret_cast<f32*>(scr + 0x88) * (*reinterpret_cast<f32*>(scr + 0x80) - dw / 2.0f);
    }

    /**
     * @brief The pixel y at which a screen's 2D map puts virtual y = 0.
     */
    __forceinline f32 originY(uintptr_t scr) {
        f32 dh = engine.displaySize[1];
        return dh / 2.0f + *reinterpret_cast<f32*>(scr + 0x8c) * (*reinterpret_cast<f32*>(scr + 0x84) - dh / 2.0f);
    }

    /**
     * @brief Whether the talk system renders an env into a cut.
     *
     * @details
     * `FUN_005d11b0` renders such an env into its cut of the canvas render target after overwriting the env's
     * screen with the cut camera (viewport, zoom, 2D offset 0 and scale 1). Whatever was recorded for that env with
     * the centered map, such as a talk picture overlay converted by `fixEffects2d`, is then drawn with the cut's
     * pixel map instead. The envs are the list `[[0x01b83ffc]+0x64]` (env at +0, cut camera at +8, next at +0x28).
     * Like the game, entries without a camera and the main env (`[[0x0198a33c]+0x80]`) are not cuts. A cut env
     * can share its screen with the main env, so this goes by the env, never the screen.
     */
    __forceinline bool cutEnv(uintptr_t env) {
        uintptr_t cuts = engine.talkCuts != nullptr ? *engine.talkCuts : 0;
        uintptr_t server = engine.sceneServer != nullptr ? *engine.sceneServer : 0;
        if (env == 0 || cuts == 0 || (server != 0 && env == *reinterpret_cast<uintptr_t*>(server + 0x80))) {
            return false;
        }
        for (uintptr_t e = *reinterpret_cast<uintptr_t*>(cuts + 0x64); e != 0; e = *reinterpret_cast<uintptr_t*>(e + 0x28)) {
            if (*reinterpret_cast<uintptr_t*>(e) == env) {
                return *reinterpret_cast<uintptr_t*>(e + 0x08) != 0;
            }
        }
        return false;
    }

    /**
     * @brief Whether a HyScreen scales by `height / 720` on both axes and puts virtual (0, 0) at pixel (`x`, 0).
     */
    __forceinline bool hasMap(uintptr_t scr, f32 height, f32 x) {
        f32 scale = height / 720.0f;
        return std::fabs(*reinterpret_cast<f32*>(scr + 0x88) - scale) < 1e-3f &&
            std::fabs(*reinterpret_cast<f32*>(scr + 0x8c) - scale) < 1e-3f &&
            std::fabs(originX(scr) - x) < 1.0f && std::fabs(originY(scr)) < 1.0f;
    }

    /**
     * @brief Whether a HyScreen carries the centered 16:9 map that `fixHud` gives the UI screen table.
     *
     * @details
     * True when its 2D scale is `H / 720` on both axes and its 2D origin lands at `((W - W169) / 2, 0)` with
     * the live DisplayWidth/Height. It is false in vanilla, at 16:9 and narrower, with the HUD fix off, on
     * pixel screens, during the offscreen passes that swap DisplayWidth and when `env`, the env the packet is
     * drawn with (0 if unknown), is rendered into a talk cut (`cutEnv`), so hooks gated on it leave every other
     * case exactly as the game draws it.
     */
    __forceinline bool centredMap(uintptr_t scr, uintptr_t env) {
        if (scr == 0 || engine.displaySize == nullptr || !screen.hudCentred || cutEnv(env)) {
            return false;
        }
        return hasMap(scr, screen.height, screen.offset169);
    }

    /**
     * @brief Whether a HyScreen carries the map that every UI screen has: [`centredMap`] on an ultrawide screen, and on
     * any other the 16:9 box of the game itself.
     *
     * @details
     * For what the game gets wrong at 16:9 as well. `screen` is only filled in for ultrawide screens, so the height is that
     * of the game's box, which is also right with bars above and below. False for pixel screens and in talk cuts too.
     */
    __forceinline bool scaledMap(uintptr_t scr, uintptr_t env) {
        if (screen.ultrawide) {
            return centredMap(scr, env);
        }
        if (scr == 0 || engine.displaySize == nullptr || screenStruct.boxHeight == nullptr || cutEnv(env)) {
            return false;
        }
        return hasMap(scr, static_cast<f32>(*screenStruct.boxHeight), 0.0f);
    }

    /// A rectangle in back-buffer pixels.
    struct PixelRect {
        i32 x, y, w, h;
    };

    /// The side areas of the save/load overlay's current layout, filled black at the background's alpha.
    struct SaveLoadBars {
        bool valid = false;
        PixelRect left{};
        PixelRect right{};
    } saveLoadBars;
}

/**
 * @brief Opens and initializes logging system.
 *
 * @return void
 */
void logOpen() {
    // spdlog initialisation
    auto logger = spdlog::basic_logger_mt("ValkyriaChroniclesFix", "ValkyriaChroniclesFix.log", true);
    spdlog::set_default_logger(logger);
    spdlog::flush_on(spdlog::level::debug);

    // Get game name and exe path
    WCHAR exePath[_MAX_PATH] = { 0 };
    GetModuleFileNameW(module.address, exePath, MAX_PATH);
    std::filesystem::path exeFilePath = exePath;
    module.name = exeFilePath.filename().string();

    // Log module details
    LOG("-------------------------------------");
    LOG("Compiler: {:s}", Utils::getCompilerInfo());
    LOG("Compiled: {:s} at {:s}", __DATE__, __TIME__);
    LOG("Version: {:s}", VERSION);
    LOG("Module Name: {:s}", module.name);
    LOG("Module Path: {:s}", exeFilePath.string());
    LOG("Module Addr: 0x{:x}", reinterpret_cast<uintptr_t>(module.address));
    LOG("-------------------------------------");
}

/**
 * @brief Closes and cleans up the logging system.
 *
 * @details
 * Flushes all pending log messages, drops all loggers, and shuts down the spdlog system.
 *
 * @return void
 */
void logClose() {
    spdlog::drop_all();
    spdlog::shutdown();
}

/**
 * @brief Reads and parses configuration settings from a YAML file.
 *
 * @details
 * `resolution` replaces the resolution the game runs at and `borderless` runs it in a borderless window (see
 * `fixDisplayMode`).
 * Every fix takes the width and height from the game's own state.
 *
 * @return void
 */
void readYml() {
    try {
        config = YAML::LoadFile("ValkyriaChroniclesFix.yml");

        yml.name = config["name"].as<std::string>("Valkyria Chronicles Fix");

        yml.masterEnable = config["masterEnable"].as<bool>(true);

        yml.resolution.width = config["resolution"]["width"].as<i32>(0);
        yml.resolution.height = config["resolution"]["height"].as<i32>(0);
        yml.borderless = config["borderless"].as<bool>(true);

        i32 cap = std::lround(config["cap"].as<f32>(0.0f));
        yml.cap = cap <= 0 ? 0 : (std::max)(cap, 15);

        yml.hud = config["hud"].as<bool>(true);

        yml.dxvk = config["dxvk"].as<bool>(false);

        yml.skipLogo = config["skipLogo"].as<bool>(false);

        yml.saveBackups = config["saveBackups"].as<bool>(true);

        yml.enemyTurnSpeed = std::clamp(config["enemyTurnSpeed"].as<i32>(3), 1, 4);

        yml.voiceVolume = std::clamp(config["voiceVolume"].as<i32>(100), 0, 100);

        std::string key = config["hideHudKey"].as<std::string>("none");
        for (i32 i = 1; i <= 12; i++) {
            if (_stricmp(key.c_str(), std::format("F{}", i).c_str()) == 0) {
                yml.hideHudKey = i;
            }
        }

        yml.battle.enemyLevelBonus = std::clamp(config["enemyLevelBonus"].as<i32>(0), 0, 25);
        yml.battle.rankExtraTurns = std::clamp(config["rankExtraTurns"].as<i32>(0), 0, 10);
        yml.battle.showEnemyRanges = config["showEnemyRanges"].as<bool>(false);
    }
    catch (const std::exception& e) {
        // A missing or malformed file must not take the game down at startup.
        spdlog::error("readYml : Could not read ValkyriaChroniclesFix.yml ({}); the fix is disabled", e.what());
        yml = yml_t{};
        yml.masterEnable = false;
    }

    LOG("Name: {}", yml.name);
    LOG("MasterEnable: {}", yml.masterEnable);
    LOG("-------------------------------------");
    LOG("Resolution.Width: {}", yml.resolution.width);
    LOG("Resolution.Height: {}", yml.resolution.height);
    LOG("Borderless: {}", yml.borderless);
    LOG("Cap: {}", yml.cap);
    LOG("HUD: {}", yml.hud);
    LOG("DXVK: {}", yml.dxvk);
    LOG("SkipLogo: {}", yml.skipLogo);
    LOG("SaveBackups: {}", yml.saveBackups);
    LOG("EnemyTurnSpeed: {}", yml.enemyTurnSpeed);
    LOG("VoiceVolume: {}", yml.voiceVolume);
    LOG("HideHudKey: {}", yml.hideHudKey != 0 ? std::format("F{}", yml.hideHudKey) : "none");
    LOG("EnemyLevelBonus: {}", yml.battle.enemyLevelBonus);
    LOG("RankExtraTurns: {}", yml.battle.rankExtraTurns);
    LOG("ShowEnemyRanges: {}", yml.battle.showEnemyRanges);
    LOG("-------------------------------------");
}

/**
 * @brief Sets the large-address-aware flag in an exe on disk; the original is kept as `<exe>.bak`.
 *
 * @return true if the exe now has the flag.
 */
bool patchLargeAddressAware(const std::filesystem::path& exe) {
    std::filesystem::path patched = exe;
    patched += ".laa";
    std::filesystem::path backup = exe;
    backup += ".bak";
    std::error_code ec;
    if (!std::filesystem::copy_file(exe, patched, std::filesystem::copy_options::overwrite_existing, ec)) {
        return false;
    }
    bool written = false;
    {
        std::fstream file(patched, std::ios::in | std::ios::out | std::ios::binary);
        LONG ntOffset = 0;
        DWORD signature = 0;
        WORD characteristics = 0;
        std::streamoff field = offsetof(IMAGE_NT_HEADERS, FileHeader.Characteristics);
        file.seekg(offsetof(IMAGE_DOS_HEADER, e_lfanew));
        file.read(reinterpret_cast<char*>(&ntOffset), sizeof(ntOffset));
        file.seekg(ntOffset);
        file.read(reinterpret_cast<char*>(&signature), sizeof(signature));
        file.seekg(ntOffset + field);
        file.read(reinterpret_cast<char*>(&characteristics), sizeof(characteristics));
        if (file && signature == IMAGE_NT_SIGNATURE) {
            characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
            file.seekp(ntOffset + field);
            file.write(reinterpret_cast<const char*>(&characteristics), sizeof(characteristics));
            written = static_cast<bool>(file.flush());
        }
    }
    // Windows lets a running exe be renamed but not replaced, so it moves aside for the patched copy.
    if (written) {
        std::filesystem::rename(exe, backup, ec);
        written = !ec;
    }
    if (written) {
        std::filesystem::rename(patched, exe, ec);
        if (ec) {
            std::filesystem::rename(backup, exe, ec);
            written = false;
        }
    }
    if (!written) {
        std::filesystem::remove(patched, ec);
    }
    return written;
}

/**
 * @brief Gives the game 4 GB of address space instead of 2 GB by making Valkyria.exe large-address-aware.
 *
 * @details
 * Every render target is `W x W`, and in exclusive full screen the PC port keeps CPU heap copies of four of them to
 * restore them after a device Reset (`fixRenderTargetCopies`), each refreshed through a full-size `4 * W * W` byte
 * SYSTEMMEM readback: about 900 MB of copies plus 225 MB blocks at 7680 wide, more than a 32-bit exe without the flag
 * can fit next to the rest of the game. The game's D3D error report then crashes on the failed readback (it indexes
 * its 11-entry name table with kind 11).
 *
 * Windows reads IMAGE_FILE_LARGE_ADDRESS_AWARE from the exe header when the process starts. When this process
 * started without it, the exe is patched on disk (`patchLargeAddressAware`) at the entry of WinMain
 * (`FUN_005cd480`), before the game takes its single-instance mutex, starts Steam or creates its window, and the
 * game is started again with the same command line while this process ends. A Steam file verification or update
 * restores the original exe, and the next start patches it again.
 *
 * @return void
 */
void fixLargeAddressAware() {
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(module.address);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<u8*>(module.address) + dos->e_lfanew);
    if ((nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0) {
        return;
    }
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "55    8B EC    83 E4 F8    81 EC C0 08 00 00    56    57    68 ?? ?? ?? ??    6A 01    6A 00    FF 15",
        .offset = 0
    };
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            WCHAR path[MAX_PATH] = { 0 };
            GetModuleFileNameW(module.address, path, MAX_PATH);
            std::filesystem::path exe = path;
            if (!patchLargeAddressAware(exe)) {
                spdlog::error("fixLargeAddressAware : Could not patch {:s}; the game keeps 2 GB of memory and can run "
                    "out of it at ultrawide resolutions", exe.string());
                return;
            }
            STARTUPINFOW startup { sizeof(startup) };
            PROCESS_INFORMATION process {};
            std::wstring commandLine = GetCommandLineW();
            if (!CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                exe.parent_path().c_str(), &startup, &process)) {
                spdlog::error("fixLargeAddressAware : Patched {:s}, but could not restart it; it gets 4 GB from the next "
                    "start", exe.string());
                return;
            }
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            LOG("fixLargeAddressAware : Patched {:s} and restarted it", exe.string());
            TerminateProcess(GetCurrentProcess(), 0);
        }
    );
}

/**
 * @brief Runs the game in a borderless window (`borderless`) and at the yml's `resolution`.
 *
 * @details
 * The launcher writes a resolution and a "windowed" setting to `system_config.xml`, which `FUN_006de690` parses
 * at the start of `FUN_00404340`. That function then loads the selected resolution at `0x004043e9` (ECX = width,
 * ESI = height, 1280x720 when the config has none) and stores it in the screen struct, from which the game
 * sizes everything else: the window (`FUN_00821360`, `FUN_00821110`), the D3D back buffer (`FUN_00825f10`) and
 * the 16:9 box. WinMain parses the file again (`FUN_006dfe50`) before it creates the device, so the "windowed"
 * setting is only final when the device creation reads it (`0x008050dd`: without it the creation flags get the
 * fullscreen bit 0x40000000, an exclusive fullscreen device). The window style is applied by
 * `FUN_00821110(andMask, orMask)`, which sets `(style & andMask) | orMask` and then sizes the window to exactly
 * W x H, centered on the adapter's monitor. The game passes WS_POPUP | WS_VISIBLE | WS_SYSMENU for fullscreen and
 * an overlapped window with a caption in windowed mode. It centers in the monitor's work area (`FUN_006e7bc0`
 * copies `rcWork`), which puts a full-height window above the top edge by half the taskbar.
 *
 * How was this found?
 * `CreateWindowExA` (`FUN_00821360`) and the only `SetWindowLongA` (`FUN_00821110`) both size the window from the
 * screen struct's width and height, and `0x01b940ac` is referenced by exactly two instructions, `0x008050dd` and
 * `0x00821a33`. Valkyria.exe's manifest declares it DPI aware, so the window size is in physical pixels.
 *
 * Why it works:
 * Replacing the loaded resolution behaves exactly like choosing it in the launcher. Setting "windowed" right
 * before the device reads it gives a windowed D3D device, forcing the game's own fullscreen style on every
 * `FUN_00821110` call makes its window borderless, and centering in `rcMonitor` instead of `rcWork` puts it at
 * the monitor's origin: W x H covering the whole screen at the desktop resolution. A smaller `resolution`, such as
 * 21:9 on a 32:9 monitor, gives a centered borderless window.
 *
 * The desktop size is that of the monitor chosen in the launcher, on which `FUN_00821110` puts the window. Its entry of
 * `system_config.xml` is in EAX at `0x004043d8`: height at +0, width at +4, the monitor's name at +0x0c. The game only
 * gets there with a chosen monitor; without one the window goes to the primary monitor, and its size is taken.
 *
 * A `resolution` of 0 keeps the desktop's in borderless mode and the launcher's otherwise, so with `borderless`
 * off and no `resolution` the game starts exactly as the launcher set it up.
 *
 * @return void
 */
void fixDisplayMode() {
    static const char* monitor = nullptr;   // The primary monitor.
    Utils::SignatureHook sizeHook {
        .tag = "fixDisplayMode (size)",
        .signature = "8B 48 04    8B 30    EB 0A    B9 00 05 00 00    BE D0 02 00 00    8B DE    C1 E3 04",
        .offset = 0x11
    };
    // The same place without the bytes that the size hook, which goes in first, replaces.
    Utils::SignatureHook monitorHook {
        .tag = "fixDisplayMode (monitor)",
        .signature = "8B 48 04    8B 30    EB 0A    B9 00 05 00 00    BE D0 02 00 00",
        .offset = 0
    };
    Utils::SignatureHook styleHook {
        .tag = "fixDisplayMode (style)",
        .signature = "6A FF    68 ?? ?? ?? ??    64 A1 00 00 00 00    50    83 EC 28    A1 ?? ?? ?? ??    33 C4    "
                     "89 44 24 24    53    55    56",
        .offset = 0
    };
    // `mov edi, [windowed]; sub edi, ebp; neg edi; sbb edi, edi; and edi, 0x40000000` before device creation.
    Utils::SignatureHook windowedHook {
        .tag = "fixDisplayMode (windowed)",
        .signature = "8B 3D ?? ?? ?? ??    2B FD    F7 DF    1B FF    81 E7 00 00 00 40",
        .offset = 0
    };
    bool resize = yml.borderless || yml.resolution.width > 0 || yml.resolution.height > 0;
    bool enable = yml.masterEnable && resize;
    if (enable && yml.borderless) {
        windowedSetting = resolveOperand<i32>(windowedHook.signature, 0x02);
        if (windowedSetting == nullptr) {
            LOG("fixDisplayMode : Did not find the windowed setting; the game keeps its fullscreen mode");
        }
    }
    bool borderless = enable && windowedSetting != nullptr;
    // FUN_006e7bc0 copying the monitor's rcWork: `movq xmm0, [esp+0x1c]; movq [esi+0x2c], xmm0; movq xmm0, [esp+0x24]`.
    // MONITORINFO is at esp+8, so rcMonitor is at esp+0x0c and esp+0x14.
    std::string workAreaSig = "85 C0    75 2B    F3 0F 7E 44 24 1C    66 0F D6 46 2C    F3 0F 7E 44 24 24    66 0F D6 46 34    C6 06 01";
    uintptr_t workArea = borderless ? Utils::patternScan(module.address, workAreaSig) : 0;
    if (workArea != 0) {
        applyBytePatch({ workArea + 0x09, { 0x0C } });
        applyBytePatch({ workArea + 0x14, { 0x14 } });
    }
    else if (borderless) {
        LOG("fixDisplayMode : Did not find the monitor rect lookup; the window stays centered in the work area");
    }
    Utils::injectHook(borderless, module, windowedHook,
        [](SafetyHookContext& ctx) {
            *windowedSetting = 1;
        }
    );
    Utils::injectHook(enable, module, sizeHook,
        [](SafetyHookContext& ctx) {
            // 0 keeps the desktop resolution in a borderless window and the launcher's otherwise.
            auto [desktopWidth, desktopHeight] = Utils::getDesktopDimensions(monitor);
            i32 defaultWidth = yml.borderless ? static_cast<i32>(desktopWidth) : static_cast<i32>(ctx.ecx);
            i32 defaultHeight = yml.borderless ? static_cast<i32>(desktopHeight) : static_cast<i32>(ctx.esi);
            i32 w = yml.resolution.width > 0 ? yml.resolution.width : defaultWidth;
            i32 h = yml.resolution.height > 0 ? yml.resolution.height : defaultHeight;
            if (w > 0 && h > 0) {
                ctx.ecx = static_cast<uintptr_t>(w);
                ctx.esi = static_cast<uintptr_t>(h);
            }
            spdlog::info("fixDisplayMode : {}x{}, desktop {}x{} on {}", w, h, desktopWidth, desktopHeight,
                monitor != nullptr ? monitor : "the primary monitor");
        }
    );
    Utils::injectHook(borderless, module, monitorHook,
        [](SafetyHookContext& ctx) {
            monitor = reinterpret_cast<const char*>(ctx.eax + 0x0C);
        }
    );
    Utils::injectHook(borderless, module, styleHook,
        [](SafetyHookContext& ctx) {
            // At the entry: [esp] return address, [esp+4] andMask, [esp+8] orMask.
            u32* args = reinterpret_cast<u32*>(ctx.esp);
            args[1] = 0;
            args[2] = WS_POPUP | WS_VISIBLE | WS_SYSMENU;
        }
    );
}

/**
 * @brief Removes the freezes when a dialogue starts or the book opens, by not copying render targets to main memory
 * in a window.
 *
 * @details
 * A device Reset empties every render target. The game can redraw all but four: the two canvas targets, which hold the
 * still picture behind a dialogue, and the two pages of the book. It keeps a copy of those in main memory:
 * `FUN_004046f0` adds one to a list, `FUN_004047c0` refreshes it at every dialogue, still picture and page turn, and
 * `FUN_007f1b00` puts them back after a Reset. Each refresh waits for the whole target to come back
 * from the video card, 14 MB at 1920x1080 and 225 MB at 7680x2160.
 *
 * Exclusive full screen needs the copies, because every Alt+Tab loses the device. In a window Alt+Tab does not, so there
 * no copy is added, and without one the game's refresh and restore do nothing.
 *
 * Alt+Enter switches between the two while the game runs (`FUN_005cd380`, `0x00821d90`). So the refresh adds a missing
 * copy when the device is no longer windowed. A copy that exists is always kept up to date.
 *
 * Known limit: the switch from a window to full screen is a Reset too, and there is no copy yet at that moment. The
 * picture behind an open dialogue, cut-in or order card, the portrait of a character who is not speaking, and a book
 * page that is turning can then be wrong until it ends. The same happens when a windowed device is lost for another
 * reason.
 *
 * How was this found?
 * From the book to the first battle at 7680x2160, every frame longer than 100 ms contained such a read. The two long
 * frames at the start of a potential's cut-in did too: it is a dialogue as well (`FUN_00636920`).
 *
 * @return void
 */
void fixRenderTargetCopies() {
    // The list has no copy with this id: `xor eax, eax; mov [ebp-8], eax; ...`, right after the search loop.
    Utils::SignatureHook addHook {
        .tag = "fixRenderTargetCopies (add)",
        .signature = "75 E8    33 C0    89 45 F8    89 45 FC    89 45 08    8D 45 08    50",
        .offset = 0x02
    };
    // After the same search in the refresh, dl is 1 when the list has the copy: `mov eax, [ebp+0xc]; cmp eax, ebx`.
    Utils::SignatureHook refreshHook {
        .tag = "fixRenderTargetCopies (refresh)",
        .signature = "EB 02    B2 01    8B 45 0C    3B C3    0F 84 ?? ?? ?? ??    80 FA 01",
        .offset = 0x04
    };
    if (yml.masterEnable) {
        renderer = resolveOperand<uintptr_t>("8B 35 ?? ?? ?? ??    39 AE 98 00 00 00    0F 85 ?? ?? ?? ??    39 AE 9C 00 00 00", 0x02);
        uintptr_t addr = Utils::patternScan(module.address, addHook.signature);
        copyRenderTarget = addr != 0 ? reinterpret_cast<CopyRenderTargetFn>(addr - 0x2B) : nullptr;
    }
    bool enable = renderer != nullptr && copyRenderTarget != nullptr;
    Utils::injectHook(enable, module, addHook,
        [](SafetyHookContext& ctx) {
            if (*reinterpret_cast<i32*>(*renderer + 0x80) != 0) {
                ctx.eip = reinterpret_cast<uintptr_t>(copyRenderTarget) + 0xBB;    // Its exit for a failed allocation.
            }
        }
    );
    Utils::injectHook(enable, module, refreshHook,
        [](SafetyHookContext& ctx) {
            uintptr_t list = *reinterpret_cast<uintptr_t*>(ctx.ebp + 0x08);
            uintptr_t target = *reinterpret_cast<uintptr_t*>(ctx.ebp + 0x0C);
            bool copied = (ctx.edx & 0xFF) != 0;
            if (!copied && target != 0 && *reinterpret_cast<i32*>(*renderer + 0x80) == 0) {
                copyRenderTarget(list, ctx.edi, target);
            }
        }
    );
}

/**
 * @brief Removes the pillarbox so the game renders across the whole ultrawide back buffer.
 *
 * @details
 * The game sizes everything it draws from one screen struct, built once by the function-local static
 * constructor `FUN_00404340`. Its first caller is the C++ static initializer `FUN_00844dc0`, which `__cinit`
 * runs before `WinMain`. The constructor reads the resolution the launcher stored in `system_config.xml`,
 * width `W` in ECX and height `H` in ESI, and compares `W * 9` against `H * 16` (EBX). When the screen is
 * wider than 16:9 it fits a 16:9 region inside it:
 *
 * ```
 * mov  eax, 0x38E38E39   ; EBX = H * 16 here
 * mul  ebx
 * mov  edi, edx          ; EDI = EBX / 9 * 2
 * mov  eax, 0x38E38E39
 * imul ebx
 * sar  edx, 1
 * mov  eax, edx
 * shr  eax, 0x1F
 * add  eax, edx          ; EAX = EBX / 9            -> render width
 * sub  ecx, eax
 * shr  edi, 1            ; EDI = EBX / 9            -> width for UI scaling
 * sar  ecx, 1            ; ECX = (W - EAX) / 2      -> viewport X offset
 * mov  [boxH], esi       ; <- hook
 * mov  [Y], 0
 * mov  [renderH], esi
 * mov  [renderW], eax
 * mov  [X], ecx
 * mov  ebx, esi          ; then [boxW] = edi at the join
 * ```
 *
 * The results are stored as the viewport X offset, the render width, and the width every size in the engine
 * derives from (render targets, `DisplayWidth`, the UI screen table). Only the final composite
 * (`FUN_00584610`, and its copy `FUN_0056c2c0`) reads the offset: it clears the full back buffer to black and
 * draws the 16:9 frame at that offset, so a 32:9 screen gets black bars at its sides.
 *
 * How was this found?
 * `0x38E38E39` is `ceil(2^33 / 9)`, the constant MSVC emits for a division by 9, and the block above is the
 * only place where it divides `H * 16`. It runs only on the `W * 9 > H * 16` branch: exactly 16:9 and narrower
 * screens never reach it. The real `W` and `H` were stored at `boxH - 0xC` and `boxH - 0x8` before the branch,
 * and every store above is checked against those offsets before hooking.
 *
 * Why it works:
 * At the first store the hook sets `EAX = EDI = W`, `ECX = 0` and `ESI = H`, which is what the game computes
 * for a 16:9 screen: no offset, and every size follows `W`. The 3D view is Hor+ (`FUN_0081bb90` treats the
 * FOV as vertical against `DisplayHeight`), so the wider frame shows more to the sides with the same
 * vertical FOV. Ultimate ASI Loader loads this DLL from the game's first kernel32 call
 * (`GetSystemTimeAsFileTime` in `__security_init_cookie`), before `__cinit`, so the hook is in place before the
 * struct is built. The stores are identical in an exe that was statically patched at the math above, so the
 * hook also replaces such hard-coded values with the launcher's resolution.
 *
 * The hook records the screen size for the other fixes and applies the operand patches, since this is the
 * first moment the resolution is known. Every render target becomes `W x W`, so a screen wider than the largest
 * texture GPUs create (16384) keeps the game's own 16:9 box, written out explicitly, and every other fix stays
 * off. The HUD fixes only act when the screen is at least 16 units of
 * `W * 9 - H * 16` wider than 16:9, which leaves rounding cases like 1366x768 alone; for those the hook only
 * widens the box by the one pixel column the game would leave black.
 *
 * @return void
 */
void fixResolution() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "89 35 ?? ?? ?? ??    C7 05 ?? ?? ?? ?? 00 00 00 00    89 35 ?? ?? ?? ??    A3 ?? ?? ?? ??    "
                     "89 0D ?? ?? ?? ??    8B DE",
        .offset = 0
    };
    bool enable = yml.masterEnable;
    if (!enable) {
        return;
    }
    uintptr_t addr = Utils::patternScan(module.address, hook.signature);
    if (addr == 0) {
        LOG("{} : Did not find '{}'", hook.tag, hook.signature);
        return;
    }
    auto operand = [addr](uintptr_t offset) { return *reinterpret_cast<uintptr_t*>(addr + offset); };
    uintptr_t boxH = operand(0x02);
    if (operand(0x08) != boxH - 0x18 || operand(0x12) != boxH - 0x10 || operand(0x17) != boxH - 0x14 ||
        operand(0x1D) != boxH - 0x1C) {
        LOG("{} : Unexpected screen struct layout around {:x}; not hooked", hook.tag, boxH);
        return;
    }
    screenStruct.width = reinterpret_cast<i32*>(boxH - 0x0C);
    screenStruct.height = reinterpret_cast<i32*>(boxH - 0x08);
    screenStruct.boxWidth = reinterpret_cast<i32*>(boxH - 0x04);
    screenStruct.boxHeight = reinterpret_cast<i32*>(boxH);
    screenStruct.squareWidth = reinterpret_cast<i32*>(boxH + 0x04);
    screenStruct.squareHeight = reinterpret_cast<i32*>(boxH + 0x08);
    screenStruct.guard = reinterpret_cast<u32*>(boxH + 0x14);
    if ((*screenStruct.guard & 1) != 0 || *screenStruct.width != 0) {
        LOG("{} : The screen struct is already built, this DLL was loaded too late to fix it. Load it with "
            "Ultimate ASI Loader as dinput8.dll in the game folder.", hook.tag);
        return;
    }
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            i32 w = *screenStruct.width;
            i32 h = *screenStruct.height;
            bool ultrawide = w * 9 - h * 16 >= 16;
            if (ultrawide && w > maxTextureSize) {
                // The W x W render targets would exceed the GPU's texture size. Keep the game's own 16:9 box
                // (0x00404438..0x00404455), written out so that an exe statically patched at that math gets it too.
                // screen.ultrawide stays false, so every other fix stays off.
                spdlog::error("fixResolution : {} pixels is wider than the {} pixel textures GPUs create; keeping the "
                    "game's 16:9 pillarbox", w, maxTextureSize);
                i32 box = h * 16 / 9;
                ctx.eax = box;
                ctx.edi = box;
                ctx.ecx = (w - box) >> 1;
                ctx.esi = h;
                return;
            }
            ctx.eax = w;
            ctx.edi = w;
            ctx.ecx = 0;
            ctx.esi = h;

            screen.ultrawide = ultrawide;
            screen.width = static_cast<f32>(w);
            screen.height = static_cast<f32>(h);
            screen.width169 = screen.height * 16.0f / 9.0f;
            screen.offset169 = (screen.width - screen.width169) / 2.0f;

            if (screen.ultrawide) {
                width169Operand = screen.width169;
                for (const BytePatch& patch : widePatches) {
                    applyBytePatch(patch);
                }
            }
        }
    );
}

/**
 * @brief Centers the HUD and menus in an undistorted 16:9 box.
 *
 * @details
 * Every HUD and menu tree is laid out in a virtual 1280x720 space and drawn through a HyScreen whose 2D
 * offset and scale come from the UI screen table that the static initializer `FUN_00844dc0` builds at
 * `0x017542cc` from the screen struct: offset `(boxW - 1280) / 2` at `+0x44`, x scale `boxW / 1280` at
 * `+0x4c` (`0x01754318`) and y scale `boxH / 720` at `+0x50` (`0x0175431c`). The ShEnvServer constructor
 * (`FUN_0056aea0`) copies them into the screens used by every scene context, and VlLoading
 * (`FUN_005e6d30`), the UI model screens and the radar read them too. `FUN_0082a100` maps a virtual `x` to
 * `px = W/2 + sx * (x + offx - W/2)`.
 *
 * With the full-width box the x scale is `W / 1280`, so the virtual 1280 units stretch across the whole
 * ultrawide screen.
 *
 * How was this found?
 * The table's last store is `fstp [0x0175431c]`, the y scale, right before `FUN_00844dc0` restores the SEH
 * frame (`mov fs:[0], ecx`). `W169 / 1280 == H / 720` exactly, so copying the y scale into the x scale and
 * keeping the offset `(W - 1280) / 2` gives `px = (W - W169) / 2 + x * H / 720`: the virtual space lands in a
 * centered, undistorted 16:9 box. At 16:9 `W / 1280 == H / 720`, so the copy changes nothing. Patching the
 * table before WinMain means every screen built from it gets the centered mapping, including the ones the
 * game creates before its first loading screen.
 *
 * @return void
 */
void fixHud() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "DC 35 ?? ?? ?? ??    5E    5B    D9 1D ?? ?? ?? ??    64 89 0D 00 00 00 00    8B E5    5D    C3",
        .offset = 0x0E
    };
    bool enable = yml.masterEnable && yml.hud;
    if (enable) {
        // The operand of `fstp [scaleY]` at +8, and of the table's `fild [boxW]; fdiv [1280.0]; fstp [scaleX]`.
        uiTableScaleY = resolveOperand<f32>(hook.signature, 0x0A);
        std::string xScaleSig = "DB 05 ?? ?? ?? ??    DC 35 ?? ?? ?? ??    D9 1D ?? ?? ?? ??    75";
        uintptr_t xScale = Utils::patternScan(module.address, xScaleSig);
        bool xScaleOk = xScale != 0 && screenStruct.boxWidth != nullptr &&
            *reinterpret_cast<uintptr_t*>(xScale + 0x02) == reinterpret_cast<uintptr_t>(screenStruct.boxWidth) &&
            *reinterpret_cast<f64*>(*reinterpret_cast<uintptr_t*>(xScale + 0x08)) == 1280.0;
        f32* uiTableScaleX = xScaleOk ? *reinterpret_cast<f32**>(xScale + 0x0E) : nullptr;
        enable = uiTableScaleY != nullptr && uiTableScaleX == uiTableScaleY - 1;
        if (!enable) {
            LOG("{} : The UI table's x scale is not right before its y scale; not hooked, the HUD stays stretched",
                hook.tag);
        }
    }
    // Every HUD position fix checks screen.hudCentred, which stays false unless this callback ran.
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            if (!screen.ultrawide) {
                return;
            }
            uiTableScaleY[-1] = uiTableScaleY[0];
            screen.hudCentred = true;
        }
    );
}

/**
 * @brief Moves the full-screen backgrounds of talk scenes and the book menu back onto the screen.
 *
 * @details
 * Talk scenes with character portraits (VlTalkEventSystem and GameEndSystem, both through `FUN_00647650`)
 * draw a capture of the 3D frame behind the portraits, and the book menu (EsdInterfaceMainDraw, through
 * `FUN_0059a0f0`) draws its background render target. Both build a quad of `boxW x boxH` pixels, scale it by
 * `1 / sx` and `1 / sy` (`fld [0x01754318]`, `fdiv [0x0175431c]` into a scale matrix) and draw it through the
 * current scene context's HyScreen. That cancels the 2D scale but not the 2D offset, so on screen the quad
 * starts at `D = sx * (offx - W/2) + W/2`: 0 with the stock mapping, `(W - W169) / 2` with the centered HUD.
 *
 * How was this found?
 * At the draw call the four vertices are `{x, y, z, color, u, v}` with a stride of `0x18`, at `[esp+0x40]` in
 * `FUN_00647650` and `[esp+0x34]` in `FUN_0059a0f0` (`lea edx, [esp+...]; push 9; push edx` before
 * `FUN_0082ebd0`). The shift matches the reported 1280 px at 5120x1440, where `D = (5120 - 2560) / 2`.
 *
 * Why it works:
 * Subtracting `D` from each vertex x makes the quad cover exactly `[0, W]`, which is what the capture holds.
 *
 * @return void
 */
void fixFullscreenBackgrounds() {
    Utils::SignatureHook talkHook {
        .tag = "fixFullscreenBackgrounds (talk)",
        .signature = "83 C4 04    8D 54 24 40    6A 09    52    BF 02 00 00 00    E8",
        .offset = 3
    };
    Utils::SignatureHook bookHook {
        .tag = "fixFullscreenBackgrounds (book)",
        .signature = "E8 ?? ?? ?? ??    8D 54 24 34    6A 09    52    33 FF    E8",
        .offset = 5
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, talkHook,
        [](SafetyHookContext& ctx) {
            f32 shift = hudOffset();
            for (u32 i = 0; i < 4; i++) {
                *reinterpret_cast<f32*>(ctx.esp + 0x40 + i * 0x18) -= shift;
            }
        }
    );
    Utils::injectHook(enable, module, bookHook,
        [](SafetyHookContext& ctx) {
            f32 shift = hudOffset();
            for (u32 i = 0; i < 4; i++) {
                *reinterpret_cast<f32*>(ctx.esp + 0x34 + i * 0x18) -= shift;
            }
        }
    );
}

/**
 * @brief Keeps scene fades and the black curtain covering the whole screen.
 *
 * @details
 * VlSimpleFade (`FUN_00606f30`) draws a colored rect of `[0x017542d4] x [0x017542d8]` = 1280x720 virtual
 * units centered on the fade position, (640, 360), and the ShProcessManager curtain (`FUN_0057ab00`) draws
 * an opaque black quad from (0, 0) to (1280, 720). With the centered HUD the virtual 1280 units only cover the
 * 16:9 box.
 *
 * How was this found?
 * The fade's width is stored at `[esp+0x1c]` right before `FUN_00616df0` builds the rect (after the
 * `push eax` at the hook). The curtain writes `0.0` to the vertex x at `[esp+0x30]`/`[esp+0x40]` and `1280.0`
 * to `[esp+0x50]`/`[esp+0x60]` before `FUN_0082ecd0`.
 *
 * Why it works:
 * The whole screen spans `1280 * W / W169` virtual units around the center at 640. Widening the fade to that
 * and moving the curtain's edges to `640 -/+ 640 * W / W169` covers `[0, W]`.
 *
 * @return void
 */
void fixFades() {
    Utils::SignatureHook fadeHook {
        .tag = "fixFades (fade)",
        .signature = "50    C7 44 24 28 02 00 00 00    89 54 24 24    E8",
        .offset = 1
    };
    Utils::SignatureHook curtainHook {
        .tag = "fixFades (curtain)",
        .signature = "8D 44 24 30    6A 07    50    BF 02 00 00 00    E8",
        .offset = 0
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, fadeHook,
        [](SafetyHookContext& ctx) {
            if (!screen.hudCentred) {
                return;
            }
            *reinterpret_cast<f32*>(ctx.esp + 0x1C) *= screen.width / screen.width169;
        }
    );
    Utils::injectHook(enable, module, curtainHook,
        [](SafetyHookContext& ctx) {
            if (!screen.hudCentred) {
                return;
            }
            f32 half = 640.0f * screen.width / screen.width169;
            *reinterpret_cast<f32*>(ctx.esp + 0x30) = 640.0f - half;
            *reinterpret_cast<f32*>(ctx.esp + 0x40) = 640.0f - half;
            *reinterpret_cast<f32*>(ctx.esp + 0x50) = 640.0f + half;
            *reinterpret_cast<f32*>(ctx.esp + 0x60) = 640.0f + half;
        }
    );
}

/**
 * @brief Keeps the HUD markers drawn over units on their units.
 *
 * @details
 * Two functions project a world position to the main 3D screen and convert the pixel position to virtual
 * UI units as `sX / sx`:
 * - `FUN_0058d1b0`, slot 8 of SlgInterfaceHpMini, SlgInterfaceIWSpriteParts and VlInterfaceSprite3D (unit
 *   HP gauges, impact warnings, 3D sprites). The projected x sits at `[esp+0x18]`.
 * - `FUN_00610430`, the projection used by VlSprite, the scout direction band and unit selection. The
 *   projected x has been stored to `[esi]`; EDI holds the HyScreen whose 2D params divide it.
 *
 * `x / sx` is only the inverse of the 2D mapping while the 2D offset cancels against the screen center,
 * which holds for the stock table. With the centered HUD the marker lands `(W - W169) / 2` too far right.
 *
 * The unit evasion check `FUN_004da1f0` also projects through `FUN_00610430` and gets the same virtual position,
 * which `fixEvasion` relies on.
 *
 * How was this found?
 * Both divisions read the HyScreen's 2D x scale at `+0x88` (`fdiv [eax+0x88]` / `fdiv [edi+0x88]`) right
 * after the projection.
 *
 * Why it works:
 * The inverse of `px = W/2 + sx * (x + offx - W/2)` is `x = (px - D) / sx` with
 * `D = sx * (offx - W/2) + W/2`. Subtracting `D` from the projected x before the game divides gives the
 * exact virtual position. `D` is `(W - W169) / 2` for screens built from the centered table and 0 for
 * pixel-space screens (scale 1, offset 0), so each call gets the right value for its own screen.
 *
 * @return void
 */
void fixHudMarkers() {
    Utils::SignatureHook spriteHook {
        .tag = "fixHudMarkers (sprite3d)",
        .signature = "E8 ?? ?? ?? ??    D9 44 24 18    8B 15 ?? ?? ?? ??    8B 82 94 00 00 00    D8 B0 88 00 00 00",
        .offset = 5
    };
    Utils::SignatureHook projectHook {
        .tag = "fixHudMarkers (project)",
        .signature = "D9 87 8C 00 00 00    D9 5C 24 1C    D9 06    D8 B7 88 00 00 00    D9 1E",
        .offset = 0
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, spriteHook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.esp + 0x18) -= hudOffset();
        }
    );
    Utils::injectHook(enable, module, projectHook,
        [](SafetyHookContext& ctx) {
            if (!screen.hudCentred) {
                return;
            }
            // The x87 stack holds one value here, so this only uses SSE arithmetic.
            f32 offx = *reinterpret_cast<f32*>(ctx.edi + 0x80);
            f32 sx = *reinterpret_cast<f32*>(ctx.edi + 0x88);
            f32 halfWidth = screen.width / 2.0f;
            *reinterpret_cast<f32*>(ctx.esi) -= sx * (offx - halfWidth) + halfWidth;
        }
    );
}

/**
 * @brief Lets units evade aimed shots at every resolution, as they do at 1280x720.
 *
 * @details
 * When a shot is fired, `FUN_004da1f0` goes through the units and lets those near the aim roll for evasion. A unit
 * is near when its distance from the screen center is at most `radius * focal / depth + spread`, where `spread`
 * is the radius of the aiming circle. The units of these values only agree at 1280x720:
 * - The unit's position comes from `FUN_00610430` in the HUD's virtual 1280x720 space.
 * - The screen center is `(DisplayWidth / 2, DisplayHeight / 2)`, in pixels.
 * - `focal` is `DisplayHeight / (2 * tan(fov / 2))` (`FUN_0040f670`), in pixels.
 * - `spread` is virtual: `FUN_004fe420` hands the same value to the aiming circle.
 *
 * At 3840x2160 a unit exactly under the crosshair counts as 1469 units away from it. Only a unit so close that it
 * fills the view passes, so evasion seems to stop working beyond some distance.
 *
 * How was this found?
 * The function logs "Avoidance success! unit_id:%d".
 *
 * Why it works:
 * The hook sits after all of these values are stored and before the loop over the units. It replaces the center
 * with the virtual one, (640, 360), and scales `focal` to 720 lines.
 *
 * That needs positions with the same scale on both axes. `FUN_00610430` divides x by the HUD's x scale and y by its y
 * scale, and with `hud: false` on an ultrawide screen the x scale is `W / 1280` instead of `H / 720`. Units then count
 * as closer to the center sideways than they are, 2x at 32:9. The second hook, right after the unit's position is
 * computed, scales x around the center by `xScale / yScale`. With equal scales it does nothing.
 *
 * Together they make the check compute what it does at 1280x720, with either HUD setting.
 *
 * @return void
 */
void fixEvasion() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D8 7D EC    D9 E8    DE E1    D8 4D E8    D9 5D EC    E8 ?? ?? ?? ??    33 F6",
        .offset = 0x0D
    };
    Utils::SignatureHook positionHook {
        .tag = "fixEvasion (position)",
        .signature = "8D B5 60 FF FF FF    E8 ?? ?? ?? ??    D9 85 64 FF FF FF    D8 65 B4",
        .offset = 0x0B
    };
    bool enable = yml.masterEnable && engine.displaySize != nullptr;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.ebp - 0x40) = 640.0f;
            *reinterpret_cast<f32*>(ctx.ebp - 0x4C) = 360.0f;
            *reinterpret_cast<f32*>(ctx.ebp - 0x50) *= 720.0f / engine.displaySize[1];
        }
    );
    Utils::injectHook(enable, module, positionHook,
        [](SafetyHookContext& ctx) {
            // EDI still holds the HyScreen the unit was projected with.
            f32 xScale = *reinterpret_cast<f32*>(ctx.edi + 0x88);
            f32 yScale = *reinterpret_cast<f32*>(ctx.edi + 0x8C);
            if (xScale == yScale) {
                return;
            }
            f32& x = *reinterpret_cast<f32*>(ctx.ebp - 0xA0);
            x = 640.0f + (x - 640.0f) * xScale / yScale;
        }
    );
}

/**
 * @brief Gives units that evade a shot the same head start at every frame rate, as they have at 30 FPS.
 *
 * @details
 * An evading unit starts its dodge as soon as `FUN_004da1f0` decides that it evades. The shooter fires later: the
 * attack (SlgSystemStateAttack) first needs four more frames to reach the state that fires, and then plays the start of
 * the fire animation in real time. The four frames are 133 ms at 30 FPS but 67 ms at 60 and 27 ms at 150, so at higher
 * frame rates the first bullet hits the unit before it has moved out of the way, for 30% of the damage. At 60 FPS that
 * happened to about half of the rifle shots in a test, at 30 FPS to almost none.
 *
 * How was this found?
 * The game logs "(Damage) AvoidanceCoeff" for a hit on an evading unit. Counting frames from the evasion check to the
 * first damage gives four frames plus a constant time, for rifles and the sniper rifle at 30, 60 and 150 FPS.
 *
 * Why it works:
 * `FUN_004d82c0` is the state that calls `FUN_004da1f0`. Its last step clears the state's running flag from EBX = 0
 * (`[state+0xC]`), which moves the attack on. The hook sits right before that store and sets EBX to 1 to stay in the
 * state for another frame, which repeats only this store. `[state+0x10]` counts the frames held: the game clears it
 * when it enters a state, and this state does not use it.
 *
 * `[attack+0x220]` lists the units the shot affects. It is emptied before each shot, and until the shot is fired only
 * an evasion adds to it, so a shot that nobody evades is not held.
 *
 * The time step is 2 at 30 FPS and 1 at 60, so four frames at 30 FPS last `4 * 2 / step` frames. The four that pass
 * anyway are subtracted, which leaves 0 at 30 FPS, 4 at 60 and 16 at 150.
 *
 * @return void
 */
void fixEvasionTiming() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 87 E4 00 00 00    89 58 0C    8B 8C 24 74 01 00 00",
        .offset = 0
    };
    // FUN_004bf8f0 counts a delay down with `fld [edi+0x148]; fsub [step]; fstp [edi+0x148]`.
    std::string stepSignature = "D9 87 48 01 00 00    D8 25 ?? ?? ?? ??    D9 9F 48 01 00 00";
    uintptr_t countdown = Utils::patternScan(module.address, stepSignature);
    if (countdown == 0) {
        LOG("Did not find the time step");
        return;
    }
    static const f32* step = *reinterpret_cast<f32**>(countdown + 0x08);
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            uintptr_t affected = **reinterpret_cast<uintptr_t**>(ctx.edi + 0x220);
            i32& held = *reinterpret_cast<i32*>(*reinterpret_cast<uintptr_t*>(ctx.edi + 0xE4) + 0x10);
            if (*reinterpret_cast<i32*>(affected + 0x18) > 0 && held < std::lround(4.0f * (2.0f / *step - 1.0f))) {
                held++;
                ctx.ebx = 1;
            }
        }
    );
}

/**
 * @brief Ends the move of an enemy tank that has stood still for 15 seconds, so that the enemy turn goes on.
 *
 * @details
 * `FUN_004d1170` moves enemy tanks. It waits without a limit until the tank lies still before it turns and at the end,
 * while it turns, and while it drives against something it cannot climb. A tank that never gets out of there holds up the
 * enemy turn for ever.
 *
 * How was this found?
 * The step of the move is at `[state+0x130]`: 1 waits for ten updates in which the tank lies still (`[unit+0xae8]`), 2
 * turns, 4 drives, 5 waits for the same ten updates and 6 is the end. Holding `[unit+0xae8]` at 0 stops the turn for good.
 * Steps 7 and 8 belong to a vehicle that has a limit of its own.
 *
 * Why it works:
 * All steps pass the hook once per update, right before the function tests for the end. The hook writes what the game
 * does when a tank has no way to its target (`0x004d12be`), and the ten updates. The order that started the move takes any
 * end of it as done and never asks whether the tank has arrived. In normal turns no tank stood still for longer than 3
 * seconds.
 *
 * @return void
 */
void fixStuckEnemyTank() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "83 BE 30 01 00 00 05    75 28",
        .offset = 0
    };
    // The time step, in 1/60 s. See `fixEvasionTiming`.
    static const f32* timeStep = resolveOperand<f32>("D9 87 48 01 00 00    D8 25 ?? ?? ?? ??    D9 9F 48 01 00 00", 0x08);
    Utils::injectHook(yml.masterEnable && timeStep != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            static uintptr_t lastState = 0;
            static f32 lastX = 0.0f, lastZ = 0.0f, still = 0.0f;
            uintptr_t state = ctx.esi;
            uintptr_t unit = *reinterpret_cast<uintptr_t*>(state + 0x118);
            i32& step = *reinterpret_cast<i32*>(state + 0x130);
            f32 x = *reinterpret_cast<f32*>(unit + 0xf0);
            f32 z = *reinterpret_cast<f32*>(unit + 0xf8);
            if (state != lastState || step == 0 || step > 5 || std::fabs(x - lastX) > 3.0f || std::fabs(z - lastZ) > 3.0f) {
                lastState = state;
                lastX = x;
                lastZ = z;
                still = 0.0f;
                return;
            }
            still += *timeStep;
            if (still >= 15.0f * 60.0f) {
                spdlog::info("fixStuckEnemyTank : ended the move of a tank that stood still (step {})", step);
                *reinterpret_cast<i32*>(state + 0x138) = 1;
                step = 5;
                *reinterpret_cast<u32*>(unit + 0xae8) = 10;
                still = 0.0f;
            }
        }
    );
}

/**
 * @brief Spreads shots as widely at every resolution as at 1280x720.
 *
 * @details
 * `FUN_00492d00` turns each shot that flies straight by a random angle. `FUN_00493070` gives it the spread radius,
 * the weapon's radius reduced by the shooter's accuracy, in the HUD's 1280x720 units: `FUN_004fe420` sizes the
 * aiming circle with the same formula. The function then picks a random point inside that radius around the screen
 * center (`HyScreen +0x60`/`+0x64`) and unprojects it into the shot's direction, but both of these work in pixels.
 * The angle shrinks as the resolution grows: a radius of 100 is at most 7.4 degrees at 1280x720 and 2.5 degrees at
 * 3840x2160 (vertical FOV 50).
 *
 * SlgUnitStateAttack, SlgUnitStateIntercept (both `FUN_004bf020`) and SlgUnitStateAttackVehicle (`FUN_004c2170`,
 * `FUN_004c24c0`) call it for every bullet and shell, whichever side fires. Grenades, explosive tank shells, mortar
 * lances and flames do not use it.
 *
 * How was this found?
 * The function logs "[ORDER_LOG]: Shot Radius(%f) Chg(%f => %f)".
 *
 * Why it works:
 * The hook sits right after the radius is stored and scales it from 720 lines to `DisplayHeight`. The unprojection
 * uses the vertical FOV for both axes, so one factor is right for every aspect ratio, with or without the centered HUD.
 * Without it the aiming circle is drawn stretched on ultrawide, but the shots still spread in a true circle.
 *
 * @return void
 */
void fixShotSpread() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D9 5C 24 1C    8B 3D ?? ?? ?? ??    83 C4 08    85 FF    74 ??    8B 8F D0 01 00 00",
        .offset = 4
    };
    Utils::injectHook(yml.masterEnable && engine.displaySize != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.esp + 0x1C) *= engine.displaySize[1] / 720.0f;
        }
    );
}

namespace {
    uintptr_t moveUnit;     ///< `FUN_0048af70`: moves the unit in ECX by the vector at EAX. 1 on the stack leaves out gravity.

    /// Sets a unit down on ground that is at most 0.75 units below it. Inline assembly is not allowed in a lambda.
    void setDown(uintptr_t unit) {
        f32 way[4] = { 0.0f, -0.75f, 0.0f, 0.0f };
        __asm {
            push 1
            lea eax, way
            mov ecx, unit
            call moveUnit
        }
    }
}

/**
 * @brief Keeps soldiers from falling through the ground at the end of a ladder.
 *
 * @details
 * `SlgSystemStateClimbLadder` (`FUN_004ddc70`) puts a soldier at the other end of the ladder, with the feet exactly on the
 * floor that `FUN_004cf2c0` finds there. On sloping ground the round lower end of the physics controller then already
 * touches the ground beside the feet. The first updates only pull the soldier down, and he sinks in until nothing holds
 * him any more. The longer an update, the deeper it pulls him, so it happens most at 30 FPS, the length of this mod's step.
 *
 * How was this found?
 * On the map of chapter 15a (`vmap_set_018_00.mxe`), soldiers fell every time at the lower end of one ladder and at the
 * upper end of two others.
 *
 * Why it works:
 * The first hook sits at the call that places the controller (`FUN_0048b040`) and puts the soldier 0.75 units higher,
 * about a twentieth of his height. That is enough for the steepest of these places. The second one sits right after it and
 * sets him down with the game's own move (`FUN_0048af70`), which stops at the ground. The game moves him again only when the
 * screen is clear, so without this he would drop in plain sight. Both sides use this code.
 *
 * @return void
 */
void fixLadders() {
    Utils::SignatureHook placeHook {
        .tag = __func__,
        .signature = "8D 44 24 20    8B F7    E8 ?? ?? ?? ??    EB 32",
        .offset = 6
    };
    Utils::SignatureHook placedHook {
        .tag = __func__,
        .signature = "E8 ?? ?? ?? ??    85 C0    74 25    6A 00    68",
        .offset = 0
    };
    std::string moveSignature = "53    8B DC    83 EC 08    83 E4 F0    83 C4 04    55    8B 6B 04    89 6C 24 04    8B EC    83 EC 20    83 B9 C0 02 00 00 00";
    moveUnit = Utils::patternScan(module.address, moveSignature);
    if (moveUnit == 0) {
        LOG("Did not find the move of a unit");
        return;
    }
    Utils::injectHook(yml.masterEnable, module, placeHook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.eax + 0x04) += 0.75f;
        }
    );
    Utils::injectHook(yml.masterEnable, module, placedHook,
        [](SafetyHookContext& ctx) {
            setDown(ctx.edi);
        }
    );
}

/**
 * @brief Lets soldiers walk up the fallen plate on Marmota's End at every frame rate.
 *
 * @details
 * The player's soldiers stand only on ground up to 30 degrees steep. The controller tests the triangle where each move
 * ends and takes the move back if it is steeper. The first strip of the fallen plate has 31.08 degrees and is up to 3
 * units wide. A soldier runs 54 units per second. At 30 FPS a move is 1.8 units long and sometimes ends behind the strip, at
 * 144 FPS it hardly ever does, and the soldier stops there as if at a wall.
 *
 * How was this found?
 * `FUN_00486ef0` creates a soldier's controller (`FUN_00579690`) with the angle 0x1555, 65536 being a full turn, whose
 * cosine it gets from `FUN_00416320`. The strip is triangle 5 of the map's `vm022_col_h03.cvd`.
 *
 * Why it works:
 * The hook sits at the call of `FUN_00416320` and replaces its argument with 31.25 degrees. Nothing else on the plate is
 * steeper than 30 degrees. Other maps have ground between the two angles as well, so they keep the limit of the game.
 *
 * The map is the number in the name of its file, `vmap_set_022_00.mxe`, which `FUN_004dc2a0` loads. It is always known
 * here: only units of the side `[0x0174a1f0]` get a controller. The battle's constructor (`FUN_00481050`) sets that to
 * -1, and `FUN_004dbe50` sets the player's side from the record that holds the map number. Battles that are started,
 * loaded or follow another one all go through both. The computer's soldiers have no controller and so no limit.
 *
 * @return void
 */
void fixMarmotaRamp() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "68 55 15 00 00    DD 5C 24 5C    D9 87 F4 00 00 00    D8 44 24 34    D9 84 24 98 00 00 00    DC 0D ?? ?? ?? ??    "
                     "DE C1    DD 5C 24 64    D9 87 F8 00 00 00    DD 5C 24 6C    E8",
        .offset = 0x30
    };
    static uintptr_t* gameInfo = nullptr;
    if (yml.masterEnable) {
        // `mov edi, [gameInfo]; mov ecx, [edi+0x13b4]; mov edx, [ecx+0xc]; mov ecx, [edx+0x18]`: the number for the file name.
        gameInfo = resolveOperand<uintptr_t>("8B 3D ?? ?? ?? ??    8B 8F B4 13 00 00    8B 51 0C    8B 4A 18", 0x02);
    }
    Utils::injectHook(gameInfo != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            uintptr_t battle = *reinterpret_cast<uintptr_t*>(*gameInfo + 0x13B4);
            if (*reinterpret_cast<i32*>(*reinterpret_cast<uintptr_t*>(battle + 0x0C) + 0x18) == 22) {
                *reinterpret_cast<i32*>(ctx.esp) = 0x1639;
            }
        }
    );
}

/**
 * @brief Keeps the mouse from steering and driving the player's tank.
 *
 * @details
 * The tank adds the raw mouse movement to the direction of the stick or the keys. Turning the camera while driving pulls
 * the tank to one side of the map, always the same one, and makes it faster. The mouse alone drives it as well, and that
 * costs action points.
 *
 * How was this found?
 * `FUN_00570ac0` stores the mouse movement of an update at `0x0198a38c` and `0x0198a390`. Besides the cameras, the map
 * cursor and the aim, only the tank reads it: at the start of a move (`FUN_004cf500`) and in every update of one
 * (`FUN_004d0540`). By then the stick is already turned into a direction in the world, the mouse is not. The same
 * functions for soldiers do not read it.
 *
 * Why it works:
 * `fldz` replaces the four loads, so the mouse adds nothing. The cameras and the aim read it themselves.
 *
 * @return void
 */
void fixTankMouse() {
    Utils::SignaturePatch startPatch {
        .tag = "fixTankMouse (start)",
        .signature = "D9 05 ?? ?? ?? ??    D9 5D D0    D9 05 ?? ?? ?? ??    D9 5D D4    D9 07",
        .patch = "D9 EE 90 90 90 90    D9 5D D0    D9 EE 90 90 90 90"
    };
    Utils::SignaturePatch drivePatch {
        .tag = "fixTankMouse (drive)",
        .signature = "D9 05 ?? ?? ?? ??    D9 5C 24 64    D9 05 ?? ?? ?? ??    D9 5C 24 68    D9 44 24 24    D8 44 24 64",
        .patch = "D9 EE 90 90 90 90    D9 5C 24 64    D9 EE 90 90 90 90"
    };
    Utils::injectPatch(yml.masterEnable, module, startPatch);
    Utils::injectPatch(yml.masterEnable, module, drivePatch);
}

/**
 * @brief Adds the mouse to a held direction while aiming.
 *
 * @details
 * With a direction held on the left stick or its keys, moving the mouse on the same axis stopped the aim or moved it twice
 * as far.
 *
 * How was this found?
 * `FUN_00507a00` (soldiers) and `FUN_0050a140` (tanks) turn the aim twice in an update: for a held direction, then for the
 * mouse. Both times the functions that turn it (`FUN_00502b80` and `FUN_00502cc0`, `FUN_0050ab50` and `FUN_0050ad30`)
 * multiply the angle by the stick and the mouse (`0x0198a38c` and `0x0198a390`) together.
 *
 * Why it works:
 * The mouse is 0 while the held direction is handled, and the left stick (pad `+0xb4` and `+0x8c`) while the mouse is. The
 * hooks are before the first part (`0x00507b53`, `0x0050a321`), between them (`0x00507eaf`, `0x0050a670`) and behind the
 * second (`0x00507fce`, `0x0050a778`). The last one of soldiers is skipped if nothing turned, and then nothing is set to 0.
 *
 * @return void
 */
void fixAimWithBoth() {
    static f32* mouse = nullptr;    // two values: side and height
    static std::array<f32, 2> moved;
    static std::array<f32, 2> stick;
    static bool stickHidden = false;
    constexpr auto hideMouse = [] {
        moved = { mouse[0], mouse[1] };
        mouse[0] = mouse[1] = 0.0f;
    };
    constexpr auto hideStick = [](uintptr_t pad) {
        mouse[0] = moved[0];
        mouse[1] = moved[1];
        stickHidden = pad != 0 && (moved[0] != 0.0f || moved[1] != 0.0f);
        if (stickHidden) {
            stick[0] = std::exchange(*reinterpret_cast<f32*>(pad + 0xb4), 0.0f);
            stick[1] = std::exchange(*reinterpret_cast<f32*>(pad + 0x8c), 0.0f);
        }
    };
    constexpr auto showStick = [](uintptr_t pad) {
        if (stickHidden) {
            *reinterpret_cast<f32*>(pad + 0xb4) = stick[0];
            *reinterpret_cast<f32*>(pad + 0x8c) = stick[1];
            stickHidden = false;
        }
    };
    Utils::SignatureHook soldierStart {
        .tag = "fixAimWithBoth (soldier, start)",
        .signature = "6A 04    6A 00    8B CE    C7 44 24 20 00 00 00 00    E8 ?? ?? ?? ??    DD 05"
    };
    Utils::SignatureHook soldierMouse {
        .tag = "fixAimWithBoth (soldier, mouse)",
        .signature = "BF 01 00 00 00    85 F6    0F 84 ?? ?? ?? ??    D9 05 ?? ?? ?? ??    D9 5C 24 40",
        .offset = 0x05
    };
    Utils::SignatureHook soldierEnd {
        .tag = "fixAimWithBoth (soldier, end)",
        .signature = "8B C3    E8 ?? ?? ?? ??    B8 01 00 00 00    89 83 A8 01 00 00    89 83 9C 01 00 00"
    };
    Utils::SignatureHook tankStart {
        .tag = "fixAimWithBoth (tank, start)",
        .signature = "6A 04    57    8B 7C 24 1C    8B CF    89 5C 24 18    E8"
    };
    Utils::SignatureHook tankMouse {
        .tag = "fixAimWithBoth (tank, mouse)",
        .signature = "BB 01 00 00 00    85 FF    0F 84 ?? ?? ?? ??    D9 05 ?? ?? ?? ??    D9 5C 24 20",
        .offset = 0x05
    };
    Utils::SignatureHook tankEnd {
        .tag = "fixAimWithBoth (tank, end)",
        .signature = "8B 7C 24 10    57    E8 ?? ?? ?? ??    85 FF    75 30"
    };
    if (yml.masterEnable) {
        mouse = resolveOperand<f32>(soldierMouse.signature, 0x0F);
    }
    // From the end to the start, so that nothing is hidden for good if one of them is not found.
    bool soldier = Utils::injectHook(mouse != nullptr, module, soldierEnd, [](SafetyHookContext& ctx) { showStick(ctx.esi); });
    soldier = Utils::injectHook(soldier, module, soldierMouse, [](SafetyHookContext& ctx) { hideStick(ctx.esi); });
    Utils::injectHook(soldier, module, soldierStart, [](SafetyHookContext& ctx) { hideMouse(); });
    bool tank = Utils::injectHook(mouse != nullptr, module, tankEnd,
        [](SafetyHookContext& ctx) { showStick(*reinterpret_cast<uintptr_t*>(ctx.esp + 0x14)); });
    tank = Utils::injectHook(tank, module, tankMouse, [](SafetyHookContext& ctx) { hideStick(ctx.edi); });
    Utils::injectHook(tank, module, tankStart, [](SafetyHookContext& ctx) { hideMouse(); });
}

/**
 * @brief Lets the mouse turn the view from cover.
 *
 * @details
 * While L2, R2, F1 or F2 is held behind cover, only the right stick and its keys moved the view. They also stopped short of
 * its limits.
 *
 * How was this found?
 * `FUN_004e9410` updates this view. `FUN_005710c0` gives it the right stick, side and height, at `[esp+0x30]`. The normal
 * camera (`FUN_0044d2a0`) adds the mouse to that (`0x0198a38c` and `0x0198a390`), this one did not. The angles are at
 * `+0x278` and `+0x27c`, their limits at `+0x280` and `+0x284`. A step that would pass a limit was dropped.
 *
 * Why it works:
 * The first hook adds the mouse as the normal camera does, so it turns both by the same angle. The other two have the new
 * angle in ECX and stop it at its limit. The x87 registers are in use there.
 *
 * @return void
 */
void fixCoverView() {
    static f32* mouse = nullptr;
    Utils::SignatureHook mouseHook {
        .tag = "fixCoverView (mouse)",
        .signature = "8D 44 24 34    E8 ?? ?? ?? ??    E8 ?? ?? ?? ??    85 C0    74 17    8D B7 80 00 00 00",
        .offset = 0x09
    };
    Utils::SignatureHook sideHook {
        .tag = "fixCoverView (side)",
        .signature = "8B 8F 78 02 00 00    03 C8    89 4C 24 14    DB 44 24 14",
        .offset = 0x08
    };
    Utils::SignatureHook heightHook {
        .tag = "fixCoverView (height)",
        .signature = "8B 8F 7C 02 00 00    03 C8    89 4C 24 18    DB 44 24 18",
        .offset = 0x08
    };
    constexpr auto limit = [](uintptr_t& angle, i32 end) {
        angle = std::clamp(static_cast<i32>(angle), -end, end);
    };
    if (yml.masterEnable) {
        // `FUN_00570ac0` stores it: `fld [eax+0x30]; pop edi; fstp [mouse]`.
        mouse = resolveOperand<f32>("D9 40 30    5F    D9 1D ?? ?? ?? ??    5E    D9 40 34", 0x06);
    }
    Utils::injectHook(mouse != nullptr, module, mouseHook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.esp + 0x30) += mouse[0];
            *reinterpret_cast<f32*>(ctx.esp + 0x34) += mouse[1];
        }
    );
    Utils::injectHook(yml.masterEnable, module, sideHook,
        [](SafetyHookContext& ctx) { limit(ctx.ecx, *reinterpret_cast<i32*>(ctx.edi + 0x280)); });
    Utils::injectHook(yml.masterEnable, module, heightHook,
        [](SafetyHookContext& ctx) { limit(ctx.ecx, *reinterpret_cast<i32*>(ctx.edi + 0x284)); });
}

/**
 * @brief Keeps the command mode eye marks where a 16:9 screen puts them.
 *
 * @details
 * The eye marks of the command cursor (SlgInterfaceEyeMarkSpriteParts) are placed by three projections of
 * the main 3D screen whose pixel x is stored as the mark's translation (`+0xc0`, applied by `FUN_00516360` in
 * the HUD's virtual space): one in `FUN_00517120` and two in `FUN_00517280`. A fourth state
 * (`FUN_00517460`) projects through a temporary virtual 1280x720 screen and needs nothing.
 *
 * The 3D view is Hor+, so a point that is at pixel `x` on a 16:9 screen of the same height is at
 * `x + (W - W169) / 2` on the full-width screen, while the HUD it is drawn in starts at the same 16:9 offset.
 *
 * How was this found?
 * Each site pushes `&outX` (`[ebp-8]`, `[ebp-0xc]`, `[ebp-0x10]`) for the projection `FUN_0080fba0` and
 * copies it into `+0xc0` after the call. The hooks sit right after each call.
 *
 * Why it works:
 * Subtracting `(W - W169) / 2` from the projected x gives the value a 16:9 screen of the same height
 * produces, which the centered HUD then places at the same spot over the 3D view.
 *
 * @return void
 */
void fixEyeMarks() {
    // outX is at [ebp-8], [ebp-0xc] and [ebp-0x10] respectively.
    Utils::SignatureHook state1 {
        .tag = "fixEyeMarks (state 1)",
        .signature = "8D 55 E0    8D 7D F4    E8 ?? ?? ?? ??    8B 55 FC    8B 42 08    85 C0    74 ??    6A 00    68",
        .offset = 0x0B
    };
    Utils::SignatureHook state5a {
        .tag = "fixEyeMarks (state 5a)",
        .signature = "8D 55 E0    8D 7D F0    E8 ?? ?? ?? ??    8B 55 FC    8B 42 08    85 C0    0F 84",
        .offset = 0x0B
    };
    Utils::SignatureHook state5b {
        .tag = "fixEyeMarks (state 5b)",
        .signature = "8D 55 D0    8D 7D F4    E8 ?? ?? ?? ??    8B 45 FC    8B 40 08    85 C0",
        .offset = 0x0B
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, state1,
        [](SafetyHookContext& ctx) { *reinterpret_cast<f32*>(ctx.ebp - 0x08) -= hudOffset(); });
    Utils::injectHook(enable, module, state5a,
        [](SafetyHookContext& ctx) { *reinterpret_cast<f32*>(ctx.ebp - 0x0C) -= hudOffset(); });
    Utils::injectHook(enable, module, state5b,
        [](SafetyHookContext& ctx) { *reinterpret_cast<f32*>(ctx.ebp - 0x10) -= hudOffset(); });
}

/**
 * @brief Keeps the 3D pieces of the HUD (CP and AP gauges and the like) where a 16:9 screen puts them.
 *
 * @details
 * `FUN_0058a810` places the 3D model parts of every VlInterfaceDraw (CP and AP gauges, the gravepost, the
 * radar window frame) by unprojecting a fixed screen x at the part's depth through the main 3D screen. The
 * unprojection is relative to the screen center, which moves from `W169 / 2` to `W / 2` with the full-width
 * box, so the parts drift left of the centered HUD by `(W - W169) / 2`.
 *
 * How was this found?
 * On the fixed-position branch (`+0xa8 == 0`) the part's `+0x80`/`+0x84` are loaded into ECX/EDX and stored
 * as the point to unproject (`mov [ebp-0x20], ecx; mov [ebp-0x1c], edx`) before `FUN_0080f530`.
 *
 * Why it works:
 * Adding `(W - W169) / 2` to x keeps its distance from the screen center, so the unprojected point is exactly
 * where a 16:9 screen of the same height puts it.
 *
 * @return void
 */
void fixHudModels() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 88 80 00 00 00    8B 90 84 00 00 00    89 4D E0    89 55 E4    D9 80 88 00 00 00",
        .offset = 0x0C
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            f32 shift = hudOffset();
            if (shift == 0.0f) {
                return;
            }
            f32 x = std::bit_cast<f32>(static_cast<u32>(ctx.ecx));
            ctx.ecx = std::bit_cast<u32>(x + shift);
        }
    );
}

/**
 * @brief Stops the command mode camera from scrolling past the top and bottom map edges.
 *
 * @details
 * `FUN_00513850` (SlgCommandCursor) sets the camera clamp margins from the FOV: the X extent
 * `[esi+0xe8] = 2 * d * tan(fov / 2)` and the Z extent `[esi+0xec] = [esi+0xe8] * vpH / vpW`. It treats the
 * vertical FOV as horizontal, so the Z extent follows the screen aspect: at 32:9 it is half its 16:9 value and
 * the camera scrolls further toward the top and bottom map edges.
 *
 * How was this found?
 * The two fields are written only by the cursor constructor and `FUN_00513850`, and read only by
 * `FUN_005130b0`, right after it calls `FUN_00513850` (`fld [esi+0xe8]` ... `fld [esi+0xec]`), to build the clamp
 * box `[min + e/2, max - e/2]`.
 *
 * Why it works:
 * Raising the Z extent to `[esi+0xe8] * 9 / 16` before it is read gives exactly the 16:9 margin. The X margin
 * is left as is, `fixCommandMapEdges` keeps a wider view on the map.
 *
 * @return void
 */
void fixCommandCursor() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D9 86 E8 00 00 00    DD 05 ?? ?? ?? ??    DC C9    D9 C9    D9 5D FC    D9 86 EC 00 00 00",
        .offset = 0
    };
    bool enable = yml.masterEnable;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            if (!screen.ultrawide) {
                return;
            }
            f32 extentX = *reinterpret_cast<f32*>(ctx.esi + 0xE8);
            f32& extentZ = *reinterpret_cast<f32*>(ctx.esi + 0xEC);
            extentZ = (std::max)(extentZ, extentX * 9.0f / 16.0f);
        }
    );
}

/**
 * @brief Keeps the edge of the drawn command map out of an ultrawide view.
 *
 * @details
 * The drawn map (`vm???_opr.hmd`) is a flat model that ends a little outside of what a 16:9 screen can show. A wider
 * view reaches past its left or right edge, where only bare paper and a few trees are drawn. The unmodified game never
 * gets there, it draws 16:9 with black bars.
 *
 * The camera now stops where the edge of the map meets the edge of the screen. The cursor keeps its own, unchanged
 * limits and moves away from the middle of the screen instead. Some maps are narrower than a 32:9 view. The camera then
 * stays over their middle, with the same strip of paper on both sides. On some of them even the ground ends there and the
 * screen stayed black, so the screen is cleared to the color of the paper while the camera is high above the ground: on
 * the map, and on the way between the map and a unit.
 *
 * The unit list covers the left part of the screen, and picking a unit in it moves the cursor there. While the list is
 * open, the camera therefore goes past the edge of the map as far as it takes to keep the cursor to the right of the list.
 *
 * How was this found?
 * `FUN_0044d4d0` (SlgCameraSystem, mode 3 at `+0x38c` is the command map) picks the point to look at: the cursor,
 * limited by `FUN_00513210`, or a unit while the enemy moves. The hook sits where these paths meet, x is at `[ebp-0x40]`.
 * The interface manager holds the map's draw object at `+0x108`, that one its model data at `+0xa4`. The model has a
 * single node, with its place at `+0x1c` and its box, 8 corners, at `+0x1c` of the node itself.
 * The manager is also the root of the windows: `+0x20` is the first child, `+0x1c` the next one with the same parent,
 * `+0x50` the number. Window 4 (SlgInterfacePhase) holds one SlgInterfaceForce for each side, 5 and 6, and `+0x90` of
 * that is its unit list, 0 when closed. The cursor keeps a stack of places from `+0x100` on, the top is at `+0x1c0`.
 * `FUN_005cce80` sets the clear color, `+0xa4` of the renderer, to black before every frame. The height of the camera is
 * at `+0x64` of the camera object at `+0x90` of SlgCameraSystem: 2800 on the map, below 100 at a unit.
 *
 * Why it works:
 * The camera looks straight down and no map is turned, so half the view is `extentX / 2 * W / H` wide, with the X extent
 * `[cursor+0xe8]` that `fixCommandCursor` describes. The edges lie up to 33 below the point looked at, 2800 below the
 * camera, and the camera leans by 1 degree. Together that shows at most 1.4 % more, hence the factor.
 *
 * The list ends 187 left of the middle of a 1280x720 screen. The cursor stays within 130, so the unit's icon is clear of it.
 *
 * @return void
 */
void fixCommandMapEdges() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "83 BE A4 03 00 00 01    7C ??    D9 86 60 01 00 00",
        .offset = 0
    };
    // Right after `mov dword ptr [eax+0xa4], 0xff000000`, eax is the renderer.
    Utils::SignatureHook clearHook {
        .tag = "fixCommandMapEdges (clear)",
        .signature = "C7 80 A4 00 00 00 00 00 00 FF    75 04    33 F6    EB 07",
        .offset = 0x0A
    };
    static uintptr_t* battleCamera = resolveOperand<uintptr_t>("89 3D ?? ?? ?? ??    D9 97 70 05 00 00", 0x02);
    static uintptr_t* commandCursor = resolveOperand<uintptr_t>("8B 0D ?? ?? ?? ??    83 FA 02    75 19    8B 15", 0x02);
    static uintptr_t* interfaceManager = resolveOperand<uintptr_t>(
        "A1 ?? ?? ?? ??    89 77 64    3B C3    74 06    89 B0 08 01 00 00", 0x01);
    bool enable = yml.masterEnable && battleCamera != nullptr && commandCursor != nullptr && interfaceManager != nullptr;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            if (!screen.ultrawide || *commandCursor == 0 || *reinterpret_cast<i32*>(ctx.esi + 0x38C) != 3) {
                return;
            }
            // Manager, draw object, model data, node list. Each is 0 until the map is loaded.
            uintptr_t map = *interfaceManager;
            for (uintptr_t offset : { 0x108, 0xA4, 0x54 }) {
                map = map != 0 ? *reinterpret_cast<uintptr_t*>(map + offset) : 0;
            }
            if (map == 0) {
                return;
            }
            f32 place = **reinterpret_cast<f32**>(map + 0x1C);
            f32* corners = *reinterpret_cast<f32**>(*reinterpret_cast<uintptr_t*>(map + 0x14) + 0x1C);
            f32 left = corners[0];
            f32 right = corners[0];
            for (i32 i = 1; i < 8; i++) {
                left = (std::min)(left, corners[i * 4]);
                right = (std::max)(right, corners[i * 4]);
            }
            f32 halfView = *reinterpret_cast<f32*>(*commandCursor + 0xE8) * 0.5f * screen.width / screen.height * 1.015f;
            f32 lowest = place + left + halfView;
            f32 highest = place + right - halfView;
            f32& x = *reinterpret_cast<f32*>(ctx.ebp - 0x40);
            x = lowest < highest ? std::clamp(x, lowest, highest) : (lowest + highest) * 0.5f;

            uintptr_t phase = *reinterpret_cast<uintptr_t*>(*interfaceManager + 0x20);
            while (phase != 0 && *reinterpret_cast<i32*>(phase + 0x50) != 4) {
                phase = *reinterpret_cast<uintptr_t*>(phase + 0x1C);
            }
            uintptr_t side = phase != 0 ? *reinterpret_cast<uintptr_t*>(phase + 0x20) : 0;
            for (; side != 0; side = *reinterpret_cast<uintptr_t*>(side + 0x1C)) {
                i32 number = *reinterpret_cast<i32*>(side + 0x50);
                if ((number == 5 || number == 6) && *reinterpret_cast<uintptr_t*>(side + 0x90) != 0) {
                    i32 top = *reinterpret_cast<i32*>(*commandCursor + 0x1C0);
                    f32 cursorX = *reinterpret_cast<f32*>(*commandCursor + 0x100 + top * 0x10);
                    x = (std::min)(x, cursorX + *reinterpret_cast<f32*>(*commandCursor + 0xE8) * 130.0f / 720.0f);
                }
            }
        }
    );
    Utils::injectHook(enable, module, clearHook,
        [](SafetyHookContext& ctx) {
            uintptr_t camera = screen.ultrawide && *battleCamera != 0 ? *reinterpret_cast<uintptr_t*>(*battleCamera + 0x90) : 0;
            if (camera != 0 && *reinterpret_cast<f32*>(camera + 0x64) > 1000.0f) {
                *reinterpret_cast<u32*>(ctx.eax + 0xA4) = 0xFFBFB8AB;    // The paper grain drawn over it brightens it to the paper
            }
        }
    );
}

/**
 * @brief Lets the command mode cursor select a unit from the same distance at every resolution.
 *
 * @details
 * On the command map the cursor selects the nearest unit or other map object within 18 of it. `FUN_005305c0` measures
 * that distance on the projected positions (`FUN_0080fba0`), which are in pixels, so 18 is only right at 720 lines.
 * At 3840x2160 the cursor has to be three times closer to the unit than at 1280x720.
 * The same radius decides when the cursor lets go: while it does not move, `FUN_00513620` puts it back on the unit.
 *
 * How was this found?
 * `FUN_005305c0` compares the squared distance with the object's `+0x90`. Only the object's constructor
 * `FUN_00530960` writes it (`fld [ebp+0xc]; fmul st(0), st(0); fstp [eax+0x90]`), and both of its callers pass 18.
 *
 * Why it works:
 * The hook sits right before the radius is squared. Scaling the radius by `DisplayHeight / 720` makes it cover the
 * same part of the screen as at 1280x720. The 3D view is Hor+, so this holds on ultrawide screens too.
 *
 * @return void
 */
void fixCommandSelection() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D9 45 0C    DC C8    D9 98 90 00 00 00    5D    C2 0C 00",
        .offset = 0
    };
    Utils::injectHook(yml.masterEnable && engine.displaySize != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.ebp + 0x0C) *= engine.displaySize[1] / 720.0f;
        }
    );
}

/**
 * @brief Renders the talk scene portrait panels at the 16:9 scale.
 *
 * @details
 * Talk scene panels render a portrait camera into a region of the scene capture and show that region as a
 * panel. `FUN_00636920` sets the camera's viewport, center and zoom, and `FUN_0062ea80` the panel's UVs, from
 * the virtual panel rect scaled by `k = boxW / 1280` on both axes (`fild [boxW]; fdiv qword [1280.0]`). With
 * the full-width box `k = W / 1280`, so the render rects reach `0.5625 * W` rows: twice the 16:9 resolution.
 *
 * The Order and Potential cut-ins (SlgOrderProduction, SlgPotentialProduction) show a talk system portrait the
 * same way: the production renders it through VlTalkEventSystem (`FUN_0062fab0`, `FUN_00636fe0`) and
 * `FUN_0046e4d0` scales the cell's UV rect by `fx = boxW * 1024 / (sqW * 1280)` and `fy = boxW * 1024 /
 * (sqH * 1280)`, the same `k` in render-target pixels.
 *
 * How was this found?
 * Both panel functions compute `k` with the same two instructions and apply it to x and y alike; the panel quad
 * is displayed in the HUD's virtual space, so `k` cancels on screen. `FUN_0046e4d0` loads `boxW` (`mov reg,
 * [boxW]`) and multiplies its divisor by the same `1280.0` (`fmul qword [0x0091b198]`) for each axis.
 *
 * Why it works:
 * Pointing the `boxW` and `1280.0` operands of all three at `boxH` and the double `720.0` (the constant the UI
 * table divides by) gives `k = H / 720 = W169 / 1280`, the 16:9 value at the same height, for the camera, the
 * panel UVs and the cut-in cell alike. The panels then fit in `H` rows, and the cut-in samples exactly where the
 * portrait is rendered. They are patched together or not at all.
 *
 * @return void
 */
void fixTalkPanels() {
    std::string cameraSig = "DB 05 ?? ?? ?? ??    8B 43 14    DC 35 ?? ?? ?? ??    D9 5D E4    D9 45 E4    D9 C0";
    std::string uvSig = "DB 05 ?? ?? ?? ??    DC 35 ?? ?? ?? ??    D9 5D D0    D9 45 D0    D9 C0    D9 45 D8";
    std::string tableSig = "DB 05 ?? ?? ?? ??    8B 4D F4    5F    89 1D ?? ?? ?? ??    DC 35 ?? ?? ?? ??    5E    5B    "
                           "D9 1D ?? ?? ?? ??    64 89 0D 00 00 00 00    8B E5    5D    C3";
    // FUN_0046e4d0's x and y scales: `mov reg, [boxW]; mov [ebp-0x20], reg; <static init guard>; fild [ebp-0x20];
    // fmul qword [1024.0]; fild [sqW or sqH]; fmul qword [1280.0]; fdivp`.
    std::string cellXSig = "8B 15 ?? ?? ?? ??    89 55 E0    84 1D ?? ?? ?? ??    75 21    09 1D ?? ?? ?? ??    89 5D FC    "
                           "E8 ?? ?? ?? ??    68 ?? ?? ?? ??    E8 ?? ?? ?? ??    8B 4D 08    83 C4 04    89 7D FC    "
                           "DB 45 E0    DC 0D ?? ?? ?? ??    DB 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    DE F9";
    std::string cellYSig = "A1 ?? ?? ?? ??    89 45 E0    84 1D ?? ?? ?? ??    75 25    09 1D ?? ?? ?? ??    "
                           "C7 45 FC 03 00 00 00    E8 ?? ?? ?? ??    68 ?? ?? ?? ??    E8 ?? ?? ?? ??    8B 4D 08    83 C4 04    "
                           "89 7D FC    83 7D 10 00    DB 45 E0    DC 0D ?? ?? ?? ??    DB 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    DE F9";
    bool enable = yml.masterEnable && screenStruct.boxHeight != nullptr;
    if (!enable) {
        return;
    }
    uintptr_t camera = Utils::patternScan(module.address, cameraSig);
    uintptr_t uv = Utils::patternScan(module.address, uvSig);
    uintptr_t table = Utils::patternScan(module.address, tableSig);
    uintptr_t cellX = Utils::patternScan(module.address, cellXSig);
    uintptr_t cellY = Utils::patternScan(module.address, cellYSig);
    if (camera == 0 || uv == 0 || table == 0 || cellX == 0 || cellY == 0) {
        LOG("{} : Did not find the panel scale, the cut-in cell scale or the UI table; not patched", __func__);
        return;
    }
    auto operand = [](uintptr_t addr) { return *reinterpret_cast<uintptr_t*>(addr); };
    uintptr_t boxW = reinterpret_cast<uintptr_t>(screenStruct.boxWidth);
    uintptr_t boxH = reinterpret_cast<uintptr_t>(screenStruct.boxHeight);
    // fdiv qword [720.0] of the table's y scale.
    uintptr_t div720 = operand(table + 0x12);
    uintptr_t div1280 = operand(camera + 0x0B);
    uintptr_t sqW = reinterpret_cast<uintptr_t>(screenStruct.squareWidth);
    uintptr_t sqH = reinterpret_cast<uintptr_t>(screenStruct.squareHeight);
    bool layout = operand(camera + 0x02) == boxW && operand(uv + 0x02) == boxW && operand(uv + 0x08) == div1280 &&
        operand(table + 0x02) == boxH &&
        operand(cellX + 0x02) == boxW && operand(cellX + 0x3D) == sqW && operand(cellX + 0x43) == div1280 &&
        operand(cellY + 0x01) == boxW && operand(cellY + 0x44) == sqH && operand(cellY + 0x4A) == div1280;
    bool constants = *reinterpret_cast<f64*>(div1280) == 1280.0 && *reinterpret_cast<f64*>(div720) == 720.0;
    if (!layout || !constants) {
        LOG("{} : Unexpected operands; not patched", __func__);
        return;
    }
    widePatches.push_back(pointerPatch(camera + 0x02, boxH));
    widePatches.push_back(pointerPatch(camera + 0x0B, div720));
    widePatches.push_back(pointerPatch(uv + 0x02, boxH));
    widePatches.push_back(pointerPatch(uv + 0x08, div720));
    widePatches.push_back(pointerPatch(cellX + 0x02, boxH));
    widePatches.push_back(pointerPatch(cellX + 0x43, div720));
    widePatches.push_back(pointerPatch(cellY + 0x01, boxH));
    widePatches.push_back(pointerPatch(cellY + 0x4A, div720));
    uintptr_t base = reinterpret_cast<uintptr_t>(module.address);
    LOG("{} : Found camera scale @ {:s}+{:x}, UV scale @ {:s}+{:x}, cut-in cell scale @ {:s}+{:x}", __func__,
        module.name, camera - base, module.name, uv - base, module.name, cellX - base);
}

/**
 * @brief Installs a mid-function hook at an address resolved earlier from pristine code.
 *
 * @details
 * Two hooks whose signatures overlap each other's stolen bytes cannot both be found by scanning after the
 * first is installed, so their addresses are resolved first and hooked here.
 *
 * @return true if the hook was installed.
 */
template <typename Func>
bool hookAt(const std::string& tag, uintptr_t addr, Func&& callback) {
    static std::vector<SafetyHookMid> hooks;
    SafetyHookMid hook = safetyhook::create_mid(reinterpret_cast<void*>(addr), callback);
    bool hooked = static_cast<bool>(hook);
    hooks.push_back(std::move(hook));
    uintptr_t relAddr = addr - reinterpret_cast<uintptr_t>(module.address);
    spdlog::info("{} : {} @ {:s}+{:x}", tag, hooked ? "Hooked" : "Failed to hook", module.name, relAddr);
    return hooked;
}

/**
 * @brief Locates the engine objects several fixes share, from the pristine code.
 *
 * @details
 * - **Scene server and current scene context.** VlInterfaceDraw slots 25 and 26 (`FUN_005882e0`,
 *   `FUN_00588300`) load the ShEnvServer singleton, read its env 1 and store it as the current context.
 * - **DisplayWidth/Height.** The X anchor resolver's `fld [DisplayWidth]`, read before `fixTextLayout`
 *   redirects that operand.
 * - **VlSimpleMovie** singleton, from the instruction that stores it.
 * - **The talk cut camera manager**, from `FUN_005d11b0`'s lookup of the envs it renders into cuts.
 * - **The D3D9 device**, from the final composite's own `device->Clear` (vtable `+0xac`).
 * - **The virtual pads**, from the final composite's `mov edx, [index]; mov eax, [pads + edx * 4]`, which
 *   `fixMovieBars` hooks later.
 * - **The save/load overlay's black quad helper** `FUN_00402f90`.
 * - **FUN_007f7190**, which appends a sprite quad to a 2D command, from the HySprite layer emitter's call.
 *
 * A failure disables only the fixes that need that object, and is logged.
 *
 * @return void
 */
void resolveShared() {
    if (!yml.masterEnable) {
        return;
    }
    auto scan = [](std::string sig) { return Utils::patternScan(module.address, sig); };
    auto operand = [](uintptr_t addr) { return *reinterpret_cast<uintptr_t*>(addr); };
    auto target = [](uintptr_t call) { return call + 5 + *reinterpret_cast<i32*>(call + 1); };

    uintptr_t env = scan("A1 ?? ?? ?? ??    8B 88 84 00 00 00    89 0D ?? ?? ?? ??    C3    "
                         "CC CC CC CC CC CC CC CC CC CC CC CC CC CC    A1 ?? ?? ?? ??    8B 80 84 00 00 00    56    A3");
    if (env != 0 && operand(env + 0x01) == operand(env + 0x21) && operand(env + 0x0D) == operand(env + 0x2D)) {
        engine.sceneServer = reinterpret_cast<uintptr_t*>(operand(env + 0x01));
        engine.currentEnv = reinterpret_cast<uintptr_t*>(operand(env + 0x0D));
    }
    else {
        LOG("Did not find the scene server and the current scene context");
    }

    uintptr_t anchor = scan("A8 01    74 0A    D9 05 ?? ?? ?? ??    8B E5    5D    C3    D9 05 ?? ?? ?? ??    DC 0D");
    if (anchor != 0 && operand(anchor + 0x06) == operand(anchor + 0x10)) {
        engine.displaySize = reinterpret_cast<f32*>(operand(anchor + 0x06));
    }
    else {
        LOG("Did not find DisplayWidth");
    }

    uintptr_t movie = scan("8D 86 B4 00 00 00    BF ?? ?? ?? ??    89 35 ?? ?? ?? ??    D9 5D FC");
    engine.movie = movie != 0 ? reinterpret_cast<uintptr_t*>(operand(movie + 0x0D)) : nullptr;

    // FUN_005d11b0's cut lookup: `mov edx, [cuts]; test edx, edx; je; mov eax, [edx+0x64]; xor ecx, ecx; test eax, eax; je`.
    uintptr_t cuts = scan("8B 15 ?? ?? ?? ??    85 D2    0F 84 ?? ?? ?? ??    8B 42 64    33 C9    85 C0    0F 84");
    engine.talkCuts = cuts != 0 ? reinterpret_cast<uintptr_t*>(operand(cuts + 0x02)) : nullptr;
    if (cuts == 0) {
        LOG("Did not find the talk cut cameras");
    }

    uintptr_t quad = scan("55    8B EC    D9 45 1C    83 EC 50    DC 0D ?? ?? ?? ??    56");
    uintptr_t quadCall = scan("56    57    52    50    E8 ?? ?? ?? ??    80 7C 24 27 00");
    if (quad != 0 && quadCall != 0 && target(quadCall + 0x04) == quad) {
        drawBlackQuad = reinterpret_cast<DrawBlackQuadFn>(quad);
    }
    else {
        LOG("Did not find the black quad helper");
    }

    // The final composite blanks the back buffer with `mov eax, [device]; ... push 0xff000000; push 7; push 0; push 0;
    // push eax; mov eax, [edx+0xac]; call eax`: Clear(0, nullptr, target | depth | stencil, black, z, 0).
    uintptr_t clear = scan("A1 ?? ?? ?? ??    D9 45 E4    8B 10    57    51    33 FF    D9 1C 24    68 00 00 00 FF    6A 07    "
                           "57    57    50    8B 82 AC 00 00 00    FF D0");
    if (clear != 0) {
        engine.device = reinterpret_cast<IDirect3DDevice9**>(operand(clear + 0x01));
    }
    else {
        LOG("Did not find the D3D9 device");
    }

    uintptr_t pads = scan("D9 1C 24    E8 ?? ?? ?? ??    8B 15 ?? ?? ?? ??    8B 04 95 ?? ?? ?? ??    33 F6    3B C7");
    if (pads != 0) {
        engine.activePad = reinterpret_cast<u32*>(operand(pads + 0x0A));
        engine.pads = reinterpret_cast<uintptr_t*>(operand(pads + 0x11));
    }

    uintptr_t layer = scan("52    0B D9    56    89 9C 24 A8 00 00 00    E8 ?? ?? ?? ??    8B 7C 24 30");
    uintptr_t emit = scan("8B 44 24 04    8B 40 04    83 EC 08    53    8B 5C 24 18    55    8B 6C 24 18    48    56    57    83 F8 0E");
    if (layer != 0 && emit != 0 && target(layer + 0x0B) == emit) {
        emitQuad = reinterpret_cast<EmitQuadFn>(emit);
    }
    else {
        LOG("Did not find the sprite quad emitter");
    }
}

/**
 * @brief Draws two arrows near the top right corner of the 16:9 box, while an enemy turn runs faster.
 *
 * @details
 * Under the bar of the command points, where neither the map nor the view of a unit shows anything. The viewport is the
 * whole back buffer here, see `fixMovieBars`. Clear sets no render state.
 */
void drawFastForwardSign(IDirect3DDevice9* device) {
    D3DVIEWPORT9 view;
    if (device == nullptr || FAILED(device->GetViewport(&view))) {
        return;
    }
    LONG width = static_cast<LONG>(view.Width);
    LONG height = static_cast<LONG>(view.Height);
    LONG boxWidth = (std::min)(width, height * 16 / 9);
    LONG boxHeight = (std::min)(height, width * 9 / 16);
    LONG half = boxHeight / 72;     // of an arrow's height, which is also how wide it is
    LONG edge = (std::max)(half / 6, 1L);
    LONG x = (width + boxWidth) / 2 - half * 5;
    LONG y = (height - boxHeight) / 2 + half * 11;
    auto draw = [&](LONG border, D3DCOLOR color) {
        std::vector<D3DRECT> rows;
        for (LONG left : { x, x + half + edge * 3 }) {
            for (LONG row = -half - border; row <= half + border; row++) {
                rows.push_back({ left - border, y + row, left + half + border * 2 - std::abs(row) + 1, y + row + 1 });
            }
        }
        device->Clear(static_cast<DWORD>(rows.size()), rows.data(), D3DCLEAR_TARGET, color, 1.0f, 0);
    };
    draw(edge, D3DCOLOR_ARGB(0xFF, 0, 0, 0));
    draw(0, D3DCOLOR_ARGB(0xFF, 0xFF, 0xFF, 0xFF));
}

/**
 * @brief Draws black bars beside movies in the final composite, and the sign of a faster enemy turn.
 *
 * @details
 * The final composites (`FUN_0056c2c0` and its copy `FUN_00584610`) clear the back buffer, draw the scene
 * render target over it and then the PC save/load overlay. With the full-width box the scene covers the whole
 * screen, so a movie has nothing at its sides but whatever the scene drew there. Every gameplay movie (OPENING,
 * STAFFROLL, EV*) plays through VlSimpleMovie, which draws a 1280x720 virtual quad that the centered HUD puts in
 * the 16:9 box. It plays while `[movie+0x84]` and `[movie+0x94]` are set.
 *
 * Everything else keeps the full width. (Talk scenes could be framed the same way, gated on VlTalkEventSystem's
 * `+0x2f8` "talk sequence running" flag; the book menu needs no bars, its page targets are black outside the
 * spread.)
 *
 * How was this found?
 * Both composites load `mov edx, [0x0198a3c4]` right after the scene quad call and before the overlay, with an
 * empty x87 stack and the full back-buffer viewport still set. A few instructions earlier they blank the whole
 * back buffer with `device->Clear(0, nullptr, 7, 0xff000000, z, 0)`.
 *
 * Why it works:
 * The 3D is Hor+ with its center at `W / 2`, so the middle `W169` columns are exactly the vanilla 16:9 image.
 * Clearing `[0, OX)` and `[OX + W169, W)` to black with the same call, limited to those two rectangles, reproduces
 * the vanilla framing. Clear sets no render state, so the game's state tracking is untouched.
 *
 * @return void
 */
void fixMovieBars() {
    Utils::SignatureHook composite {
        .tag = "fixMovieBars (composite)",
        .signature = "D9 1C 24    E8 ?? ?? ?? ??    8B 15 ?? ?? ?? ??    8B 04 95 ?? ?? ?? ??    33 F6    3B C7",
        .offset = 8
    };
    Utils::SignatureHook composite2 {
        .tag = "fixMovieBars (composite 2)",
        .signature = "D9 1C 24    E8 ?? ?? ?? ??    8B 15 ?? ?? ?? ??    8B 04 95 ?? ?? ?? ??    83 C4 20    33 F6    3B C7",
        .offset = 8
    };
    bool enable = yml.masterEnable && engine.movie != nullptr && engine.device != nullptr;
    auto bars = [](SafetyHookContext& ctx) {
        if (FixedStep::fastForward) {
            drawFastForwardSign(*engine.device);
        }
        if (!screen.ultrawide) {
            return;
        }
        // Movies are centered by the HUD fix; without it they are stretched over the full width.
        uintptr_t movie = engine.movie != nullptr ? *engine.movie : 0;
        bool playing = screen.hudCentred && movie != 0 &&
            *reinterpret_cast<i32*>(movie + 0x84) != 0 && *reinterpret_cast<uintptr_t*>(movie + 0x94) != 0;
        if (!playing) {
            return;
        }
        IDirect3DDevice9* device = *engine.device;
        LONG w = static_cast<LONG>(screen.width);
        LONG h = static_cast<LONG>(screen.height);
        LONG left = static_cast<LONG>(std::floor(screen.offset169));
        LONG right = static_cast<LONG>(std::ceil(screen.offset169 + screen.width169));
        if (device == nullptr || left <= 0) {
            return;
        }
        D3DRECT rects[2] = { { 0, 0, left, h }, { right, 0, w, h } };
        device->Clear(2, rects, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0xFF, 0, 0, 0), 1.0f, 0);
    };
    Utils::injectHook(enable, module, composite, bars);
    Utils::injectHook(enable, module, composite2, bars);
}

/**
 * @brief Makes the book menu's page-turn mesh show the centered 16:9 spread of the page.
 *
 * @details
 * The book menu (EsdInterfaceMain) renders its pages into the square page render targets and turns pages
 * with a mesh (`val_in_page.hmd`, the only CnFrameBufTexModel) that samples them. Its constructor runs
 * `FUN_006c4dc0` once to map the mesh's PS3 UVs onto the PC render target: `u = u0 * us` with
 * `us = (2050 / 1280) * boxW / sqW` at `[ebp-0x10]`. The mesh is a centered perspective model, so with the Hor+
 * view it covers the middle `W169` columns, where the centered HUD puts the page content, but its UVs cover the
 * full width: the turning page shows the spread squeezed 2x at 32:9.
 *
 * How was this found?
 * The UV loop reads the source floats from `[this+0x4c]` (four per vertex, u0 first) and the vertex count from
 * the model (`[[[model+0x54]+0x60]+0x14]`); the hook sits after the loop's cache-key test, where ESI is the
 * model and EDI this.
 *
 * Why it works:
 * Pre-biasing the source as `u0' = u0 * W169 / boxW + OX / (us * sqW)` makes the game's own loop produce
 * `u = (OX + u0 * (2050 / 1280) * W169) / sqW`, the centered sub-rect the page content occupies.
 *
 * @return void
 */
void fixBookPageMesh() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 56 54    8B 9E B0 00 00 00    8B 42 60    8B 77 4C",
        .offset = 0
    };
    bool enable = yml.masterEnable && yml.hud && screenStruct.boxWidth != nullptr;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            if (!screen.hudCentred) {
                return;
            }
            f32 us = *reinterpret_cast<f32*>(ctx.ebp - 0x10);
            f32* source = *reinterpret_cast<f32**>(ctx.edi + 0x4C);
            uintptr_t model = *reinterpret_cast<uintptr_t*>(ctx.edi + 0x48);
            if (!(us > 0.0f) || source == nullptr || model == 0) {
                return;
            }
            uintptr_t mesh = *reinterpret_cast<uintptr_t*>(model + 0x54);
            uintptr_t vertices = mesh != 0 ? *reinterpret_cast<uintptr_t*>(mesh + 0x60) : 0;
            i32 count = vertices != 0 ? *reinterpret_cast<i32*>(vertices + 0x14) : 0;
            if (count <= 0) {
                return;
            }
            f32 scale = screen.width169 / static_cast<f32>(*screenStruct.boxWidth);
            f32 bias = screen.offset169 / (us * static_cast<f32>(*screenStruct.squareWidth));
            for (i32 i = 0; i < count; i++) {
                source[4 * i] = source[4 * i] * scale + bias;
            }
        }
    );
}

/// A HySprite vertex as the layer emitter writes it.
struct SpriteVertex {
    f32 x, y, z;
    u32 color;  ///< ABGR.
    f32 u, v;
};

/**
 * @brief Extends full-screen sprite fills and the sniper-scope mask to the screen edges.
 *
 * @details
 * Every VlInterface menu and HUD screen draws its 2D art as HySprite layers, each emitted as one quad in
 * virtual 1280x720 units by `FUN_007e17d0`. With the centered HUD a layer meant to cover the screen covers only
 * the 16:9 box. A census of every layer in the 292 sprite banks of the game and its DLC finds two kinds of
 * full-width layers:
 * - **Fills** (dimmers, fades, flashes, bands): they use a tiny atlas region (du <= 0.1875) or are tinted
 *   black.
 * - **Art** (the paper and briefing backgrounds, the training background): du >= 0.75. These stay 16:9.
 * The one exception is the sniper-scope mask (`val_in_target.hsp` anim 4, layer 3): a full-texture 1280x720
 * quad with a transparent round hole. It must cover the whole screen, but stretching it would make the hole an
 * ellipse.
 *
 * Four dimmers are also placed a few units off in the game's own art, so they miss an edge at every resolution, 16:9
 * included. The one behind the Objectives screen (`val_in_action.hsp` anim 37, layer 2) is 1288x728 at (-5, -9): it ends
 * at y 719 and leaves a bright line of `H / 720` pixels at the bottom. The others are in briefings:
 * `vif_briefing_016_0` (9 units short on the right, 11 at the bottom), `vif_briefing_205_0` (5 and 4) and
 * `vif_briefing_205_1` (2 on the left, 2 at the bottom).
 *
 * How was this found?
 * `call FUN_007f7190` (cmd, vertices) at `0x007e1d70` is the one point where a layer's corners and its world
 * matrix (the current env's top matrix) are both known. Screen-space envs have bit 0x8000 set in
 * `[[env+0x170]+0x30]`.
 *
 * Why it works:
 * In a screen-space env with the centered map, the visible screen spans virtual `xl = 640 - 640 * W / W169` to
 * `xr = 640 + 640 * W / W169`. A layer whose world rect spans 0..1280 (within 12 units):
 * - **Fill** (du <= 0.2, or near-black and du < 0.7): its left and right edges move to `xl` and `xr`. If it also spans
 *   0..720 (within 12 units), its top and bottom edges move to 0 and 720.
 * - **Scope mask** (full UV, exactly 0..1280 x 0..720): two extra quads made of its edge texel column cover
 *   `[xl, 0]` and `[1280, xr]`, so the hole keeps its shape.
 * - **Art**: unchanged.
 * Without the centered map (16:9, or `hud: false`) `xl` and `xr` are 0 and 1280, and only the fills change.
 *
 * @return void
 */
void fixFullscreenSprites() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "52    0B D9    56    89 9C 24 A8 00 00 00    E8 ?? ?? ?? ??    8B 7C 24 30",
        .offset = 0x0B
    };
    bool enable = yml.masterEnable && emitQuad != nullptr && engine.currentEnv != nullptr && engine.displaySize != nullptr;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            uintptr_t env = *engine.currentEnv;
            uintptr_t state = env != 0 ? *reinterpret_cast<uintptr_t*>(env + 0x170) : 0;
            if (state == 0 || (*reinterpret_cast<u32*>(state + 0x30) & 0x8000) == 0) {
                return;
            }
            uintptr_t scr = *reinterpret_cast<uintptr_t*>(env + 0x5C);
            if (scr == 0 || (screen.hudCentred && !centredMap(scr, env))) {
                return;
            }
            f32 dw = engine.displaySize[0];
            f32 center = dw / 2.0f - *reinterpret_cast<f32*>(scr + 0x80);
            f32 half = dw / (2.0f * *reinterpret_cast<f32*>(scr + 0x88));
            f32 xl = center - half;
            f32 xr = center + half;
            if (!screen.hudCentred && (std::fabs(xl) >= 0.5f || std::fabs(xr - 1280.0f) >= 0.5f)) {
                return;
            }
            uintptr_t stack = *reinterpret_cast<uintptr_t*>(env + 0x1E0);
            f32* m = stack != 0 ? *reinterpret_cast<f32**>(stack + 0x1C) : nullptr;
            if (m == nullptr || std::fabs(m[1]) >= 1e-4f || std::fabs(m[4]) >= 1e-4f || !(m[0] > 1e-4f) || !(m[5] > 0.0f)) {
                return;
            }
            uintptr_t cmd = *reinterpret_cast<uintptr_t*>(ctx.esp);
            SpriteVertex* v = *reinterpret_cast<SpriteVertex**>(ctx.esp + 4);
            f32 xw[4];
            f32 yw[4];
            for (u32 i = 0; i < 4; i++) {
                xw[i] = v[i].x * m[0] + v[i].y * m[4] + v[i].z * m[8] + m[12];
                yw[i] = v[i].x * m[1] + v[i].y * m[5] + v[i].z * m[9] + m[13];
            }
            f32 x0 = (std::min)((std::min)(xw[0], xw[1]), (std::min)(xw[2], xw[3]));
            f32 x1 = (std::max)((std::max)(xw[0], xw[1]), (std::max)(xw[2], xw[3]));
            std::array<u32, 2> left{};
            std::array<u32, 2> right{};
            u32 lefts = 0;
            u32 rights = 0;
            for (u32 i = 0; i < 4; i++) {
                if (std::fabs(xw[i] - x0) < 0.5f && lefts < 2) {
                    left[lefts++] = i;
                }
                else if (std::fabs(xw[i] - x1) < 0.5f && rights < 2) {
                    right[rights++] = i;
                }
            }
            if (lefts != 2 || rights != 2 || !(x0 <= 12.0f && x1 >= 1268.0f)) {
                return;
            }
            auto localX = [m](f32 world, const SpriteVertex& p) { return (world - m[12] - p.y * m[4] - p.z * m[8]) / m[0]; };
            f32 uL = (v[left[0]].u + v[left[1]].u) / 2.0f;
            f32 uR = (v[right[0]].u + v[right[1]].u) / 2.0f;
            f32 du = std::fabs(uR - uL);
            f32 vMin = (std::min)((std::min)(v[0].v, v[1].v), (std::min)(v[2].v, v[3].v));
            f32 vMax = (std::max)((std::max)(v[0].v, v[1].v), (std::max)(v[2].v, v[3].v));
            f32 y0 = (std::min)((std::min)(yw[0], yw[1]), (std::min)(yw[2], yw[3]));
            f32 y1 = (std::max)((std::max)(yw[0], yw[1]), (std::max)(yw[2], yw[3]));

            bool mask = du >= 0.99f && vMax - vMin >= 0.99f && std::fabs(x0) < 1.0f && std::fabs(x1 - 1280.0f) < 1.0f &&
                std::fabs(y0) < 1.0f && std::fabs(y1 - 720.0f) < 1.0f;
            if (mask && xl <= -0.5f) {
                std::array<SpriteVertex, 4> leftPad{};
                std::array<SpriteVertex, 4> rightPad{};
                for (u32 i = 0; i < 4; i++) {
                    leftPad[i] = v[i];
                    rightPad[i] = v[i];
                    leftPad[i].u = uL + 0.002f * (uR - uL);
                    rightPad[i].u = uR - 0.002f * (uR - uL);
                }
                for (u32 i : left) {
                    leftPad[i].x = localX(xl, v[i]);
                    rightPad[i].x = localX(x1, v[i]);
                }
                for (u32 i : right) {
                    leftPad[i].x = localX(x0, v[i]);
                    rightPad[i].x = localX(xr, v[i]);
                }
                emitQuad(cmd, leftPad.data(), 4, 4, 0);
                emitQuad(cmd, rightPad.data(), 4, 4, 0);
                return;
            }

            bool dark = true;
            for (u32 i = 0; i < 4; i++) {
                u32 c = v[i].color;
                if ((c & 0xFF) > 2 || ((c >> 8) & 0xFF) > 2 || ((c >> 16) & 0xFF) > 2) {
                    dark = false;
                }
            }
            if (!(du <= 0.2f || (dark && du < 0.7f))) {
                return;
            }
            for (u32 i : left) {
                v[i].x = localX((std::min)(x0, xl - 1.0f), v[i]);
            }
            for (u32 i : right) {
                v[i].x = localX((std::max)(x1, xr + 1.0f), v[i]);
            }
            if (y0 <= 12.0f && y1 >= 708.0f) {
                for (u32 i = 0; i < 4; i++) {
                    f32 y = yw[i] - y0 < y1 - yw[i] ? (std::min)(y0, -1.0f) : (std::max)(y1, 721.0f);
                    v[i].y += (y - yw[i]) / m[5];
                }
            }
        }
    );
}

/**
 * @brief Stops the game from crashing in the message about a failed Direct3D call.
 *
 * @details
 * `FUN_0081ff40` writes a debug message with the name of what failed. It takes the name from a table of 11 (`0x0097b97c`),
 * but the refresh of a render target's copy in main memory (`FUN_004047c0`) reports number 11, one behind the end. What is
 * there is not an address. Unless something happens to be loaded at it, the game crashes instead of going on without the
 * copy. Those copies are the largest things in memory, 900 MB at 7680x2160 (see [`fixRenderTargetCopies`]), and so the
 * first to fail.
 *
 * How was this found?
 * `0x004045ca` pushes 11. `0x0081ff62` reads the name with it, unchecked, and the message formats it with `%s`.
 *
 * Why it works:
 * The number is the only argument, at `[esp+4]` when the function starts. One without a name becomes 0, `NONE`.
 *
 * @return void
 */
void fixErrorMessage() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "33 C9    B8 FF FF 00 80    3B C2    74 0C    8B 04 CD",
        .offset = 0
    };
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            u32& kind = *reinterpret_cast<u32*>(ctx.esp + 4);
            if (kind > 10) {
                kind = 0;
            }
        }
    );
}

/**
 * @brief Stops the game from crashing when the player leaves it in exclusive full screen, for example with Alt+Tab.
 *
 * @details
 * `FUN_008256b0` presents a frame. It knows two errors, a lost device and one of the driver. On any other one it runs into
 * an `int3`, a breakpoint left in by the developers, which ends the game without a debugger. On Windows 11, Present returns
 * `E_FAIL` when another window comes to the front.
 *
 * How was this found?
 * The unmodified game crashed at `0x008256f0` with `0x80004005` in EAX at the first Alt+Tab.
 *
 * Why it works:
 * The device is still fine then, so only that frame is lost. With a `nop` the game goes on and waits until it is active
 * again. A lost device still takes its own branch and is reset.
 *
 * @return void
 */
void fixLeavingFullScreen() {
    Utils::SignaturePatch patch {
        .tag = __func__,
        .signature = "3D 68 08 76 88    74 06    CC    E9",
        .patch = "90",
        .patchOffset = 7
    };
    Utils::injectPatch(yml.masterEnable, module, patch);
}

/**
 * @brief Stops very small aim movements from going right or up, whatever their direction.
 *
 * @details
 * A soldier's aim is stored in 1/65536 of a turn. `FUN_00502b80` turns it by an amount to the side, `FUN_00502cc0` up and
 * down. Both scale the amount by the zoom, and one that is cut to 0 by that still moves by 1 in its direction. But an
 * amount that is 0 from the start is treated as a negative one, and moves by -1. Slow mouse movements at a low
 * sensitivity end there.
 *
 * How was this found?
 * `0x00502c54` compares the amount (`[ebp+8]`) with 0 and `0x00502c5e` jumps to the -1 for everything that is not above it.
 * `0x00502dad` does the same with ESI.
 *
 * Why it works:
 * With an amount of 0 the hooks continue behind both branches, so the aim stays where it is.
 *
 * @return void
 */
void fixSmallAim() {
    Utils::SignatureHook sideHook {
        .tag = "fixSmallAim (side)",
        .signature = "83 7D 08 00    8B 87 90 00 00 00    7E 05    01 70 04    EB 03    FF 48 04",
        .offset = 0
    };
    Utils::SignatureHook heightHook {
        .tag = "fixSmallAim (height)",
        .signature = "8B 87 90 00 00 00    85 F6    7E 04    FF 00    EB 0C    FF 08    EB 08",
        .offset = 0
    };
    static uintptr_t sideEnd = 0;
    static uintptr_t heightEnd = 0;
    if (yml.masterEnable) {
        sideEnd = Utils::patternScan(module.address, sideHook.signature) + 0x14;
        heightEnd = Utils::patternScan(module.address, heightHook.signature) + 0x1a;
    }
    Utils::injectHook(yml.masterEnable, module, sideHook,
        [](SafetyHookContext& ctx) {
            if (*reinterpret_cast<i32*>(ctx.ebp + 8) == 0) {
                ctx.eip = sideEnd;
            }
        }
    );
    Utils::injectHook(yml.masterEnable, module, heightHook,
        [](SafetyHookContext& ctx) {
            if (ctx.esi == 0) {
                ctx.eip = heightEnd;
            }
        }
    );
}

/**
 * @brief Counts the play time in the save list at every frame rate.
 *
 * @details
 * `FUN_006051d0` adds the time step to the play time (`[[0x01b83eb4]+4]+8`, 64 bits, in 1/60 s) as a whole number, and
 * drops the rest. Above 63 FPS the step is less than 1, so the clock stands still. At 40 FPS it loses a third.
 *
 * How was this found?
 * Seven states of the game call it once per update. The step (`0x01a7c5ac`) plus 0.05 is cut to an integer at
 * `0x0060520d` and stored at `[esp+8]`, and `0x00605211` adds that to the play time.
 *
 * Why it works:
 * The hook replaces the integer by the whole part of a running sum, and keeps the rest for the next update.
 *
 * @return void
 */
void fixPlayTime() {
    static const f32* timeStep = nullptr;
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 44 24 08    03 42 08    13 4A 0C",
        .offset = 0
    };
    if (yml.masterEnable) {
        timeStep = resolveOperand<f32>("D9 05 ?? ?? ?? ??    A1 ?? ?? ?? ??    DC 05 ?? ?? ?? ??    8B 50 04    33 C9", 0x02);
    }
    Utils::injectHook(timeStep != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            static f32 time = 0.0f;
            time += *timeStep;
            i32 whole = static_cast<i32>(time);
            time -= static_cast<f32>(whole);
            *reinterpret_cast<i32*>(ctx.esp + 8) = whole;
        }
    );
}

namespace {
    /// The world translation `fixEffects2d` shifted for one TexScreen draw, restored right after it.
    struct EffectShift {
        f32* top = nullptr;
        f32 x = 0.0f;
        f32 y = 0.0f;
    };
    thread_local EffectShift effectShift;
    /// The TexScreen corners are converted, so the draw may shift the screen origin.
    bool effectCornersHooked = false;
    /// FUN_00713b00, the Normal2d behaviour's slot 3 (`_abmTranslateNormal2d`).
    uintptr_t normal2dFn = 0;
    /// The anchor resolvers' flag table (`0x008919a0`, read by FUN_006ebdd0 and FUN_006ebe90), validated before use.
    const u32* anchorFlags = nullptr;
    /// Every hook the 16:9 box frame needs is installed: corners, draw, restore, Normal2d, Goal2d and its placement.
    bool effectUnit = false;

    /// How a TexScreen's corners are authored. The game's 165 TexScreens are 133 ScreenPoint, 20 Full, 1 FullUnflagged
    /// and 11 Box.
    enum class TexFrame : u8 {
        Legacy,         ///< Corners in pixels of the full screen.
        ScreenPoint,    ///< Mode 1: a projected point plus a size in screen fractions.
        Full,           ///< Covers 0..1 of the screen in flagged fractions.
        FullUnflagged,  ///< Covers 0..1280 x 0..720 in unflagged units.
        Box,            ///< Partial images and box-anchored pieces, laid out in the centered 16:9 box.
    };

    /// The current relative x of a TexScreen corner, as the corner loop reads it (`[this+0xf8+0x58*i]`).
    __forceinline f32 texRelX(uintptr_t tex, u32 corner) {
        return *reinterpret_cast<f32*>(tex + 0xF8 + 0x58 * corner);
    }

    /**
     * @brief Classifies a TexScreen from its own fields: mode `+0x3b0`, corner 0's X anchor index `+0x94` and width
     * flag `+0x98` (every shipped TexScreen uses one anchor and one set of flags for all four corners), and the
     * corners' relative x.
     *
     * @details
     * The corner loop (EBX) and the draw (ESI) call it with the same object and the same fields, so both always
     * agree. Box is returned only when the whole unit is installed: a Box node whose Normal2d/Goal2d moves stay in
     * full-screen units would land `(W - W169) / 2` to the right.
     */
    __forceinline TexFrame texFrame(uintptr_t tex) {
        if (anchorFlags == nullptr) {
            return TexFrame::Legacy;
        }
        u32 mode = *reinterpret_cast<u32*>(tex + 0x3B0);
        if (mode == 1) {
            return TexFrame::ScreenPoint;
        }
        if (mode != 0 && mode != 2) {
            return TexFrame::Legacy;   // mode 3 rotates the relative size by a matrix before the corner store
        }
        u32 xi = *reinterpret_cast<u32*>(tex + 0x94);
        if (xi >= 7) {
            return TexFrame::Legacy;
        }
        bool fraction = *reinterpret_cast<u32*>(tex + 0x98) != 0;
        f32 lo = texRelX(tex, 0);
        f32 hi = lo;
        for (u32 i = 1; i < 4; i++) {
            lo = (std::min)(lo, texRelX(tex, i));
            hi = (std::max)(hi, texRelX(tex, i));
        }
        if (xi == 0 && fraction && lo <= 0.001f && hi >= 0.999f) {
            return TexFrame::Full;
        }
        if (xi == 0 && !fraction && lo <= 8.0f && hi >= 1272.0f) {
            return TexFrame::FullUnflagged;
        }
        return effectUnit ? TexFrame::Box : TexFrame::Legacy;
    }

    /// How far an X anchor moves from a 16:9 screen of the same height to the full-width one: 0 for the left edge,
    /// `DW - W169` for the right edge, and half of that for every centered anchor (their `+-H*8/9` and `+-H*2/3` terms
    /// do not depend on the width).
    __forceinline f32 anchorShift(u32 flags, f32 dw, f32 w169) {
        return flags == 0 ? 0.0f : (flags & 1) != 0 ? dw - w169 : (dw - w169) / 2.0f;
    }

    /// Screen B (`[[0x0198a33c]+0x94]`), the main screen every scene context uses.
    uintptr_t screenB() {
        uintptr_t server = engine.sceneServer != nullptr ? *engine.sceneServer : 0;
        return server != 0 ? *reinterpret_cast<uintptr_t*>(server + 0x94) : 0;
    }
}

/**
 * @brief Places the effect system's screen-space overlays on the full screen and in the centered 16:9 box.
 *
 * @details
 * The Acrobata effect system draws its 2D overlays through the current scene context, which is screen B by
 * default. They are authored in pixels of DisplayWidth/Height but the screen-B map treats them as virtual units,
 * so they land at `OX + s * x`. With the centered HUD a full-screen overlay leaves the left `OX` pixels uncovered. At
 * 16:9 `OX` is 0, but above 1280x720 everything is still too large by `s` and too far to the lower right: at 3840x2160
 * the "CLICK" of a mine is outside the screen, and the emblem of a fallen soldier 3 times as large.
 * - **_abmTexScreen** (`FUN_00704580`, drawn by `FUN_00704cc0`): corners are an anchor (DisplayWidth/Height
 *   pixels, or a projected point) plus a relative size, flagged per axis as a fraction of the screen.
 * - **_abmTranslateNormal2d** (`FUN_00713b00`) writes a pixel translation, **_abmTranslateGoal2d**
 *   (`FUN_0070f0d0`) converts with `1280 / boxW` and `720 / boxH`.
 * - **_abmLensFlare** (`FUN_006ff5c0`) multiplies its pixel quads by the screen's 2D scale.
 *
 * How was this found?
 * The three 2D emitters of the effect code are `0x00704e7c` (TexScreen), `0x006ffe6a` (flare elements) and
 * `0x006ffff8` (glare). The corners are formed at `0x0070492b` (`fld [esp+0x14]; fadd [esp+0x50]`: relative plus
 * anchor), and the draw records the env's top matrix with each packet.
 *
 * Why it works:
 * The corners become virtual displacements (divided by `s`, flagged sizes included), and the screen origin is
 * subtracted once from the world translation for the draw and restored after it, so every placement
 * (Scale/Rotate/Goal2d/Normal2d in any order) lands in pixels as at 16:9: full-screen overlays cover 0..W.
 * Flare elements are re-centred on their lerp points and the glare quad converted to virtual units. At 16:9 all of this
 * comes down to the division by `s`, and at 1280x720 it changes nothing. [`scaledMap`] tells whether a screen needs it.
 *
 * The game's 165 TexScreens were classified from the shipped effect data: 133 ScreenPoint (mode 1, a projected
 * point plus a size in screen fractions), 20 Full (flagged 0..1), 1 FullUnflagged (0..1280 x 0..720) and 11 Box
 * (partial images and box-anchored pieces). `texFrame` recognizes each class from the TexScreen's own fields:
 * - **Full** keeps the full-screen conversion above: it covers 0..W.
 * - **FullUnflagged** stretches its 1280 units over the full width.
 * - **ScreenPoint** sizes its fractions from W169 instead of DisplayWidth, as on a 16:9 screen of the same height.
 * - **Box** pieces are laid out in the centered 16:9 box: their anchors lose the width the full screen added
 *   (`anchorShift`, from the anchor resolvers' flag table `0x008919a0`), and their Normal2d and Goal2d moves get
 *   the same correction (`0x00713b78`, and the end of `FUN_0070f0d0` at `0x0070f1ce`). This is all or nothing:
 *   Box is used only when every one of those hooks is installed (`effectUnit`).
 *
 * @return void
 */
void fixEffects2d() {
    bool enable = yml.masterEnable && engine.displaySize != nullptr;
    if (!enable) {
        return;
    }
    auto scan = [](std::string sig) { return Utils::patternScan(module.address, sig); };

    // The anchor resolvers' flag table: `mov eax, [eax*4 + table]` at the entry of FUN_006ebdd0.
    uintptr_t resolver = scan("8B 04 85 ?? ?? ?? ??    83 EC 08    85 C0    75 06    D9 EE    83 C4 08    C3    A8 01");
    if (resolver != 0) {
        const u32* table = *reinterpret_cast<const u32**>(resolver + 3);
        constexpr std::array<u32, 7> expected { 0x00, 0x01, 0x02, 0x16, 0x06, 0x1A, 0x0A };
        if (std::equal(expected.begin(), expected.end(), table)) {
            anchorFlags = table;
        }
    }
    if (anchorFlags == nullptr) {
        LOG("{} : Did not find the effect anchor table; effect overlays keep the full-screen frame", __func__);
    }

    // Corners, draw shift and restore: the last two signatures overlap each other's stolen bytes, so all three
    // are resolved before any is hooked, and installed restore first.
    uintptr_t corners = scan("D9 44 24 14    D8 44 24 50    D9 5F FC    D9 44 24 2C    D8 44 24 54    D9 1F    D9 57 04");
    uintptr_t draw = scan("8D 4E 34    6A 09    51    C6 40 6C 00    E8 ?? ?? ?? ??    83 C4 08");
    uintptr_t restore = scan("6A 09    51    C6 40 6C 00    E8 ?? ?? ?? ??    83 C4 08    83 BE B0 03 00 00 00");
    if (corners == 0 || draw == 0 || restore == 0) {
        LOG("{} : Did not find the TexScreen corners, draw and restore; effects not fixed", __func__);
        return;
    }
    bool restored = hookAt("fixEffects2d (restore)", restore + 0x0C,
        [](SafetyHookContext& ctx) {
            if (effectShift.top != nullptr) {
                effectShift.top[12] = effectShift.x;
                effectShift.top[13] = effectShift.y;
                effectShift.top = nullptr;
            }
        }
    );
    bool shifted = restored && hookAt("fixEffects2d (draw)", draw + 0x0A,
        [](SafetyHookContext& ctx) {
            // EBX = the current scene context, ESI = the TexScreen. The x87 stack is empty.
            effectShift.top = nullptr;
            if (!effectCornersHooked) {
                return;
            }
            uintptr_t context = *reinterpret_cast<uintptr_t*>(ctx.esi + 0x24);
            uintptr_t contextScreen = context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x9C) : 0;
            uintptr_t contextEnv = context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x94) : 0;
            if (!scaledMap(contextScreen, contextEnv)) {
                return;
            }
            uintptr_t drawScreen = *reinterpret_cast<uintptr_t*>(ctx.ebx + 0x5C);
            if (!scaledMap(drawScreen, ctx.ebx)) {
                return;   // drawn through a screen without the centered map: no shift
            }
            if (texFrame(ctx.esi) == TexFrame::Box) {
                return;   // Box corners and their Normal2d/Goal2d moves are already in the 16:9 box's virtual units
            }
            uintptr_t stack = *reinterpret_cast<uintptr_t*>(ctx.ebx + 0x1E0);
            f32* top = stack != 0 ? *reinterpret_cast<f32**>(stack + 0x1C) : nullptr;
            if (top == nullptr) {
                return;
            }
            effectShift = { top, top[12], top[13] };
            top[12] -= originX(drawScreen) / *reinterpret_cast<f32*>(drawScreen + 0x88);
            top[13] -= originY(drawScreen) / *reinterpret_cast<f32*>(drawScreen + 0x8C);
        }
    );
    bool texScreen = shifted && hookAt("fixEffects2d (corners)", corners,
        [](SafetyHookContext& ctx) {
            // EBX = the TexScreen; ESI = this corner's flags: [esi-4] X anchor index, [esi] x as a fraction,
            // [esi+8] y as a fraction. Two x87 values are live here: SSE arithmetic only, no calls returning in ST(0).
            uintptr_t scr = *reinterpret_cast<uintptr_t*>(ctx.esp + 0x6C);   // [[ebx+0x24]+0x9C]
            if (!scaledMap(scr, *reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(ctx.ebx + 0x24) + 0x94))) {
                return;
            }
            f32 s = *reinterpret_cast<f32*>(scr + 0x88);
            f32 t = *reinterpret_cast<f32*>(scr + 0x8C);
            f32 dw = engine.displaySize[0];
            f32 w169 = engine.displaySize[1] * (16.0f / 9.0f);   // the width resolver's 16:9 width (0x006ebe9c)
            f32 anchorX = *reinterpret_cast<f32*>(ctx.esp + 0x50);
            f32 anchorY = *reinterpret_cast<f32*>(ctx.esp + 0x54);
            f32& relX = *reinterpret_cast<f32*>(ctx.esp + 0x14);
            f32& relY = *reinterpret_cast<f32*>(ctx.esp + 0x2C);
            u32 xi = *reinterpret_cast<u32*>(ctx.esi - 4);
            bool fractionX = *reinterpret_cast<u32*>(ctx.esi) != 0;
            bool fractionY = *reinterpret_cast<u32*>(ctx.esi + 8) != 0;
            TexFrame frame = xi < 7 ? texFrame(ctx.ebx) : TexFrame::Legacy;
            u32 flags = frame != TexFrame::Legacy ? anchorFlags[xi] : 0;
            f32 x;
            switch (frame) {
            case TexFrame::ScreenPoint:
            case TexFrame::Box: {
                // As on a 16:9 screen of the same height: the anchor without the width the full screen added, and a
                // fraction of W169 instead of DW (sizes of a 16:9 or 4:3 width are unchanged).
                f32 shift = frame == TexFrame::Box ? anchorShift(flags, dw, w169) : 0.0f;
                f32 r = relX;
                if (fractionX && (flags & 0xC) == 0) {
                    r *= w169 / dw;
                }
                x = (anchorX - shift) / s + (fractionX ? r / s : r);
                break;
            }
            case TexFrame::FullUnflagged:
                x = anchorX / s + (fractionX ? relX / s : relX * dw / w169);
                break;
            default:
                x = anchorX / s + (fractionX ? relX / s : relX);
                break;
            }
            f32 y = anchorY / t + (fractionY ? relY / t : relY);
            relX = x - anchorX;
            relY = y - anchorY;
        }
    );
    effectCornersHooked = texScreen;
    if (!texScreen) {
        LOG("{} : TexScreen hooks incomplete; the remaining effect hooks are skipped", __func__);
        return;
    }

    Utils::SignatureHook tiling {
        .tag = "fixEffects2d (tiling)",
        .signature = "DE F9    D9 5C 24 04    D9 44 24 18    D9 C0    D8 4C 24 10",
        .offset = 6
    };
    Utils::injectHook(true, module, tiling,
        [](SafetyHookContext& ctx) {
            uintptr_t context = *reinterpret_cast<uintptr_t*>(ctx.esi + 0x24);
            uintptr_t scr = context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x9C) : 0;
            if (!scaledMap(scr, context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x94) : 0)) {
                return;
            }
            *reinterpret_cast<f32*>(ctx.esp + 0x18) /= *reinterpret_cast<f32*>(scr + 0x88);
            *reinterpret_cast<f32*>(ctx.esp + 4) /= *reinterpret_cast<f32*>(scr + 0x8C);
        }
    );

    Utils::SignatureHook normal2d {
        .tag = "fixEffects2d (normal2d)",
        .signature = "8B 45 08    50    8D 54 24 04    D9 5C 24 08    E8 ?? ?? ?? ??    83 C4 04    8B E5    5D    C2 08 00",
        .offset = 0x0C
    };
    normal2dFn = scan("55    8B EC    83 E4 F0    83 EC 10    8B D1    8B 42 30    83 78 0C 00");
    bool normal2dHooked = Utils::injectHook(true, module, normal2d,
        [](SafetyHookContext& ctx) {
            // ESI = this (FUN_006eaed0 calls slot 3 after `mov ecx, esi`, and FUN_00713b00 keeps ESI). ECX is not
            // reliably the descriptor: for a Y anchor index other than 0 or 1, FUN_006ebe60 leaves the float bits of
            // DH / 2 in it. v = {x, y, z} is at [esp+4]; the x87 stack is empty.
            uintptr_t self = ctx.esi;
            if (self == 0 || (normal2dFn != 0 && (*reinterpret_cast<uintptr_t**>(self))[3] != normal2dFn)) {
                return;
            }
            uintptr_t desc = *reinterpret_cast<uintptr_t*>(self + 0x30);
            if (desc == 0) {
                return;
            }
            uintptr_t context = *reinterpret_cast<uintptr_t*>(self + 0x24);
            uintptr_t contextScreen = context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x9C) : 0;
            uintptr_t scr = contextScreen != 0 ? contextScreen : screenB();
            if (!scaledMap(scr, context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x94) : 0)) {
                return;
            }
            f32 s = *reinterpret_cast<f32*>(scr + 0x88);
            f32 t = *reinterpret_cast<f32*>(scr + 0x8C);
            bool fractionX = *reinterpret_cast<u32*>(desc + 0x0C) != 0;
            bool fractionY = *reinterpret_cast<u32*>(desc + 0x1C) != 0;
            f32 relX = *reinterpret_cast<f32*>(desc + 0x24);
            f32 ux = fractionX ? 0.0f : relX;
            f32 uy = fractionY ? 0.0f : *reinterpret_cast<f32*>(desc + 0x2C);
            // With the whole unit, the move is laid out in the 16:9 box like the node's TexScreen (a Box node in all
            // shipped data): the anchor as on a 16:9 screen, and a width fraction of W169 instead of DW. Only for the
            // node's own (centered) scene-context screen, which is the screen its corners were converted for.
            f32 shift = 0.0f;
            u32 xi = *reinterpret_cast<u32*>(desc + 0x04);
            if (effectUnit && contextScreen != 0 && xi < 7) {
                u32 flags = anchorFlags[xi];
                f32 dw = engine.displaySize[0];
                f32 w169 = engine.displaySize[1] * (16.0f / 9.0f);
                shift = anchorShift(flags, dw, w169);
                if (fractionX && (flags & 0xC) == 0) {
                    shift += (dw - w169) * relX;
                }
            }
            f32* v = reinterpret_cast<f32*>(ctx.esp + 4);
            v[0] = (v[0] - ux - shift) / s + ux;
            v[1] = (v[1] - uy) / t + uy;
        }
    );

    Utils::SignatureHook goal2d {
        .tag = "fixEffects2d (goal2d)",
        .signature = "DC 3D ?? ?? ?? ??    D9 5C 24 0C    D9 47 60    D9 1E    D9 47 64",
        .offset = 0x0A
    };
    bool goal2dHooked = Utils::injectHook(true, module, goal2d,
        [](SafetyHookContext& ctx) {
            if (screen.hudCentred) {
                *reinterpret_cast<f32*>(ctx.esp + 8) = *reinterpret_cast<f32*>(ctx.esp + 0x0C);
            }
        }
    );

    // The end of FUN_0070f0d0, after both components of the move are converted (`fadd [esi+4]; fstp [esi+4]`) and before
    // the SEH frame is restored (`mov fs:[0], ecx`).
    Utils::SignatureHook goal2dBox {
        .tag = "fixEffects2d (goal2d box)",
        .signature = "8B 4C 24 10    5B    D8 46 04    D9 5E 04    64 89 0D 00 00 00 00    83 C4 18    C3",
        .offset = 0x0B
    };
    bool goal2dBoxHooked = Utils::injectHook(true, module, goal2dBox,
        [](SafetyHookContext& ctx) {
            // ESI = the move just converted (this+0x50 from FUN_0070f010, a local from FUN_0070ef50), EDI = the
            // behaviour, EDX = the keyframe descriptor this call used, [esp+4] = the x factor (720 / H after the goal2d
            // hook). The x87 stack is empty. ECX is the saved SEH link that the relocated `mov fs:[0], ecx` stores: never
            // write it.
            if (!effectUnit) {
                return;
            }
            uintptr_t context = *reinterpret_cast<uintptr_t*>(ctx.edi + 0x24);
            uintptr_t scr = context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x9C) : 0;
            if (!scaledMap(scr, context != 0 ? *reinterpret_cast<uintptr_t*>(context + 0x94) : 0)) {
                return;
            }
            u32 xi = *reinterpret_cast<u32*>(ctx.edx + 0x04);
            if (xi >= 7) {
                return;
            }
            u32 flags = anchorFlags[xi];
            f32 dw = engine.displaySize[0];
            f32 w169 = engine.displaySize[1] * (16.0f / 9.0f);
            f32 shift = anchorShift(flags, dw, w169);
            if (*reinterpret_cast<u32*>(ctx.edx + 0x0C) != 0 && (flags & 0xC) == 0) {
                shift += (dw - w169) * *reinterpret_cast<f32*>(ctx.edi + 0x60);
            }
            *reinterpret_cast<f32*>(ctx.esi) -= shift * *reinterpret_cast<f32*>(ctx.esp + 4);
        }
    );
    effectUnit = anchorFlags != nullptr && normal2dHooked && goal2dHooked && goal2dBoxHooked;

    Utils::SignatureHook flareElements {
        .tag = "fixEffects2d (flare elements)",
        .signature = "8B 43 34    DD D8    8B 48 50    DD D8    8B 93 B8 00 00 00",
        .offset = 0x0A
    };
    Utils::injectHook(true, module, flareElements,
        [](SafetyHookContext& ctx) {
            uintptr_t scr = *reinterpret_cast<uintptr_t*>(ctx.esp + 0x48);
            if (!scaledMap(scr, 0)) {   // lens flares: no env at hand
                return;
            }
            f32 s = *reinterpret_cast<f32*>(scr + 0x88);
            f32 t = *reinterpret_cast<f32*>(scr + 0x8C);
            f32* v = reinterpret_cast<f32*>(ctx.ebx + 0x38);
            f32 px[4];
            f32 py[4];
            for (u32 i = 0; i < 4; i++) {
                px[i] = v[6 * i] / s;
                py[i] = v[6 * i + 1] / t;
            }
            // Vertex order: top left, bottom left, top right, bottom right.
            f32 cx = (px[0] + px[2]) / 2.0f;
            f32 cy = (py[0] + py[1]) / 2.0f;
            f32 ox = originX(scr);
            f32 oy = originY(scr);
            for (u32 i = 0; i < 4; i++) {
                v[6 * i] = (cx - ox) / s + (px[i] - cx);
                v[6 * i + 1] = (cy - oy) / t + (py[i] - cy);
            }
        }
    );

    Utils::SignatureHook glare {
        .tag = "fixEffects2d (glare)",
        .signature = "D9 9C 24 8C 00 00 00    D9 9C 24 90 00 00 00    E8 ?? ?? ?? ??    8B 74 24 54",
        .offset = 7
    };
    Utils::injectHook(true, module, glare,
        [](SafetyHookContext& ctx) {
            // One x87 value is live here: SSE arithmetic only.
            uintptr_t scr = *reinterpret_cast<uintptr_t*>(ctx.esp + 0x50);
            if (!scaledMap(scr, 0)) {   // lens flares: no env at hand
                return;
            }
            f32 s = *reinterpret_cast<f32*>(scr + 0x88);
            f32 t = *reinterpret_cast<f32*>(scr + 0x8C);
            f32 ox = originX(scr);
            f32 oy = originY(scr);
            f32* v = reinterpret_cast<f32*>(ctx.eax);
            for (u32 i = 0; i < 4; i++) {
                v[4 * i] = (v[4 * i] - ox) / s;
                v[4 * i + 1] = (v[4 * i + 1] - oy) / t;
            }
        }
    );

    Utils::SignatureHook flareFade {
        .tag = "fixEffects2d (flare fade)",
        .signature = "D9 5C 24 40    D9 40 60    D9 9C 24 B0 00 00 00",
        .offset = 4
    };
    Utils::injectHook(true, module, flareFade,
        [](SafetyHookContext& ctx) {
            uintptr_t scr = *reinterpret_cast<uintptr_t*>(ctx.esp + 0x48);
            if (!scaledMap(scr, 0)) {   // lens flares: no env at hand
                return;
            }
            f32 height = *reinterpret_cast<f32*>(scr + 0x9C) - *reinterpret_cast<f32*>(scr + 0x94);
            f32& halfWidth = *reinterpret_cast<f32*>(ctx.esp + 0x40);
            halfWidth = (std::min)(halfWidth, height * 8.0f / 9.0f);
        }
    );
}

/**
 * @brief Keeps the radar inside its frame, undistorted.
 *
 * @details
 * The radar (SlgInterfaceDrawRadarWindow) renders its own HyScreen into a square viewport placed from the
 * radar window's virtual position. Its constructor (`FUN_00515f90`) sets that screen's 2D scale to
 * `1280 * [0x01754318] / 154` by `720 * [0x0175431c] / 154`, and every frame `FUN_00516250` sets the viewport
 * to `(cx -/+ 77) * [0x01754318]`, `(cy -/+ 77) * [0x0175431c]`, with no offset.
 *
 * With the centered HUD the x scale is `H / 720`, so the viewport is the right size but sits
 * `(W - W169) / 2` left of the radar frame. The 2D ortho still spans `DisplayWidth = W` across the radar
 * viewport, so its 2D scale must stay `W / 154` for the icons to keep their proportions.
 *
 * How was this found?
 * The constructor stores the x scale with `fstp [eax+0x88]` and then loads the y scale with `fld [ebp+8]`
 * (`= H / 154`). `FUN_00516250` ends with `fstp [eax+0x9c]` (the last viewport field) before its epilogue,
 * with EAX the radar HyScreen, or 0 when the radar has none (the `je` to the epilogue).
 *
 * Why it works:
 * `[ebp+8] * W / H = W / 154`, the scale the stock game uses at 16:9, and adding the 16:9 offset to both
 * viewport x edges puts the viewport back on the radar frame. Both are no-ops at 16:9.
 *
 * @return void
 */
void fixRadar() {
    Utils::SignatureHook scaleHook {
        .tag = "fixRadar (scale)",
        .signature = "D8 0D ?? ?? ?? ??    D9 98 88 00 00 00    D9 45 08    D9 98 8C 00 00 00",
        .offset = 0x0C
    };
    Utils::SignatureHook viewportHook {
        .tag = "fixRadar (viewport)",
        .signature = "DE C1    DE C9    D9 98 9C 00 00 00    8B E5    5D    C2 08 00",
        .offset = 0x0A
    };
    bool enable = yml.masterEnable && yml.hud;
    Utils::injectHook(enable, module, scaleHook,
        [](SafetyHookContext& ctx) {
            if (!screen.hudCentred) {
                return;
            }
            f32 scaleY = *reinterpret_cast<f32*>(ctx.ebp + 8);
            *reinterpret_cast<f32*>(ctx.eax + 0x88) = scaleY * screen.width / screen.height;
        }
    );
    Utils::injectHook(enable, module, viewportHook,
        [](SafetyHookContext& ctx) {
            if (ctx.eax == 0) {
                return;
            }
            f32 shift = hudOffset();
            *reinterpret_cast<f32*>(ctx.eax + 0x90) += shift;
            *reinterpret_cast<f32*>(ctx.eax + 0x98) += shift;
        }
    );
}

/**
 * @brief Lays out text boxes and subtitles as on a 16:9 screen.
 *
 * @details
 * VlSprite (text box backgrounds, through `FUN_00609840`) and VlSubtitles (`FUN_0060d520`, `FUN_0060d830`)
 * place themselves from `DisplayWidth`. The X anchor resolver `FUN_006103a0` returns `DisplayWidth` for its
 * right anchor and `DisplayWidth / 2` plus or minus a 16:9 or 4:3 half width for the others, and the
 * subtitle wrap width is `0.8 * DisplayWidth`. With the full-width box the text box anchors land outside the
 * screen at 32:9 and the subtitle lines span 80% of the ultrawide width.
 *
 * How was this found?
 * The anchor resolver reads `fld [0x01a7fc20]` twice (`test al, 1; je; fld [DisplayWidth]` for the right
 * anchor, then `fld [DisplayWidth]; fmul` for the half width), and both subtitle functions start their width
 * with `fld [0x01a7fc20]; fmul qword [0.8]`.
 *
 * Why it works:
 * Reading W169 instead of `DisplayWidth` in those four loads gives exactly the layout of a 16:9 screen of the
 * same height. The operands are redirected only once the resolution hook has seen an ultrawide screen, so
 * 16:9 and narrower screens keep reading `DisplayWidth`.
 *
 * @return void
 */
void fixTextLayout() {
    struct Operand {
        std::string tag;
        std::string signature;
        uintptr_t offset;
    };
    std::array<Operand, 4> operands {{
        { "fixTextLayout (anchor right)",  "A8 01    74 0A    D9 05 ?? ?? ?? ??    8B E5    5D    C3    D9 05 ?? ?? ?? ??    DC 0D", 0x06 },
        { "fixTextLayout (anchor half)",   "A8 01    74 0A    D9 05 ?? ?? ?? ??    8B E5    5D    C3    D9 05 ?? ?? ?? ??    DC 0D", 0x10 },
        { "fixTextLayout (subtitle draw)", "D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    8B 74 24 10    8B 86 80 00 00 00",       0x02 },
        { "fixTextLayout (subtitle text)", "D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    D9 5D 08    D9 45 08    D9 C0",           0x02 },
    }};
    bool enable = yml.masterEnable && engine.displaySize != nullptr;
    if (!enable) {
        return;
    }
    // All four or none: the anchors and the subtitle widths must agree.
    std::vector<BytePatch> found;
    for (Operand& operand : operands) {
        uintptr_t addr = Utils::patternScan(module.address, operand.signature);
        uintptr_t site = addr + operand.offset;
        if (addr == 0 || *reinterpret_cast<uintptr_t*>(site) != reinterpret_cast<uintptr_t>(engine.displaySize)) {
            LOG("{} : Did not find 'fld [DisplayWidth]' at '{}'; text layout not fixed", operand.tag,
                operand.signature);
            return;
        }
        found.push_back(pointerPatch(site, reinterpret_cast<uintptr_t>(&width169Operand)));
        LOG("{} : Found '{}', operand @ {:s}+{:x}", operand.tag, operand.signature, module.name,
            site - reinterpret_cast<uintptr_t>(module.address));
    }
    widePatches.insert(widePatches.end(), found.begin(), found.end());
}

/**
 * @brief Centers the PC save/load screen at 16:9.
 *
 * @details
 * The save/load overlay of the PC port (`FUN_00401df0`: save list, overwrite dialog, `background_PIC1.png`)
 * draws pre-transformed pixel quads straight into the back buffer after the final composite. It lays itself
 * out in the rect the composite passes (`[esp+8..0x14]` = x, y, w, h at entry), which is the screen struct's
 * 16:9 box. With the full-width box the rect is the whole screen and the 16:9 background art is stretched
 * across it.
 *
 * How was this found?
 * Both callers (`FUN_00584610` and `FUN_0056c2c0`) push the box fields `0x01b94814..0x01b94820` as the rect,
 * and every element is laid out from it: `background_PIC1.png` at exactly (x, y, w, h), the save slots, the
 * icons and the text at fractions of w and h. The overlay object (`[esp+4]`) holds the background texture at
 * `+0x14`, returns early unless `+0x1a0` is set, and fades the background in with an alpha of
 * `0.95 * [+0x1b8]`.
 *
 * Why it works:
 * Shrinking the rect to the centered `W169 x H` box lays the overlay out as on a 16:9 screen. With the stock
 * pillarbox the composite left the side areas black, so while the background is shown the side areas are
 * filled with black quads at the background's alpha, so they fade in and out with it. They are drawn right
 * before the background (`fld [0.95]` at `0x00402386`, reached only when the background texture exists), with
 * the alpha the overlay eased this frame (`[esp+0x14]`), inside the overlay's own render-state bracket
 * (`0x0040234d..0x00402f29`), like the overlay's own black quads. If that site is not found, no bars are drawn.
 *
 * The overlay also made its text larger by the display scaling of Windows, but not the boxes around it: at 150% the
 * text did not fit any more. At `0x00401ec6` it multiplies the size of its font by `GetDeviceCaps(LOGPIXELSY)`, before it
 * divides by 72. The multiplication is replaced by one with 96, the value at 100%.
 *
 * @return void
 */
void fixSaveLoad() {
    Utils::SignatureHook overlayHook {
        .tag = "fixSaveLoad (overlay)",
        .signature = "55    8B EC    83 E4 F8    81 EC 7C 01 00 00    53    8B 5D 08    56    57    E8",
        .offset = 0
    };
    Utils::SignatureHook barsHook {
        .tag = "fixSaveLoad (bars)",
        .signature = "85 C0    74 3B    D9 05 ?? ?? ?? ??    8B 55 10    D8 4C 24 14    50",
        .offset = 4
    };
    bool enable = yml.masterEnable;
    if (enable) {
        // The operand of `fld [0.95]`, the factor the overlay applies to the background's alpha.
        saveLoadAlphaScale = resolveOperand<f32>(barsHook.signature, 0x06);
    }
    saveLoadBarsHooked = Utils::injectHook(enable && saveLoadAlphaScale != nullptr && drawBlackQuad != nullptr,
        module, barsHook,
        [](SafetyHookContext& ctx) {
            // The x87 stack is empty here.
            if (!saveLoadBars.valid) {
                return;
            }
            f32 alpha = *saveLoadAlphaScale * *reinterpret_cast<f32*>(ctx.esp + 0x14);
            if (!(alpha > 0.0f)) {
                return;
            }
            for (const PixelRect& bar : { saveLoadBars.left, saveLoadBars.right }) {
                if (bar.w > 0 && bar.h > 0) {
                    drawBlackQuad(bar.x, bar.y, bar.w, bar.h, 0.9f, alpha);
                }
            }
        }
    );
    Utils::injectHook(enable, module, overlayHook,
        [](SafetyHookContext& ctx) {
            saveLoadBars.valid = false;
            if (!screen.ultrawide) {
                return;
            }
            i32* args = reinterpret_cast<i32*>(ctx.esp);
            i32 x = args[2];
            i32 y = args[3];
            i32 w = args[4];
            i32 h = args[5];
            if (w * 9 <= h * 16) {
                return;
            }
            i32 w169 = h * 16 / 9;
            i32 x169 = x + (w - w169) / 2;
            args[2] = x169;
            args[4] = w169;
            // The bars hook draws the side bars inside the overlay's render-state bracket with this frame's alpha. Without
            // that hook there are none: drawn here they would use last frame's alpha, outside the bracket.
            saveLoadBars = { saveLoadBarsHooked, { x, y, x169 - x, h }, { x169 + w169, y, x + w - (x169 + w169), h } };
        }
    );
    Utils::SignaturePatch fontPatch {
        .tag = "fixSaveLoad (font)",
        .signature = "03 CA    0F AF CF    68 ?? ?? ?? ??    6A 00    6A 00    B8 C7 71 1C C7",
        .patch = "6B C9 60",    // imul ecx, ecx, 96
        .patchOffset = 0x02
    };
    Utils::injectPatch(enable, module, fontPatch);
}

/**
 * @brief Stops the SpeedGrass grass culling from hiding visible grass on ultrawide screens.
 *
 * @details
 * The SpeedGrass camera update `FUN_006dc060` stores `aspect = DisplayWidth / DisplayHeight` at `0x01705088`
 * and `A = aspect * vfov` at `0x01705084`. `FUN_006dc960` builds the grass culling planes from them: the left
 * and right planes at a half-angle of `A / 2`, the upper and lower ones at `A / 2 * aspect = aspect^2 * vfov / 2`,
 * converted to 16-bit angles that wrap at 360 degrees (`and ecx, 0xffff` in `FUN_0080c170`). At 16:9 the
 * upper/lower half-angle is 94.8 degrees for a 60 degree FOV, wider than the view and so never culling
 * anything visible. At 32:9 it is 379 degrees, which wraps to 19 degrees and culls the grass above and below
 * the middle of the screen.
 *
 * A second stage limits which grid cells are tested at all: `FUN_006dc960` also builds a 2D bounding box of
 * the camera position and the four far-plane corners, `far * (forward +- tan(bh) * up +- tan(bv) * right)`,
 * with the roles crossed (the horizontal extent comes from the upper/lower half-angle `bv`), and
 * `FUN_006da890` marks every cell outside it as culled. At the game's default 50 degree FOV the stock values
 * cull all grass at 32:9 and the side cells at 21:9.
 *
 * How was this found?
 * `0x01705084` and `0x01705088` are written only by `FUN_006dc060` (every frame, right before the call into
 * `FUN_006dc960`) and read only at `fld [0x01705084]; fmul qword [0.5]` and the `fmul [0x01705088]` after it.
 * The bounding box comes from `tan(bh) * far` and `tan(bv) * far` at `0x006dce8f`/`0x006dceb6`.
 *
 * Why it works:
 * Before those reads, the hook rewrites both values from the true horizontal half-angle of the view,
 * `alpha = atan(aspect * tan(vfov / 2))`:
 * - `bh = (16/9) * vfov / 2 + alpha - atan((16/9) * tan(vfov / 2))`: the true half-angle plus the margin the
 *   stock code has at 16:9, at most `180 - alpha - 1` degrees so the plane never wraps.
 * - `bv = (16/9)^2 * vfov / 2`, the stock 16:9 value, clamped to `[alpha + 1, 180 - alpha - 1]` degrees.
 *   The lower bound is required by the bounding box: it gives `|tan(bv)| >= aspect * tan(vfov / 2)`, the
 *   half-width the view really needs, which the stock 16:9 value does not at wide FOVs.
 *
 * Both stages then keep every visible cell for any aspect ratio and FOV. The hook is a no-op at 16:9 and
 * narrower.
 *
 * @return void
 */
void fixGrassCulling() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D9 05 ?? ?? ?? ??    DC 0D ?? ?? ?? ??    DD 94 24 F0 00 00 00    D8 0D ?? ?? ?? ??    DD 94 24 F8 00 00 00",
        .offset = 0
    };
    bool enable = yml.masterEnable;
    if (enable) {
        // The operands of `fld [angle]` at +0 and `fmul [aspect]` at +0x13.
        grassAngle = resolveOperand<f32>(hook.signature, 0x02);
        grassAspect = resolveOperand<f32>(hook.signature, 0x15);
    }
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            // The x87 stack is empty here, so the CRT tan/atan are safe to call.
            constexpr f64 r = 16.0 / 9.0;
            constexpr f64 pi = std::numbers::pi;
            constexpr f64 degree = pi / 180.0;
            f64 a = *grassAspect;
            f64 combined = *grassAngle;
            // Positive form, so NaN leaves the values alone.
            if (!screen.ultrawide || !(combined > 0.0) || !(a > r + 1e-4)) {
                return;
            }
            f64 vfov = combined / a;
            f64 t = std::tan(vfov / 2.0);
            f64 alpha = std::atan(a * t);
            f64 hi = pi - alpha - degree;
            f64 lo = (std::min)(alpha + degree, hi);
            f64 bh = (std::min)(r * vfov / 2.0 + alpha - std::atan(r * t), hi);
            f64 bv = std::clamp(r * r * vfov / 2.0, lo, hi);
            *grassAngle = static_cast<f32>(2.0 * bh);
            *grassAspect = static_cast<f32>(bv / bh);
        }
    );
}

/**
 * @brief Removes the slight blur over the whole picture.
 *
 * @details
 * The game draws its frame into a texture and copies it 1:1 to the back buffer at the end. In D3D9 a pixel's center
 * lies half a pixel away from the center of the texel at the same coordinates, so a 1:1 copy has to shift its quad by
 * half a pixel. This copy does not. With its linear filter every pixel becomes the average of four, HUD and text
 * included.
 *
 * How was this found?
 * `FUN_00584610` and its clone `FUN_0056c2c0` push the box offset (`0x01b94814`, `0x01b94818`) as x and y and
 * texture coordinates that start at 0 for the copy. The 2D projection adds no offset either. The game's own post
 * passes (`FUN_005d6ff0`) do add half a texel.
 *
 * Why it works:
 * Moving the quad by half a pixel up and left puts every pixel's center on the center of its texel, so the linear
 * filter returns that texel unchanged. The quad still covers the center of every pixel.
 *
 * @return void
 */
void fixPictureBlur() {
    // The call of the copy, with x at [esp] and y at [esp+4].
    // The instruction after it is left out of the signatures: `fixMovieBars` hooks it.
    Utils::SignatureHook hook {
        .tag = "fixPictureBlur",
        .signature = "D9 1C 24    E8 ?? ?? ?? ??    ?? ?? ?? ?? ?? ??    8B 04 95 ?? ?? ?? ??    83 C4 20    33 F6",
        .offset = 3
    };
    Utils::SignatureHook cloneHook {
        .tag = "fixPictureBlur (clone)",
        .signature = "D9 1C 24    E8 ?? ?? ?? ??    ?? ?? ?? ?? ?? ??    8B 04 95 ?? ?? ?? ??    33 F6    3B C7",
        .offset = 3
    };
    auto callback = [](SafetyHookContext& ctx) {
        f32* args = reinterpret_cast<f32*>(ctx.esp);
        args[0] -= 0.5f;
        args[1] -= 0.5f;
    };
    bool enable = yml.masterEnable;
    Utils::injectHook(enable, module, hook, callback);
    Utils::injectHook(enable, module, cloneHook, callback);
}

/**
 * @brief Draws thicker ink outlines at high resolutions, and their pencil grain as large as at 1280x720.
 *
 * @details
 * Two passes draw them. The first (`FUN_005d5c60`, `VL_DepthEdge.shbin`) compares the depth of points one pixel apart. The
 * second (`FUN_005d6b00`, `VL_EdgeTwist.shbin`) averages four points one pixel apart and lays a grain picture of 128x128
 * pixels over the lines. At 3840x2160 lines and grain have a third of the size they were drawn for, and lines on soft
 * shapes are fainter, because the depth changes less from one pixel to the next.
 *
 * How was this found?
 * `W / 128` and `H / 128` at `0x005d6c4b`, and `0.5 / W` and `0.5 / H` with all four signs at `0x005d5f69`.
 *
 * Why it works:
 * The first hook sits before the four offsets are handed to the shader and moves the points apart. In the second pass
 * the grain repeats `[ebp-0x18]` by `[ebp-0x14]` times, and `[ebp-4]` by `[ebp-0x30]` is the size the four offsets are
 * divided by next, so the second hook divides all of them.
 *
 * The points only move apart by the square root of the scale. Four points are too few for more: with the whole scale,
 * lines turn into soft gray bands, and the gaps between strands of hair fill up.
 *
 * @return void
 */
void fixInkLines() {
    // `fstp [ebp-0xbc]; call; add esp, 4; push 0xad`
    Utils::SignatureHook edgeHook {
        .tag = "fixInkLines (edge)",
        .signature = "D9 9D 44 FF FF FF    E8 ?? ?? ?? ??    83 C4 04    68 AD 00 00 00",
        .offset = 6
    };
    // `fstp [ebp-0x18]; fmulp; fstp [ebp-0x14]; call`
    Utils::SignatureHook grainHook {
        .tag = "fixInkLines (grain)",
        .signature = "D9 5D E8    DE C9    D9 5D EC    E8",
        .offset = 8
    };
    bool enable = yml.masterEnable && screenStruct.boxHeight != nullptr;
    Utils::injectHook(enable, module, edgeHook,
        [](SafetyHookContext& ctx) {
            for (uintptr_t offset : { 0x190, 0x180, 0x1A0, 0x1B0 }) {
                f32* point = reinterpret_cast<f32*>(ctx.ebp - offset);
                point[0] *= std::sqrt(pixelScale());
                point[1] *= std::sqrt(pixelScale());
            }
        }
    );
    Utils::injectHook(enable, module, grainHook,
        [](SafetyHookContext& ctx) {
            for (uintptr_t offset : { 0x18, 0x14 }) {
                *reinterpret_cast<f32*>(ctx.ebp - offset) /= pixelScale();
            }
            for (uintptr_t offset : { 0x04, 0x30 }) {
                *reinterpret_cast<f32*>(ctx.ebp - offset) /= std::sqrt(pixelScale());
            }
        }
    );
}

/**
 * @brief Draws the grain of the watercolor paper as large at every resolution as at 1280x720.
 *
 * @details
 * The paper is a picture that `FUN_006282a0` repeats every 512 pixels. At 3840x2160 it has a third of the size it was
 * drawn for, and moves only a third as far when the camera looks up or down.
 *
 * How was this found?
 * The factor `1 / 512` at `0x0062876f` and `512 / DisplayHeight` at `0x0062848c`, which gives the angle by which the
 * camera has to pitch for the paper to move by the height of the picture.
 *
 * Why it works:
 * The first hook divides that angle, `[esp+0x84]`, and the second how often the paper repeats across the screen,
 * `[esp+0x14]` by `[esp+0x18]`. Both are then what they are at 720 lines.
 *
 * @return void
 */
void fixPaperGrain() {
    Utils::SignatureHook angleHook {
        .tag = "fixPaperGrain (angle)",
        .signature = "D9 9C 24 84 00 00 00    8D 87 90 00 00 00",
        .offset = 7
    };
    Utils::SignatureHook repeatHook {
        .tag = "fixPaperGrain (repeat)",
        .signature = "D9 5C 24 18    D9 E8    D9 54 24 1C    D9 5C 24 20    E8 ?? ?? ?? ??    D9 44 24 30",
        .offset = 4
    };
    bool enable = yml.masterEnable && screenStruct.boxHeight != nullptr;
    Utils::injectHook(enable, module, angleHook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<f32*>(ctx.esp + 0x84) /= pixelScale();
        }
    );
    Utils::injectHook(enable, module, repeatHook,
        [](SafetyHookContext& ctx) {
            f32* repeats = reinterpret_cast<f32*>(ctx.esp + 0x14);
            repeats[0] /= pixelScale();
            repeats[1] /= pixelScale();
        }
    );
}

/**
 * @brief Draws the pencil strokes in shadows as steep on ultrawide screens as at 16:9.
 *
 * @details
 * Shadows are hatched with a picture of pencil strokes. The game repeats it as often across the screen as down, whatever
 * the shape of the screen. At 32:9 it is therefore twice as wide as at 16:9 but no taller, and the strokes lie flatter.
 *
 * How was this found?
 * The shader `VL_ShadowAdd` places the strokes with `cTexPrj1` to `cTexPrj4`. `FUN_006282a0` makes that matrix. Its scale at
 * `0x006286dc` is the size of the view divided by the size of the screen, times one number for both directions that the
 * scene sets (7 on the map, 5.5 with a unit). The scale of the paper after it goes by pixels and is right.
 *
 * Why it works:
 * The hook sits where the scale is complete, at `[esp+0x14]` and `[esp+0x18]`, and repeats the picture more often across
 * the screen. It is then as wide as on a 16:9 screen of the same height. The movement with the camera is applied before
 * the scale, so the strokes still move by as many pixels as before.
 *
 * @return void
 */
void fixPencilStrokes() {
    // The end of the scale, the call that applies it, and `fld [esp+0x68]`. The paper's scale differs only in the last one.
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "D9 5C 24 18    D9 E8    D9 54 24 1C    D9 5C 24 20    E8 ?? ?? ?? ??    D9 44 24 68",
        .offset = 4
    };
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            if (screen.ultrawide) {
                *reinterpret_cast<f32*>(ctx.esp + 0x14) *= screen.width / screen.width169;
            }
        }
    );
}

/**
 * @brief Keeps textures as sharp with DXVK and Microsoft's D3D9On12 as with NVIDIA's Direct3D 9 driver.
 *
 * @details
 * A texture's mip LOD bias is a float of which the game keeps the upper 16 bits. `FUN_0081eab0` shifts them back,
 * `FUN_0081e500` does not, so a negative bias such as -0.7 reaches Direct3D as 0xffffbf33, which is not a number.
 * NVIDIA's driver then takes the largest mip level. DXVK and D3D9On12, which Windows uses for newer Intel graphics, take a
 * bias of 0. Textures get softer that way, and the striped curtain at the edge of a battlefield is gone, because only the
 * largest level of its texture is visible.
 *
 * How was this found?
 * `FUN_00826f20` stores the upper half (`0x008275ab`, `0x008275c2`). `FUN_00401130` sets the sampler state (`0x00401547`).
 *
 * Why it works:
 * -15 takes the largest level of any texture up to 16384 pixels wide. Vulkan drivers do not have to accept less: NVIDIA's
 * limit is 15. -0.7 would hide the curtain everywhere. A positive bias is not negative after the sign extension and stays
 * as it is.
 *
 * @return void
 */
void fixTextureSharpness() {
    // `movsx edi, cx; cmp edi, [eax*4 + samplerState]`, hooked at the cmp.
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "0F BF F9    3B 3C 85 ?? ?? ?? ??",
        .offset = 3
    };
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            if (static_cast<i32>(ctx.edi) < 0) {
                ctx.edi = std::bit_cast<u32>(-15.0f);
            }
        }
    );
}

/**
 * @brief Keeps the ground clear at a flat angle, with 16x anisotropic filtering.
 *
 * @details
 * The game never turns anisotropic filtering on. A surface that is seen at a flat angle is squeezed together on the
 * screen in one direction only, so its texture breaks up into noise that flickers when the camera moves.
 *
 * How was this found?
 * `FUN_00826f20` binds the textures of a 3D model. It copies the filters from the table at `0x0088a648`, which only
 * holds 2 (linear), and the anisotropy from the material, where it is 0 in every model of the game. The hook sits right
 * after that, with the texture in ecx: magnifying filter at +0x1c, minifying filter in the low and mip filter in the
 * high half of +0x1d, anisotropy at +0x24, number of mip levels at +0x2c. `FUN_0081e500` passes them on to Direct3D.
 *
 * Why it works:
 * - Direct3D takes the average of up to 16 samples along the squeezed direction. A surface seen from the front gets one
 *   sample as before. The bias of `fixTextureSharpness` stays: every sample comes from the largest level.
 * - That bias makes every texture count as magnified. NVIDIA's driver goes by the minifying filter all the same and has
 *   no anisotropic magnifying filter. On a card that has one it is set too.
 * - Only 3D models come through here. The HUD, pictures, effects, plants, shadow maps and the paper and pencil passes
 *   bind their textures elsewhere, and set the filters again themselves. Look-up tables and render targets have one level.
 *
 * @return void
 */
void fixFlatTextures() {
    // `test [flags], 0x100; je; fld [bias]`.
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "F7 05 ?? ?? ?? ?? 00 01 00 00    74 1A    D9 05",
        .offset = 0
    };
    bool enable = yml.masterEnable && engine.device != nullptr;
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            static const D3DCAPS9 caps = [] {
                D3DCAPS9 card{};
                (*engine.device)->GetDeviceCaps(&card);
                return card;
            }();
            u8* texture = reinterpret_cast<u8*>(ctx.ecx);
            bool linear = texture[0x1c] == D3DTEXF_LINEAR && texture[0x1d] == (D3DTEXF_LINEAR << 4 | D3DTEXF_LINEAR);
            if ((caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC) != 0 && linear &&
                *reinterpret_cast<u32*>(texture + 0x2c) > 1) {
                if ((caps.TextureFilterCaps & D3DPTFILTERCAPS_MAGFANISOTROPIC) != 0) {
                    texture[0x1c] = D3DTEXF_ANISOTROPIC;
                }
                texture[0x1d] = D3DTEXF_LINEAR << 4 | D3DTEXF_ANISOTROPIC;
                texture[0x24] = static_cast<u8>((std::min)(caps.MaxAnisotropy, 16ul));
            }
        }
    );
}

/// Whether a DirectInput product id is that of a DualShock 4 (first and second model, wireless adapter), DualSense or DualSense Edge.
bool isPlayStationPad(u32 product) {
    constexpr u32 pads[] = { 0x05C4054C, 0x09CC054C, 0x0BA0054C, 0x0CE6054C, 0x0DF2054C };
    return std::ranges::find(pads, product) != std::end(pads);
}

/**
 * @brief Gives PlayStation controllers the right buttons without the game's launcher.
 *
 * @details
 * A DirectInput controller that is not in `input_config.xml` gets the game's default buttons. They do not fit: cross was
 * the circle button, circle was cross, and Share, Options, L3 and R3 were mixed up.
 *
 * How was this found?
 * `FUN_006de4e0` returns the binding of a button. At `0x006de5f8` no entry matched and the controller is not an XInput
 * one. EAX is three times the button, the index into the default table at `0x01704bc8`, and the product GUID of the
 * controller is at `[ebp-0x14]`.
 *
 * Why it works:
 * The index is moved so that it leads into a corrected copy of that table. What is set in the launcher is found before.
 *
 * @return void
 */
void fixPlayStationButtons() {
    static std::array<PadBinding, 24> buttons;
    static uintptr_t defaults = 0;
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 4D FC    5F    5E    33 CD    8D 04 85 ?? ?? ?? ??    5B    E8 ?? ?? ?? ??    8B E5    5D    C2 18 00    CC"
    };
    if (yml.masterEnable) {
        defaults = reinterpret_cast<uintptr_t>(resolveOperand<PadBinding>(hook.signature, 0x0A));
    }
    if (defaults != 0) {
        std::copy_n(reinterpret_cast<PadBinding*>(defaults), buttons.size(), buttons.begin());
        // Start, Select, A, B, L3 and R3: Options, Share, cross, circle, L3 and R3. X and Y are right.
        for (auto [button, index] : { std::pair(0, 9), { 1, 8 }, { 14, 1 }, { 15, 2 }, { 22, 10 }, { 23, 11 } }) {
            buttons[button].index = index;
        }
    }
    Utils::injectHook(defaults != 0, module, hook,
        [](SafetyHookContext& ctx) {
            if (isPlayStationPad(*reinterpret_cast<u32*>(ctx.ebp - 0x14))) {
                ctx.eax += static_cast<i32>(reinterpret_cast<uintptr_t>(buttons.data()) - defaults) / 4;
            }
        }
    );
}

/**
 * @brief Draws a PlayStation button over a button picture of the game, if the picture belongs to a PlayStation pad.
 *
 * @param dds The game's picture: 128 bytes of DDS header, then BGRA pixels. May be null.
 * @param size Size of the picture in bytes.
 * @param pad DirectInput product GUID of the pad.
 * @param button The game's button number, 0 to 23.
 * @return bool True if a button was drawn.
 */
bool drawPlayStationButton(u8* dds, u32 size, const GUID& pad, i32 button) {
    constexpr i32 atlasSize = 512;
    constexpr i32 cellSize = 37;
    constexpr u32 headerSize = 128;
    // DualShock 4 and DualSense buttons 0 to 7: square, cross, circle, triangle, L1, R1, L2, R2.
    constexpr i32 cells[][2] = { {3, 97}, {85, 97}, {126, 97}, {44, 97}, {169, 137}, {87, 137}, {210, 137}, {128, 137} };

    if (dds == nullptr || !isPlayStationPad(pad.Data1)) {
        return false;
    }
    PadBinding* binding = padBinding(padSettings, pad, button);
    if (binding == nullptr || binding->type != 5 || binding->index < 0 || binding->index >= std::ssize(cells)) {
        return false;
    }

    // A DDS header has the height at 12, the width at 16 and the bits per pixel at 88.
    auto field = [](const u8* file, u32 offset) { return *reinterpret_cast<const i32*>(file + offset); };
    static std::vector<u8> atlas = [&] {
        std::vector<u8> data(headerSize + atlasSize * atlasSize * 4);
        std::ifstream file("data/texture_replace/3358280212318419906.dds", std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(data.data()), data.size()) ||
            field(data.data(), 12) != atlasSize || field(data.data(), 16) != atlasSize || field(data.data(), 88) != 32) {
            spdlog::error("fixPlayStationPrompts : Could not read the button pictures");
            data.clear();
        }
        return data;
    }();
    if (atlas.empty() || size < headerSize) {
        return false;
    }
    i32 width = field(dds, 16);
    i32 height = field(dds, 12);
    if (width <= 0 || height <= 0 || size != headerSize + static_cast<u64>(width) * height * 4) {
        return false;
    }

    auto [x, y] = cells[binding->index];
    Gdiplus::Bitmap source(cellSize, cellSize, atlasSize * 4, PixelFormat32bppARGB,
        atlas.data() + headerSize + (y * atlasSize + x) * 4);
    Gdiplus::Bitmap target(width, height, width * 4, PixelFormat32bppARGB, dds + headerSize);
    Gdiplus::Graphics graphics(&target);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    Gdiplus::Status status = graphics.DrawImage(&source, 0, 0, width, height);
    if (status != Gdiplus::Ok) {
        spdlog::error("fixPlayStationPrompts : Could not draw a button, GDI+ status {}", static_cast<int>(status));
    }
    return status == Gdiplus::Ok;
}

/**
 * @brief Swaps the Xbox pictures of the left stick's left and right, which the game shows the wrong way round.
 *
 * @details
 * The game's default buttons for an Xbox controller (`0x01704ce8`) have left at + and right at - for the left stick, but
 * not for the right one. Only the pictures are made from them, also those the launcher writes to `keycap_config.xml`. The
 * stick itself works. If the player's own buttons have left at -, the pictures are right and stay.
 *
 * Called from the first hook of [`fixPlayStationPrompts`]: the pictures are loaded, and no texture has them yet.
 */
void swapStickPictures() {
    constexpr i32 left = 4, right = 5;
    constexpr GUID xbox{ 0x11111111, 0x1111, 0x1111, { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11 } };
    if (padBinding(padSettings, xbox, left)->direction != 1) {
        return;
    }
    std::span prompts(buttonPrompts, 168);
    for (ButtonPrompt& prompt : prompts) {
        auto other = std::ranges::find_if(prompts, [&](const ButtonPrompt& p) {
            return p.button == right && p.width == prompt.width && p.height == prompt.height;
        });
        if (prompt.button == left && other != prompts.end()) {
            std::swap(prompt.fixedPictures[4], other->fixedPictures[4]);
            std::swap(prompt.fixedPictures[5], other->fixedPictures[5]);
        }
    }
}

/**
 * @brief Shows PlayStation buttons for a PlayStation controller the game reads through DirectInput.
 *
 * @details
 * The original button prompts are baked into the HUD textures and the font. When a texture loads, the game pastes
 * small pictures over them, once for each input device (`FUN_0081f6a0`, `FUN_0080d2f0`), and every frame shows the
 * version of the device used last (`FUN_0081f180`). The launcher writes the pictures to `keycap_config.xml`:
 * keyboard, Xbox pad, and one set for each DirectInput pad in `input_config.xml`. On that last set the buttons are
 * just numbers, 01 to 40: button 0 is shown as 01.
 *
 * The save, load and overwrite screens do not use these pictures. `FUN_00403700` makes its own two with
 * `FUN_006e3270` whenever another device is used, again with numbers for a DirectInput pad.
 *
 * `data/texture_replace/3358280212318419906.dds`, one of the HUD textures, still has the PlayStation buttons of
 * the original game at the places the game pastes over. This fix scales them into the pictures of PlayStation pads.
 * Share, Options, L3 and R3 (buttons 8 to 11) keep their numbers, there is no fitting picture for them.
 *
 * A PlayStation controller that Steam Input or another program turns into an Xbox pad keeps the Xbox prompts: XInput
 * does not say what the real controller is.
 *
 * How was this found?
 * `FUN_006dfec0` reads `keycap_config.xml` into the table at `0x01750640`. The numbers come from `FUN_006e2d50`.
 *
 * Why it works:
 * The first hook sits in the game's startup (`FUN_005cd480`), after the pictures are loaded and before the first
 * texture is. The second sits at the end of `FUN_006e3270`, where every picture the game makes itself is finished and
 * not yet used. DirectInput gives the USB vendor and product id of every pad, so the controller is known for certain.
 * Its binding tells which button each picture stands for, also after the player changed the buttons in the launcher.
 *
 * @return void
 */
void fixPlayStationPrompts() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "68 ?? ?? ?? ??    E8 ?? ?? ?? ??    8D 8C 24 08 04 00 00    51    E8",
        .offset = 0x0A
    };
    if (yml.masterEnable) {
        // FUN_006e1610 returns `&prompts[i]`: `xor eax, eax; ret; lea eax, [ecx*8]; sub eax, ecx; lea eax, [eax*8 + prompts]`.
        buttonPrompts = resolveOperand<ButtonPrompt>("33 C0    C3    8D 04 CD 00 00 00 00    2B C1    8D 04 C5 ?? ?? ?? ??    C3", 0x0F);
        // FUN_006e3270 calls FUN_006de4e0 with the pad settings as its first argument.
        std::string call = "51    83 EC 10    8B C4    66 0F D6 00    F3 0F 7E 45 E8    68 ?? ?? ?? ??    66 0F D6 40 08    E8";
        uintptr_t addr = Utils::patternScan(module.address, call);
        if (addr != 0) {
            padSettings = *reinterpret_cast<void**>(addr + 0x10);
            padBinding = reinterpret_cast<PadBindingFn>(addr + 0x1E + *reinterpret_cast<i32*>(addr + 0x1A));
        }
    }
    Utils::injectHook(buttonPrompts != nullptr && padBinding != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            swapStickPictures();
            bool drawn = false;
            for (ButtonPrompt& prompt : std::span(buttonPrompts, 168)) {
                for (PadPicture& picture : std::span(prompt.first, prompt.last)) {
                    drawn |= drawPlayStationButton(picture.dds, picture.size, picture.pad, prompt.button);
                }
            }
            if (drawn) {
                spdlog::info("fixPlayStationPrompts : Showing PlayStation buttons");
            }
        }
    );

    Utils::SignatureHook hookMade {
        .tag = __func__,
        .signature = "53    56    57    B9 ?? ?? ?? ??    E8 ?? ?? ?? ??    83 C4 0C    8B 4D F4    64 89 0D 00 00 00 00    59",
        .offset = 0x10
    };
    Utils::injectHook(padBinding != nullptr, module, hookMade,
        [](SafetyHookContext& ctx) {
            // eax is the new picture, ebx points to its size.
            drawPlayStationButton(reinterpret_cast<u8*>(ctx.eax), *reinterpret_cast<u32*>(ctx.ebx),
                *reinterpret_cast<GUID*>(ctx.ebp - 0x20), *reinterpret_cast<i32*>(ctx.ebp + 0x08));
        }
    );
}

/**
 * @brief Shows the buttons of the controller in use in texts, and Xbox buttons for one without pictures.
 *
 * @details
 * Pictures for a DirectInput controller come from the launcher. Without them the HUD kept the buttons of the device used
 * before, and texts had a gap. With several such controllers, texts always showed the buttons of the last one.
 *
 * How was this found?
 * - Texts: `FUN_0080cde0` finds a button's place in the font texture, one column for each device: two for keys, Xbox, then
 *   the DirectInput controllers. At `0x0080ce87` it is one of those, but the loop behind it always ends at the last column.
 *   `[ebx+0x10]` is the id of the button in the table at `0x01750640`, EDI and ESI are its row and the height of one, and
 *   `[esp+0x20]` is the width of a column. At `0x0080cee1` BP is x and `[esp+0x10]` is y.
 * - HUD: `FUN_0081f180` picks the texture. At `0x0081f2bc` ESI is an entry with a list at `+0x20`, `+0x24` long: 0x18 bytes
 *   for each controller, the product GUID first and the texture at `+0x14`. `0x0081f2b1` takes the Xbox texture.
 *
 * Why it works:
 * The columns were made from the same list of pictures, in the same order. Both hooks compare it with the id of the device
 * used last (`0x01b84720`).
 *
 * @return void
 */
void fixPadPrompts() {
    static const GUID* lastUsed = nullptr;
    static uintptr_t textEnd = 0;
    static uintptr_t xboxTexture = 0;
    Utils::SignatureHook textHook {
        .tag = "fixPadPrompts (text)",
        .signature = "8B 53 10    E8 ?? ?? ?? ??    8B C8    85 C9    74 4C    8B 51 2C"
    };
    Utils::SignatureHook hudHook {
        .tag = "fixPadPrompts (HUD)",
        .signature = "8B 7E 20    89 7C 24 20    85 FF    74 ??    8B 6E 24"
    };
    if (yml.masterEnable) {
        lastUsed = resolveOperand<GUID>("BA ?? ?? ?? ??    E8 ?? ?? ?? ??    85 C0    74 14    0F B7 6C 24 20", 0x01);
        textEnd = Utils::patternScan(module.address, textHook.signature) + 0x5a;
        xboxTexture = Utils::patternScan(module.address, hudHook.signature) - 0x0b;
    }
    Utils::injectHook(lastUsed != nullptr && buttonPrompts != nullptr, module, textHook,
        [](SafetyHookContext& ctx) {
            std::span prompts(buttonPrompts, 168);
            auto prompt = std::ranges::find(prompts, *reinterpret_cast<i32*>(ctx.ebx + 0x10), &ButtonPrompt::id);
            if (prompt == prompts.end()) {
                return;
            }
            std::span pictures(prompt->first, prompt->last);
            auto picture = std::ranges::find(pictures, *lastUsed, &PadPicture::pad);
            const u32 column = picture != pictures.end() ? 3 + (picture - pictures.begin()) : 2;
            ctx.ebp = static_cast<u16>(column * *reinterpret_cast<u32*>(ctx.esp + 0x20));
            *reinterpret_cast<u32*>(ctx.esp + 0x10) = static_cast<u16>(ctx.esi * ctx.edi);
            ctx.eip = textEnd;
        }
    );
    Utils::injectHook(lastUsed != nullptr, module, hudHook,
        [](SafetyHookContext& ctx) {
            struct PadTexture {
                GUID pad;
                u32 unused;
                void* texture;
            };
            std::span textures(*reinterpret_cast<PadTexture**>(ctx.esi + 0x20), *reinterpret_cast<u32*>(ctx.esi + 0x24));
            auto isUsed = [](const PadTexture& t) { return t.pad == *lastUsed && t.texture != nullptr; };
            if (std::ranges::none_of(textures, isUsed)) {
                ctx.eip = xboxTexture;
            }
        }
    );
}

/**
 * @brief Lists the input devices (HID) that are plugged in now.
 *
 * @return std::string The device paths in upper case, each ends with a null, or an empty string if Windows gave no list.
 */
std::string listInputDevices() {
    GUID hid{ 0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };  // GUID_DEVINTERFACE_HID
    std::string list;
    CONFIGRET result;
    do {
        ULONG size = 0;
        result = CM_Get_Device_Interface_List_SizeA(&size, &hid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (result != CR_SUCCESS) {
            return {};
        }
        list.resize(size);
        result = CM_Get_Device_Interface_ListA(&hid, nullptr, list.data(), size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    } while (result == CR_BUFFER_SMALL);  // A device was plugged in between the two calls.
    if (result != CR_SUCCESS) {
        return {};
    }
    CharUpperBuffA(list.data(), static_cast<DWORD>(list.size()));
    return list;
}

/**
 * @brief Stops the game from freezing at device changes that bring no input device, such as a USB stick.
 *
 * @details
 * Windows tells every window that some device changed (`WM_DEVICECHANGE`), and the game also asks for a message about
 * each USB device that comes or goes (`FUN_00820b00`). For each of these messages the game sets up DirectInput again
 * and looks for controllers, on the thread that also handles its window: about 0.12 s, plus about 0.2 s for each
 * controller DirectInput finds.
 *
 * How was this found?
 * The window procedure (`FUN_00820c20`) sets the flag `0x01b83e27` and the next input update (`FUN_00823390`) then
 * calls `FUN_008229e0`. Timed in the game, 0.12 s are DirectInput's `EnumDevices`. The time for each controller is
 * `FUN_00822660`, which asks WMI for all devices of the PC to see if the controller is an XInput one. Those have `IG_`
 * in their id and the game skips them, because it reads them through XInput.
 *
 * Why it works:
 * - Every controller DirectInput can find is in Windows' list of input devices, which takes about 0.2 ms to read. The
 *   `search` hook keeps the list from before each search. The `message` hook hides a message from the game's test (`eax` is
 *   its `wParam`) if the list is still the same, so a new controller, mouse or keyboard is still found as before. If a
 *   controller could not be opened (`FUN_00822540`, called at `0x008229af`, returns 0), no message is hidden, so the next
 *   one tries it again. The `opened` hook keeps that.
 * - The paths in that list have the same ids as WMI's answer, so the `XInput` hook looks there instead. It also knows the form
 *   of Bluetooth controllers, `VID&0002045E_PID&02FD`. The game does not, and read Xbox ones twice, with A as X.
 * - With Steam Input on, DirectInput finds Steam's own controller (28DE:11FF), which neither list has. The game then read
 *   the controller twice and showed the keys, as it has no pictures for that one. The `XInput` hook counts it as XInput.
 * - `FUN_00822070` returns 0 if it cannot read a controller, but its caller only skips negative results. The empty state
 *   then counts as "up" held down until the next search, which hidden messages put off. The patch (`js` to `je`) skips it.
 * - A controller that was just found or lost is not acquired yet. `FUN_00822070` then acquires it and returns 1, still with
 *   the empty state: "up" for one update. The other patch (`setns al` to `xor al, al`) makes it return 0 there as well.
 *
 * What is left is one `EnumDevices` for each change of that list. A device with several entries can cause more than one.
 *
 * Without a list the game does all of it its own way.
 *
 * Known limit: a DirectInput controller that goes and comes back before the game reads its messages, for example while
 * the PC wakes from sleep, counts as unchanged. The game then keeps its old device and only acquires it again
 * (`FUN_00822070`). If that fails, the controller does nothing until the next change. If that ever happens with a real
 * one, compare arrival times too.
 *
 * @return void
 */
void fixDeviceChangeFreeze() {
    static std::string devices;     // The input devices at the game's last search for controllers.
    static bool failed = false;     // A controller could not be opened in that search.
    static SafetyHookInline isXInputHook;
    Utils::SignatureHook searchHook {
        .tag = "fixDeviceChangeFreeze (search)",
        .signature = "53    55    8B 6C 24 0C    6A 00    8D 9E 00 24 00 00"
    };
    Utils::SignatureHook messageHook {
        .tag = "fixDeviceChangeFreeze (message)",
        .signature = "8B C5    83 E8 07    74 0C    2D F9 7F 00 00    74 05    83 E8 04    75 07    C6 05",
        .offset = 2
    };
    Utils::SignatureHook openedHook {
        .tag = "fixDeviceChangeFreeze (opened)",
        .signature = "56    8B 75 0C    E8 ?? ?? ?? ??    56    8B F8    E8 ?? ?? ?? ??    5F    5E    8B E5",
        .offset = 9
    };
    Utils::SignatureHook xinputHook {
        .tag = "fixDeviceChangeFreeze (XInput)",
        .signature = "81 EC 88 00 00 00    53    55    56    57    33 DB    6A 4C"
    };
    Utils::SignaturePatch unreadablePatch {
        .tag = "fixDeviceChangeFreeze (unreadable)",
        .signature = "85 C0    0F 88 ?? ?? ?? ??    BB FE FF FF FF",
        .patch = "84",
        .patchOffset = 3
    };
    Utils::SignaturePatch acquiredPatch {
        .tag = "fixDeviceChangeFreeze (acquired)",
        .signature = "57    FF D1    8B F0    33 C0    5F    85 F6    5E    0F 99 C0",
        .patch = "30 C0 90",
        .patchOffset = 11
    };
    bool enable = yml.masterEnable;
    Utils::injectPatch(enable, module, unreadablePatch);
    Utils::injectPatch(enable, module, acquiredPatch);
    Utils::injectHook(enable, module, searchHook,
        [](SafetyHookContext& ctx) {
            devices = listInputDevices();
            failed = false;
        }
    );
    Utils::injectHook(enable, module, openedHook,
        [](SafetyHookContext& ctx) {
            failed = failed || ctx.eax == 0;
        }
    );
    Utils::injectHook(enable, module, messageHook,
        [](SafetyHookContext& ctx) {
            if (!failed && !devices.empty() && devices == listInputDevices()) {
                ctx.eax = 0;
            }
        }
    );
    // The product id is in the high word, the vendor id in the low word.
    auto isXInput = +[](const u32* product) -> i32 {
        constexpr u32 steamController = 0x11FF28DE;
        if (*product == steamController) {
            return 1;
        }
        if (devices.empty()) {
            return isXInputHook.ccall<i32>(product);
        }
        std::string id = std::format("VID_{:04X}&PID_{:04X}", *product & 0xFFFF, *product >> 16);
        std::string bluetoothId = std::format("{:04X}_PID&{:04X}", *product & 0xFFFF, *product >> 16);
        for (const char* path = devices.c_str(); *path != '\0'; path += strlen(path) + 1) {
            if ((strstr(path, id.c_str()) != nullptr || strstr(path, bluetoothId.c_str()) != nullptr) && strstr(path, "IG_") != nullptr) {
                return 1;
            }
        }
        return 0;
    };
    Utils::injectInlineHook(enable, module, xinputHook, isXInputHook, isXInput);
}

/**
 * @brief Brings music and voices back when the window was in the background for only a moment.
 *
 * @details
 * The game pauses all streamed sound when its window loses the focus. If it had the focus back within about 0.05 s at
 * 60 FPS, or 0.1 s with 30 steps per second, the sound stayed paused until the next, longer loss. A unit whose voice
 * line was paused like that never started its turn, because the game waits for the line to end.
 *
 * How was this found?
 * The window procedure (`FUN_00820c20`) pauses the sound at `WM_ACTIVATEAPP`, but does not resume it. The main loop
 * (`FUN_00821960`) does that, if the flag `0x0176f1a6` is 0. It clears the flag only after three passes in the
 * background, when it stops the game.
 *
 * Why it works:
 * The hook sets the flag at every `WM_ACTIVATEAPP`. It is 0 when the window is active, so the next pass resumes the
 * sound. It is 1 when the window is not, so a focus that comes and goes within one pass, for example while the game
 * loads, does not start the sound in the background.
 *
 * The same message also keeps the screen on while the window is active. Windows does not count a controller as input, so
 * it turned the screen off during long play, and the game never asks it not to.
 *
 * @return void
 */
void fixFocusSound() {
    static u8* soundResumed = nullptr;
    // `cmp ebp, 1; je; cmp ebp, 2; je; mov byte [windowActive], 0`. ebp is the message's wParam.
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "83 FD 01    74 ??    83 FD 02    74 ??    C6 05 ?? ?? ?? ?? 00"
    };
    if (yml.masterEnable) {
        // The main loop in the background: `push 10; call [Sleep]; mov byte [soundResumed], 0; jmp`.
        soundResumed = resolveOperand<u8>("6A 0A    FF 15 ?? ?? ?? ??    C6 05 ?? ?? ?? ?? 00    E9", 0x0A);
    }
    Utils::injectHook(soundResumed != nullptr, module, hook,
        [](SafetyHookContext& ctx) {
            bool active = ctx.ebp == WA_ACTIVE || ctx.ebp == WA_CLICKACTIVE;
            *soundResumed = !active;
            SetThreadExecutionState(active ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED : ES_CONTINUOUS);
        }
    );
}

/**
 * @brief Keeps F10 and Alt+Space from stopping the game.
 *
 * @details
 * Windows opens the menu of a window with these keys. The game's window shows none, but Windows waited in it until another
 * key was pressed, and the game stood still.
 *
 * How was this found?
 * The window procedure (`FUN_005cd380`) drops only Enter and Alt of the keys that come as `WM_SYSKEYDOWN`. The others get to
 * `DefWindowProc`, which sends `WM_SYSCOMMAND` with `SC_KEYMENU` for these two.
 *
 * Why it works:
 * At `0x005cd3da` EAX is the message and ESI its `wParam`. The game answers message 0x233 with 0 and does nothing else, so
 * this one counts as that. Alt+F4 and Alt+Enter are other messages.
 *
 * @return void
 */
void fixMenuKeys() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "3D 33 02 00 00    75 11    33 C0    5E    5D    C2 10 00    83 FE 0D"
    };
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            if (ctx.eax == WM_SYSCOMMAND && (ctx.esi & 0xFFF0) == SC_KEYMENU) {
                ctx.eax = 0x233;
            }
        }
    );
}

/**
 * @brief Turns Alt+Enter off when DXVK runs in exclusive full screen.
 *
 * @details
 * DXVK puts its own window procedure in front of the game's in full screen and takes it out when the game leaves it.
 * NVIDIA's Vulkan driver puts one in front of that. DXVK then cannot take its own out, and it no longer knows the game's,
 * so the game gets no more messages: closing the window leaves the game running without one.
 *
 * How was this found?
 * After Alt+Enter with `dxvk: true` and `borderless: false`, the game stayed in memory when its window was closed. The window
 * procedure was the one of `opengl32.dll`. Without DXVK, without Alt+Enter or in a borderless window it closes.
 *
 * Why it works:
 * `0x005cd406` asks for the switch when Alt+Enter is pressed. Alt+Tab does not leave full screen for good.
 *
 * @return void
 */
void keepDxvkFullScreen() {
    Utils::SignaturePatch patch {
        .tag = __func__,
        .signature = "83 FE 0D    74 19    83 FE 12",
        .patch = "90 90 90 90 90 90 90",
        .patchOffset = 0x1e
    };
    Utils::injectPatch(yml.masterEnable && yml.dxvk && !yml.borderless, module, patch);
}

/**
 * @brief Keeps effect sounds from staying silent after a cut-in that ends early.
 *
 * @details
 * `FUN_00471ea0` runs the cut-in of a potential (`SlgPotentialCutinProduction`). Its first update turns the effects down
 * through `[0x01b835dc]+0x1ed6c`, the volume they fade to. If no unit is active at that moment, it then ends the cut-in
 * at once, but only the normal end at `0x00471f27` turns the volume up again. The effects would stay silent until the
 * next cut-in ends.
 *
 * How was this found?
 * By reading every place that changes that volume.
 *
 * Why it works:
 * The patch turns the early end into a jump to the normal one. Both destroy the cut-in's picture and set the same final
 * state, and they need the same registers and stack.
 *
 * @return void
 */
void fixCutInSound() {
    Utils::SignaturePatch patch {
        .tag = __func__,
        .signature = "8B 80 30 02 00 00    89 44 24 ??    3B C7    75 33    8B 8E 88 00 00 00    3B CF    74 0D",
        .patch = "E9 FE FE FF FF",
        .patchOffset = 0x14
    };
    Utils::injectPatch(yml.masterEnable, module, patch);
}

/**
 * @brief Copies the saves to `savedata_backup` at start and after each save (`saveBackups`).
 *
 * @details
 * The game empties the old file before it writes a save (`CREATE_ALWAYS` at `0x007e62e4`). If the game or the PC crashes
 * before the save is complete, the slot is lost.
 *
 * How was this found?
 * `FUN_006c20e0` is the save task, with its state at `[task+0x78]+0x08`. State 5 writes the file, all of it before it goes
 * on, and closes it.
 *
 * Why it works:
 * After state 5, saved or canceled, the task goes through `0x006c25dd` into state 99, its end. The file is closed
 * there. State 99 leads to the same place, so only the first pass counts.
 *
 * @return void
 */
void installSaveBackups() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "8B 53 78    C7 42 08 63 00 00 00    8B 43 78    C7 40 0C 00 00 00 00    8B 8C 24 5C 33 00 00"
    };
    bool enable = yml.masterEnable && yml.saveBackups;
    if (enable) {
        backupSaves();
    }
    Utils::injectHook(enable, module, hook,
        [](SafetyHookContext& ctx) {
            uintptr_t state = *reinterpret_cast<uintptr_t*>(ctx.ebx + 0x78);
            if (*reinterpret_cast<i32*>(state + 0x08) != 99) {
                backupSaves();
            }
        }
    );
}

/**
 * @brief The entry for a function in a module's import table, which every call of that import goes through.
 *
 * @return void** The entry, or nullptr if the module does not import the function by name.
 */
void** findImport(HMODULE importer, const char* name) {
    u8* base = reinterpret_cast<u8*>(importer);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    u32 imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (imports == 0) {
        return nullptr;
    }
    for (auto* dll = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports); dll->Name != 0; dll++) {
        if (dll->OriginalFirstThunk == 0) {
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + dll->OriginalFirstThunk);
        auto* entries = reinterpret_cast<void**>(base + dll->FirstThunk);
        for (; names->u1.AddressOfData != 0; names++, entries++) {
            if (!IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) &&
                strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name) == 0) {
                return entries;
            }
        }
    }
    return nullptr;
}

/**
 * @brief Goes from the start of the game to the title without anything to watch (`skipLogo`).
 *
 * @details
 * From the first frame to the title the game runs this:
 * - The process `VlLoading` loads the picture of "Now Loading" and shows it. Behind it the game loads what it always needs.
 * - The state "Boot Check" runs the sequence "Boot Checker" (`FUN_005cd9e0`, state at `+0x60`). State 5 opens
 *   `MOVIE/SEGALOGO.SFD` (3 s), state 10 starts loading the system data, and the states after it wait for the movie to end
 *   and for the system data.
 * - The state "Title Menu" loads the title, plays `MOVIE/OPENING.SFD` and opens the menu.
 *
 * How was this found?
 * - The logo's file name is used only at `0x005cdb43`, in state 5.
 * - The function that shows "Now Loading" (`FUN_005e7670`) has one call at start: at `0x005e7431`, in the update of
 *   `VlLoading`, when its picture is loaded.
 * - The opening movie is a page of the title's interface, `TitleInterfaceAdvertise` (`FUN_006cf9b0`). `FUN_006d0870`
 *   opens it or the menu, by the argument of "Title Sequence". "Title Menu" (`FUN_00605620`) passes 1 for the menu if its
 *   field `+0xf4` is 0. The field is set to 1 in two places: at `0x006055c3`, when "Boot Checker" is done, and at
 *   `0x00605760`, when the title closes because nobody pressed START for a minute. The game then starts over from
 *   "Boot Check", with the logo and the movie.
 *
 * Why it works:
 * - Logo: state 0 jumps to state 5 because the sequence always asks for the movie (`+0x8c`). The jump now goes to state 10.
 *   The movie object (`+0x90`) then stays null, which the game handles as a movie that could not be opened: it counts as
 *   over, nothing is drawn, and nothing is freed at the end. Loading is not touched, and the title still waits for it.
 * - "Now Loading": `FUN_005e7670` also turns on the fast updates for loading (`0x01b83e9c`), so it still runs. The hook
 *   behind the call only takes back the fade-in (`+0x84`). The picture stays hidden, as it is between two loading screens,
 *   and the screen stays black. Later loading screens set `+0x84` themselves.
 * - Opening movie: without the write at `0x006055c3` the field stays 0, as when a player returns from a battle to the title.
 *   The write at `0x00605760` is not touched, so the movie still plays after a minute without input.
 *
 * @return void
 */
void skipLogo() {
    bool enable = yml.masterEnable && yml.skipLogo;

    Utils::SignaturePatch logoPatch {
        .tag = "skipLogo_logo",
        .signature = "0F 85 E3 00 00 00    8B 4E 7C    8B 46 78    51    BB 01 00 00 00",
        .patch = "0F 85 67 01 00 00"    // jne 0x005cdb94
    };
    Utils::injectPatch(enable, module, logoPatch);

    Utils::SignatureHook loadingHook {
        .tag = "skipLogo_loading",
        .signature = "D9 9E 90 00 00 00    81 4E 08 00 00 00 20    A1 ?? ?? ?? ??    E8 ?? ?? ?? ??    8B 4C 24 14",
        .offset = 0x17
    };
    Utils::injectHook(enable, module, loadingHook,
        [](SafetyHookContext& ctx) {
            *reinterpret_cast<u32*>(ctx.esi + 0x84) = 0;
        }
    );

    Utils::SignaturePatch openingPatch {
        .tag = "skipLogo_opening",
        .signature = "01 78 08    89 BE F4 00 00 00    5F    5E    C3",
        .patch = "90 90 90 90 90 90",
        .patchOffset = 0x03
    };
    Utils::injectPatch(enable, module, openingPatch);
}

/**
 * @brief Opens a page of the book for input as soon as it is known that it has nothing new to announce.
 *
 * @details
 * State 8 of a page (`+0x6c`) looks for something new to announce, such as an episode. `FUN_005921e0` looks for one kind
 * per update, with its own state at `+0x74`. If nothing is new, the page takes input only 14 updates later, each time the
 * player comes back to the book. That is half a second.
 *
 * How was this found?
 * By logging the states of the page after a movie: 8 stays for 14 updates, without a timer or a file.
 *
 * Why it works:
 * `FUN_005926c0` calls it at `0x005926dd` while `+0x70` is 0. The hook behind the call goes back to it for as long as that
 * is so. Each call either goes on to the next thing or changes `+0x70`, so this ends. If there is something to announce,
 * `+0x70` changes too and the page shows it as before.
 *
 * @return void
 */
void fixBookWait() {
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "E8 ?? ?? ?? ??    8B C3    5F    5E    5B    C3    8B FE    89 9E B8 00 00 00",
        .offset = 5
    };
    static uintptr_t search = 0;
    if (yml.masterEnable) {
        search = Utils::patternScan(module.address, hook.signature);
    }
    Utils::injectHook(yml.masterEnable, module, hook,
        [](SafetyHookContext& ctx) {
            if (*reinterpret_cast<u32*>(ctx.esi + 0x70) == 0) {
                ctx.eip = search;
            }
        }
    );
}

/**
 * @brief Fades the music out faster where the screen is already black and the game waits for it.
 *
 * @details
 * `FUN_00583530` fades the music out over a number of updates, 30 almost everywhere (`0x008c336c`). After the title's
 * menu, for a new game or the save list, and after leaving a room in headquarters, the game starts it on a black screen
 * and goes on only when it is over.
 *
 * How was this found?
 * By logging what still changes on the black screen: only the music's own counter (`0x007fc4c5`).
 *
 * Why it works:
 * The two instructions that pass the 30 (`0x006d27da` and `0x00659fe2`) read `musicFade` instead, 0.13 s at every refresh
 * rate. The 30 itself has other readers and stays. Everywhere else the game waits behind a fade, where the steps are
 * shorter, see `nextStep` in fixed_step.cpp.
 *
 * @return void
 */
void fixMusicWait() {
    const f32* address = &FixedStep::musicFade;
    std::string operand = Utils::bytesToString(std::span(reinterpret_cast<const u8*>(&address), sizeof(address)));

    Utils::SignaturePatch titlePatch {
        .tag = "fixMusicWait_title",
        .signature = "83 7E 70 03    75 62    83 3D ?? ?? ?? ?? 00    74 11    D9 05",
        .patch = operand,
        .patchOffset = 0x11
    };
    Utils::injectPatch(yml.masterEnable, module, titlePatch);

    Utils::SignaturePatch roomPatch {
        .tag = "fixMusicWait_room",
        .signature = "C7 86 9C 00 00 00 02 00 00 00    74 11    D9 05",
        .patch = operand,
        .patchOffset = 0x0e
    };
    Utils::injectPatch(yml.masterEnable, module, roomPatch);
}

/**
 * @brief Writes an import table entry, which is read-only memory.
 */
void writeImport(void** entry, void* function) {
    DWORD oldProtect;
    VirtualProtect(entry, sizeof(*entry), PAGE_READWRITE, &oldProtect);
    *entry = function;
    VirtualProtect(entry, sizeof(*entry), oldProtect, &oldProtect);
}

/// `Direct3DCreate9`. Not `decltype(&Direct3DCreate9)`, which would make this DLL import d3d9.dll.
typedef IDirect3D9* (WINAPI* CreateD3D9Fn)(UINT version);

/**
 * @brief Calls DXVK's `Direct3DCreate9` and survives it crashing. A function of its own, as `__try` needs.
 */
IDirect3D9* tryCreateD3D9(CreateD3D9Fn create, UINT version) {
    __try {
        return create(version);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

/**
 * @brief Loads DXVK and creates its `IDirect3D9`.
 *
 * @details
 * DXVK 3.2.1 does not return an error on a PC it cannot run on. Without Vulkan it calls a null pointer. Without a graphics
 * card and driver it supports it throws a C++ exception that nothing catches, so its runtime calls `abort`, which ends the
 * game. While DXVK starts, its import of `abort` therefore raises a Windows exception instead, and `tryCreateD3D9` catches
 * both. What DXVK leaves behind is never used again.
 *
 * @return IDirect3D9* nullptr if DXVK cannot run here.
 */
IDirect3D9* createDxvk(const std::filesystem::path& path, UINT version) {
    // No message box about a damaged file.
    DWORD errorMode;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &errorMode);
    HMODULE dxvk = LoadLibraryW(path.c_str());
    DWORD error = GetLastError();
    SetThreadErrorMode(errorMode, nullptr);
    if (dxvk == nullptr) {
        spdlog::error("useDxvk : Could not load dxvk/d3d9.dll next to this log (error {})", error);
        return nullptr;
    }
    auto create = reinterpret_cast<CreateD3D9Fn>(GetProcAddress(dxvk, "Direct3DCreate9"));
    void** abortImport = findImport(dxvk, "abort");
    if (create == nullptr || abortImport == nullptr) {
        spdlog::error("useDxvk : dxvk/d3d9.dll is not DXVK");
        return nullptr;
    }
    void* abortFn = *abortImport;
    writeImport(abortImport, reinterpret_cast<void*>(+[]() {
        RaiseException(STATUS_FATAL_APP_EXIT, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    }));
    IDirect3D9* d3d9 = tryCreateD3D9(create, version);
    writeImport(abortImport, abortFn);
    if (d3d9 == nullptr) {
        spdlog::error("useDxvk : DXVK does not work with this graphics card or driver, see Valkyria_d3d9.log in the game folder");
    }
    return d3d9;
}

/**
 * @brief Runs the game on DXVK, which translates Direct3D 9 to Vulkan (`dxvk`).
 *
 * @details
 * Valkyria.exe imports a single function from d3d9.dll, `Direct3DCreate9`, and calls it once (`0x008262ad`). Its import
 * entry is pointed at a function that loads `dxvk/d3d9.dll` from the folder of this DLL. If that fails, the function that
 * was in the entry before is called, so the game runs as without DXVK.
 *
 * DXVK is loaded at that call and not here, because DllMain holds the loader lock.
 *
 * @return void
 */
void useDxvk() {
    static std::filesystem::path path;
    static CreateD3D9Fn original;
    if (!yml.masterEnable || !yml.dxvk) {
        return;
    }
    void** entry = findImport(module.address, "Direct3DCreate9");
    if (entry == nullptr) {
        LOG("Did not find the import of Direct3DCreate9");
        return;
    }
    // The working directory is this DLL's folder only while it is being loaded.
    path = std::filesystem::absolute("dxvk/d3d9.dll");
    original = reinterpret_cast<CreateD3D9Fn>(*entry);
    CreateD3D9Fn create = [](UINT version) -> IDirect3D9* {
        // A second start would wait forever for a lock that the failed one still holds.
        static bool failed = false;
        if (!failed) {
            if (IDirect3D9* d3d9 = createDxvk(path, version)) {
                spdlog::info("useDxvk : The game runs on DXVK");
                return d3d9;
            }
            failed = true;
            spdlog::error("useDxvk : The game starts without dxvk/d3d9.dll");
        }
        return original(version);
    };
    writeImport(entry, reinterpret_cast<void*>(create));
}

/**
 * @brief Entry point for a DLL, called by the system when the DLL is loaded or unloaded.
 *
 * @details
 * - **DLL_PROCESS_ATTACH**: Initializes logging, reads the configuration and applies every fix. Ultimate
 *   ASI Loader loads this DLL on the game's main thread from the game's first kernel32 call, before the
 *   C++ static initializers that build the screen struct and the UI screen table. Applying the fixes here,
 *   synchronously, guarantees they are in place before that. The log stays open: the resolution hook can
 *   still report a screen too wide to fix when the static initializers run.
 *
 * - **DLL_PROCESS_DETACH**: Closes the log when the DLL is unloaded with FreeLibrary.
 *
 * - **DLL_THREAD_ATTACH**, **DLL_THREAD_DETACH**: No action is taken.
 *
 * @param hModule Handle to the DLL module. This parameter is used to identify the DLL.
 * @param ul_reason_for_call Indicates the reason for the call (e.g., process attach, thread attach).
 * @param lpReserved Reserved for future use. This parameter is typically NULL.
 * @return BOOL Always returns TRUE to indicate successful execution.
 */
BOOL APIENTRY DllMain(
    HMODULE hModule,
    DWORD  ul_reason_for_call,
    LPVOID lpReserved
) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        try {
            logOpen();
        }
        catch (const std::exception&) {
            // The log file could not be created. Run the game unmodified rather than crash it at startup.
            return TRUE;
        }
        try {
            readYml();
            resolveShared();
            fixLargeAddressAware();
            useDxvk();
            fixDisplayMode();
            fixRenderTargetCopies();
            fixResolution();
            fixTextLayout();
            fixTalkPanels();
            fixHud();
            fixFullscreenBackgrounds();
            fixFades();
            fixHudMarkers();
            fixEvasion();
            fixEvasionTiming();
            fixStuckEnemyTank();
            fixShotSpread();
            fixLadders();
            fixMarmotaRamp();
            fixTankMouse();
            fixAimWithBoth();
            fixCoverView();
            fixEyeMarks();
            fixHudModels();
            fixRadar();
            fixSaveLoad();
            fixGrassCulling();
            fixCommandCursor();
            fixCommandMapEdges();
            fixCommandSelection();
            fixMovieBars();
            fixBookPageMesh();
            fixFullscreenSprites();
            fixEffects2d();
            fixErrorMessage();
            fixLeavingFullScreen();
            fixSmallAim();
            fixPlayTime();
            fixPictureBlur();
            fixInkLines();
            fixPaperGrain();
            fixPencilStrokes();
            fixTextureSharpness();
            fixFlatTextures();
            fixPlayStationPrompts();
            fixPlayStationButtons();
            fixPadPrompts();
            fixDeviceChangeFreeze();
            fixFocusSound();
            fixMenuKeys();
            keepDxvkFullScreen();
            fixCutInSound();
            skipLogo();
            fixBookWait();
            fixMusicWait();
            installSaveBackups();
            if (yml.masterEnable) {
                addMenuWheel();
                fixMenuStick();
                fixMovieVolume();
                setVoiceVolume(yml.voiceVolume);
                BattleOptions::install(module, yml.battle);
                followSoundDevice();
                FixedStep::blendEnemyRanges = yml.battle.showEnemyRanges;
                FixedStep::install(yml.cap, yml.enemyTurnSpeed, engine.pads, engine.activePad, yml.hideHudKey);
            }
        }
        catch (const std::exception& e) {
            spdlog::error("DllMain : {}; the fixes installed before this point stay active", e.what());
        }
        break;
    case DLL_PROCESS_DETACH:
        // lpReserved is null for FreeLibrary; at process exit other threads are already gone and nothing
        // needs releasing.
        if (lpReserved == nullptr) {
            logClose();
        }
        break;
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        break;
    }
    return TRUE;
}

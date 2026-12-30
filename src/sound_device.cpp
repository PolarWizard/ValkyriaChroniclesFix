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
 * @file sound_device.cpp
 * @brief Moves the sound to the new output device when Windows' default device changes.
 */

#include <windows.h>
#include <xaudio2.h>
#include <algorithm>
#include <array>
#include <utility>

#include "sound_device.hpp"
#include "utils.hpp"

namespace
{
    constexpr u32 gameChannels = 6;         ///< The game mixes all its sound to 5.1.
    constexpr u32 sampleRate = 48000;

    /// How XAudio2 2.7 mixes 5.1 (front left and right, center, subwoofer, back left and right) to stereo. Measured with a
    /// tone on one channel at a time. Windows' own mix, which 2.9 would get, is 3.4 times as loud and drops the subwoofer.
    constexpr std::array<f32, 2 * gameChannels> stereoMix {
        0.29455f, 0.0f, 0.20818f, 0.09091f, 0.25182f, 0.15455f,
        0.0f, 0.29455f, 0.20818f, 0.09091f, 0.15455f, 0.25182f,
    };

#pragma pack(push, 1)
    /// `XAUDIO2_DEVICE_DETAILS` of XAudio2 2.7.
    struct DeviceDetails {
        WCHAR id[256];
        WCHAR name[256];
        i32 role;
        WAVEFORMATEXTENSIBLE format;
    };
#pragma pack(pop)
    static_assert(sizeof(DeviceDetails) == 0x42C);

    /// `XAUDIO2_VOICE_DETAILS` of XAudio2 2.7.
    struct VoiceDetails {
        u32 flags;
        u32 channels;
        u32 sampleRate;
    };

    /// The export. `XAudio2Create` in the header is an inline function with another calling convention.
    typedef HRESULT (__stdcall* CreateFn)(IXAudio2** xaudio, UINT32 flags, XAUDIO2_PROCESSOR processor);
    typedef void (__stdcall* GetVoiceDetailsFn)(IXAudio2Voice* voice, XAUDIO2_VOICE_DETAILS* details);
    typedef void (__stdcall* GetStateFn)(IXAudio2SourceVoice* voice, XAUDIO2_VOICE_STATE* state, UINT32 flags);

    /**
     * @brief A copy of the method table of one class of voices, in which one method has the form of XAudio2 2.7.
     */
    struct VoiceTable {
        /// The methods in front, `IXAudio2SourceVoice` has 29, may be followed by others that XAudio2 calls itself.
        std::array<void*, 128> methods {};
        void* original = nullptr;

        void copy(void* voice, size_t slot, void* replacement) {
            std::copy_n(*static_cast<void***>(voice), methods.size(), methods.data());
            original = std::exchange(methods[slot], replacement);
        }

        void use(void* voice) {
            *static_cast<void***>(voice) = methods.data();
        }
    };
    VoiceTable mixTable;
    VoiceTable sourceTable;

    void __stdcall getVoiceDetails(IXAudio2Voice* voice, VoiceDetails* details) {
        XAUDIO2_VOICE_DETAILS current;
        reinterpret_cast<GetVoiceDetailsFn>(mixTable.original)(voice, &current);
        *details = { current.CreationFlags, current.InputChannels, current.InputSampleRate };
    }

    void __stdcall getState(IXAudio2SourceVoice* voice, XAUDIO2_VOICE_STATE* state) {
        reinterpret_cast<GetStateFn>(sourceTable.original)(voice, state, 0);
    }

    /**
     * @brief XAudio2 2.9 with the methods of `IXAudio2` 2.7, in their order.
     *
     * @details
     * What the game gets as its mastering voice is a 5.1 submix voice, which goes to the real, stereo one.
     */
    class Engine {
    public:
        virtual HRESULT __stdcall QueryInterface(REFIID, void**) { return E_NOINTERFACE; }
        virtual ULONG __stdcall AddRef() { return 1; }  // The game has a single reference.
        virtual ULONG __stdcall Release() {
            // The game has destroyed the mix before.
            master->DestroyVoice();
            xaudio->Release();
            return 0;
        }
        virtual HRESULT __stdcall GetDeviceCount(UINT32* count) { *count = 1; return S_OK; }
        virtual HRESULT __stdcall GetDeviceDetails(UINT32, DeviceDetails* out) { *out = device; return S_OK; }
        virtual HRESULT __stdcall Initialize(UINT32, UINT32) { return S_OK; }
        virtual HRESULT __stdcall RegisterForCallbacks(IXAudio2EngineCallback* callback) { return xaudio->RegisterForCallbacks(callback); }
        virtual void __stdcall UnregisterForCallbacks(IXAudio2EngineCallback* callback) { xaudio->UnregisterForCallbacks(callback); }
        virtual HRESULT __stdcall CreateSourceVoice(IXAudio2SourceVoice** voice, const WAVEFORMATEX* format, UINT32 flags, f32 maxRatio,
                IXAudio2VoiceCallback* callback, const XAUDIO2_VOICE_SENDS* sends, const XAUDIO2_EFFECT_CHAIN* effects) {
            XAUDIO2_SEND_DESCRIPTOR toMix { 0, mix };
            XAUDIO2_VOICE_SENDS mixOnly { 1, &toMix };
            HRESULT result = xaudio->CreateSourceVoice(voice, format, flags, maxRatio, callback, sends != nullptr ? sends : &mixOnly, effects);
            if (SUCCEEDED(result)) {
                if (sourceTable.original == nullptr) {
                    sourceTable.copy(*voice, 25, reinterpret_cast<void*>(getState));
                }
                sourceTable.use(*voice);
            }
            return result;
        }
        virtual HRESULT __stdcall CreateSubmixVoice(IXAudio2SubmixVoice**, UINT32, UINT32, UINT32, UINT32, const XAUDIO2_VOICE_SENDS*,
                const XAUDIO2_EFFECT_CHAIN*) { return E_NOTIMPL; }  // The game never calls it.
        virtual HRESULT __stdcall CreateMasteringVoice(IXAudio2Voice** voice, UINT32, UINT32, UINT32, UINT32, const XAUDIO2_EFFECT_CHAIN*) {
            *voice = mix;
            return S_OK;
        }
        virtual HRESULT __stdcall StartEngine() { return xaudio->StartEngine(); }
        virtual void __stdcall StopEngine() { xaudio->StopEngine(); }
        virtual HRESULT __stdcall CommitChanges(UINT32 operationSet) { return xaudio->CommitChanges(operationSet); }
        virtual void __stdcall GetPerformanceData(XAUDIO2_PERFORMANCE_DATA* data) { xaudio->GetPerformanceData(data); }
        virtual void __stdcall SetDebugConfiguration(const XAUDIO2_DEBUG_CONFIGURATION* debug, void*) { xaudio->SetDebugConfiguration(debug); }

        /**
         * @brief Creates the engine and its voices, and tries on a voice what the game will do.
         *
         * @param old The game's own engine, which has the same method table.
         * @return const char* Why it cannot be used, or nullptr.
         */
        const char* start(Engine* old) {
            if (FAILED(old->GetDeviceDetails(0, &device))) {
                return "there is no output device";
            }
            if (device.format.Format.nChannels != 2) {
                return "the output is not stereo";
            }
            HMODULE dll = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            auto create = dll != nullptr ? reinterpret_cast<CreateFn>(GetProcAddress(dll, "XAudio2Create")) : nullptr;
            if (create == nullptr) {
                return "this Windows has no XAudio2 2.9";
            }
            if (FAILED(create(&xaudio, 0, XAUDIO2_DEFAULT_PROCESSOR))) {
                return "XAudio2 2.9 does not start";
            }
            // No device named: XAudio2 then follows Windows' default device.
            if (FAILED(xaudio->CreateMasteringVoice(&master, 2, sampleRate, 0, nullptr))) {
                xaudio->Release();
                return "XAudio2 2.9 cannot open the output device";
            }
            bool works = false;
            if (SUCCEEDED(xaudio->CreateSubmixVoice(&mix, gameChannels, sampleRate))) {
                mixTable.copy(mix, 0, reinterpret_cast<void*>(getVoiceDetails));
                mixTable.use(mix);
                works = SUCCEEDED(mix->SetOutputMatrix(master, gameChannels, 2, stereoMix.data())) && testVoice();
                if (!works) {
                    mix->DestroyVoice();
                }
            }
            if (!works) {
                Release();
                return "XAudio2 2.9 does not work as expected";
            }
            return nullptr;
        }

    private:
        /**
         * @brief Does with a voice what the game does, without a sound.
         */
        bool testVoice() {
            WAVEFORMATEX format { WAVE_FORMAT_PCM, gameChannels, sampleRate, sampleRate * gameChannels * 2, gameChannels * 2, 16, 0 };
            IXAudio2SourceVoice* voice = nullptr;
            if (FAILED(CreateSourceVoice(&voice, &format, 0, 2.0f, nullptr, nullptr, nullptr))) {
                return false;
            }
            std::array<f32, gameChannels * gameChannels> silence {};
            bool works = SUCCEEDED(voice->SetOutputMatrix(mix, gameChannels, gameChannels, silence.data()));
            voice->DestroyVoice();
            return works;
        }

        IXAudio2* xaudio = nullptr;
        IXAudio2MasteringVoice* master = nullptr;
        IXAudio2SubmixVoice* mix = nullptr;
        DeviceDetails device {};
    } engine;
}

/**
 * @brief Moves the sound to the new output device when Windows' default device changes.
 *
 * @details
 * The game opens the default device when it starts and stays with it. After a change in Windows, or with headphones plugged
 * in later, the sound stayed where it was, or was gone until the next start.
 *
 * How was this found?
 * `FUN_00723650` creates XAudio2 2.7 and stores it at `0x01b84490`. Its only caller, `FUN_007dda60`, looks for the device
 * chosen in the launcher (id at `0x01b93c28`, empty for the default one) and creates the one mastering voice. All sound,
 * that of the movies too, goes through these two objects, and nothing creates them again.
 *
 * Why it works:
 * XAudio2 2.9, a part of Windows since Windows 10, follows the default device if its mastering voice names none. The hook
 * puts it in the place of 2.7. [`Engine`] and [`VoiceTable`] make up for the methods that differ:
 * - `IXAudio2` has lost the three methods for devices.
 * - `GetVoiceDetails` writes one more value than the game has room for.
 * - `GetState` has one more argument.
 *
 * XAudio2 2.7 stays if a device is chosen in the launcher, if the output is not stereo, because only the mix to stereo is
 * known, or if anything fails. The log then says why.
 *
 * Known limits: the sound stays stereo if it moves to a surround device, until the next start. Without any output device at
 * the start, the game stays silent until it is started again.
 *
 * @return void
 */
void followSoundDevice() {
    static Engine** gameEngine = nullptr;
    static const WCHAR* chosenDevice = nullptr;
    static SafetyHookInline createHook;
    Utils::ModuleInfo module(GetModuleHandle(nullptr));
    Utils::SignatureHook hook {
        .tag = __func__,
        .signature = "51    8D 04 24    50    68 ?? ?? ?? ??    6A 01    6A 00    68 ?? ?? ?? ??    FF 15 ?? ?? ?? ??    85 C0    78 2F"
    };
    // `mov ecx, L"none"; mov eax, chosenDevice; mov dx, [eax]; cmp dx, [ecx]; jne; cmp dx, di`.
    std::string deviceSig = "B9 ?? ?? ?? ??    B8 ?? ?? ?? ??    66 8B 10    66 3B 11    75 1E    66 3B D7";
    uintptr_t create = Utils::patternScan(module.address, hook.signature);
    uintptr_t device = Utils::patternScan(module.address, deviceSig);
    if (create == 0 || device == 0) {
        LOG("Did not find the sound start");
        return;
    }
    gameEngine = *reinterpret_cast<Engine***>(create + 0x38);  // `mov [gameEngine], eax`.
    chosenDevice = *reinterpret_cast<const WCHAR**>(device + 0x06);
    auto createEngine = +[]() -> HRESULT {
        HRESULT result = createHook.ccall<HRESULT>();
        if (FAILED(result)) {
            return result;
        }
        const char* problem = *chosenDevice != L'\0' ? "a device is chosen in the launcher" : engine.start(*gameEngine);
        if (problem != nullptr) {
            spdlog::info("followSoundDevice : The sound stays on its device: {}", problem);
            return result;
        }
        (*gameEngine)->Release();
        *gameEngine = &engine;
        spdlog::info("followSoundDevice : The sound follows Windows' default device");
        return result;
    };
    Utils::injectInlineHook(true, module, hook, createHook, createEngine);
}

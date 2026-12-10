#ifdef __SWITCH__
#include "SwitchImpl.h"
#include <switch.h>
#include <SDL2/SDL.h>
#include "SwitchPerformanceProfiles.h"
#include "libultraship/bridge/consolevariablebridge.h"
#include <spdlog/spdlog.h>
#include "libultraship/bridge/audiobridge.h"
#include "ship/audio/Audio.h"
#include "ship/utils/StringHelper.h"

#include <imgui_internal.h>

#define DOCKED_MODE 1
#define HANDHELD_MODE 0

static AppletHookCookie applet_hook_cookie;
static bool isRunning = true;
static bool preInitialized = false;
static bool postInitialized = false;
static bool hasFocus = true;
static bool isShowingVirtualKeyboard = false;

static SwkbdConfig keyboard;
static char kbBuffer[256] = { 0 };

HidsysUniquePadId uniquePadIds[8];

void DetectAppletMode();

static void on_applet_hook(AppletHookType hook, void* param);

void Ship::Switch::Init(SwitchPhase phase) {
    switch (phase) {
        case PreInitPhase:
            if (preInitialized) {
                return;
            }
            preInitialized = true;
            DetectAppletMode();
            socketInitializeDefault();
#ifdef DEBUG
            nxlinkStdio();
#endif
            break;
        case PostInitPhase:
            if (postInitialized) {
                return;
            }
            postInitialized = true;
            appletInitializeGamePlayRecording();
            appletSetGamePlayRecordingState(true);
            hasFocus = appletGetFocusState() == AppletFocusState_InFocus;
            appletHook(&applet_hook_cookie, on_applet_hook, NULL);
            appletSetFocusHandlingMode(AppletFocusHandlingMode_NoSuspend);
            if (!hosversionBefore(8, 0, 0)) {
                clkrstInitialize();
            }
            hidsysInitialize();
            padConfigureInput(8, HidNpadStyleSet_NpadStandard);
            s32 total = 0; // unused
            hidsysGetUniquePadIds(uniquePadIds, 8, &total);
            ApplyOverclock();
            break;
    }
}

void Ship::Switch::Exit() {
    if (postInitialized) {
        postInitialized = false;
        appletUnhook(&applet_hook_cookie);
        hidsysExit();
        if (!hosversionBefore(8, 0, 0)) {
            clkrstExit();
        }
        appletSetGamePlayRecordingState(false);
    }
    if (preInitialized) {
        preInitialized = false;
        socketExit();
    }
}

void Ship::Switch::ImGuiSetupFont(ImFontAtlas* fonts) {
    plInitialize(PlServiceType_User);
    static PlFontData stdFontData, extFontData;

    PlFontData fonts_std;
    PlFontData fonts_ext;

    plGetSharedFontByType(&fonts_std, PlSharedFontType_Standard);
    plGetSharedFontByType(&fonts_ext, PlSharedFontType_NintendoExt);

    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;

    strcpy(config.Name, "Nintendo Standard");
    fonts->AddFontFromMemoryTTF(fonts_std.address, fonts_std.size, 24.0f, &config, fonts->GetGlyphRangesCyrillic());

    strcpy(config.Name, "Nintendo Ext");
    static const ImWchar ranges[] = {
        0xE000, 0xE06B, 0xE070, 0xE07E, 0xE080, 0xE099, 0xE0A0, 0xE0BA, 0xE0C0, 0xE0D6, 0xE0E0, 0xE0F5, 0xE100,
        0xE105, 0xE110, 0xE116, 0xE121, 0xE12C, 0xE130, 0xE13C, 0xE140, 0xE14D, 0xE150, 0xE153, 0,
    };

    fonts->AddFontFromMemoryTTF(fonts_ext.address, fonts_ext.size, 24.0f, &config, ranges);
    fonts->Build();

    plExit();
}

void Ship::Switch::CreateKeyboard() {
    Result rc = swkbdCreate(&keyboard, 0);
    if (R_FAILED(rc)) {
        SPDLOG_ERROR("Failed to create keyboard: {}", rc);
    } else {
        swkbdConfigMakePresetDefault(&keyboard);
    }
}

void Ship::Switch::ImGuiProcessEvent(bool wantsTextInput) {
    ImGuiInputTextState* state = ImGui::GetInputTextState(ImGui::GetActiveID());
    ImGuiIO& io = ImGui::GetIO();
    if (wantsTextInput) {
        if (!isShowingVirtualKeyboard) {
            state->ClearText();
            isShowingVirtualKeyboard = true;
            memset(kbBuffer, 0, sizeof(kbBuffer));
            swkbdShow(&keyboard, kbBuffer, sizeof(kbBuffer));
            io.SetAppAcceptingEvents(true);
            io.AddInputCharactersUTF8(kbBuffer);
        }
    } else if (isShowingVirtualKeyboard) {
        isShowingVirtualKeyboard = false;
    }
}

bool Ship::Switch::IsRunning() {
    return isRunning;
}

void Ship::Switch::GetDisplaySize(int* width, int* height) {
    switch (appletGetOperationMode()) {
        case DOCKED_MODE:
            *width = 1920;
            *height = 1080;
            break;
        case HANDHELD_MODE:
            *width = 1280;
            *height = 720;
            break;
    }
}

static int GetConfiguredPerfMode() {
    return CVarGetInteger(CVAR_SWITCH_PERF_MODE, -1);
}

static void SetCpuClock(unsigned hz) {
    if (hosversionBefore(8, 0, 0)) {
        pcvSetClockRate(PcvModule_CpuBus, hz);
        return;
    }

    ClkrstSession session = {};
    if (R_SUCCEEDED(clkrstOpenSession(&session, PcvModuleId_CpuBus, 3))) {
        clkrstSetClockRate(&session, hz);
        clkrstCloseSession(&session);
    }
}

void Ship::Switch::ApplyOverclock() {
    const int perfMode = GetConfiguredPerfMode();
    if (perfMode >= Ship::MAXIMUM && perfMode <= Ship::POWERSAVINGM3) {
        SetCpuClock(SWITCH_CPU_SPEEDS_VALUES[perfMode]);
    }
}

char* Ship::Switch::GetControllerUUID(int controller) {
    HidsysUniquePadSerialNumber serial;
    hidsysGetUniquePadSerialNumber(uniquePadIds[controller], &serial);
    char* cuid = serial.serial_number;
    return SDL_strdup(strlen(cuid) >= 14 && cuid[0] == 'X' && cuid[1] == 'C'
                          ? cuid
                          : StringHelper::Sprintf("CID%d0000000000", controller).c_str());
}

static void on_applet_hook(AppletHookType hook, void* param) {
    /* Exit request */
    switch (hook) {
        case AppletHookType_OnExitRequest:
            isRunning = false;
            break;

            /* Focus state*/
        case AppletHookType_OnFocusState: {
            const bool nowHasFocus = appletGetFocusState() == AppletFocusState_InFocus;
            if (nowHasFocus == hasFocus) {
                break;
            }
            hasFocus = nowHasFocus;

            if (hasFocus) {
                Ship::Switch::ApplyOverclock();
                if (auto audio = AudioGetAudioComponent()) {
                    audio->SetCurrentAudioBackend(Ship::AudioBackend::SDL);
                }
            } else {
                const int perfMode = GetConfiguredPerfMode();
                if (perfMode >= Ship::MAXIMUM && perfMode <= Ship::POWERSAVINGM3) {
                    SetCpuClock(SWITCH_CPU_SPEEDS_VALUES[Ship::STOCK]);
                }
            }
            break;
        }

        case AppletHookType_OnResume:
            Ship::Switch::ApplyOverclock();
            break;

            /* Performance mode */
        case AppletHookType_OnPerformanceMode:
            Ship::Switch::ApplyOverclock();
            break;
        default:
            break;
    }
}

void Ship::Switch::ShowErrorApplet(const char *format, ...) {
    ErrorSystemConfig errorConfig = {};

    // Error applet can display up to 2048 bytes
    char messageBuffer[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(messageBuffer, sizeof(messageBuffer), format, args);
    va_end(args);

    const Result rc = errorSystemCreate(&errorConfig, messageBuffer, nullptr);

    if (R_SUCCEEDED(rc)) {
        errorSystemSetResult(&errorConfig, MAKERESULT(400, 1)); // module id, error code
        errorSystemShow(&errorConfig);
    }
}

void DetectAppletMode() {
    AppletType at = appletGetAppletType();
    if (at == AppletType_Application || at == AppletType_SystemApplication)
        return;

    Ship::Switch::ShowErrorApplet("You've launched the Ship while in Applet mode.\n"
                                  "Please relaunch while in full-memory mode.\n"
                                  "Hold R when opening any game to enter HBMenu.");
    exit(1);
}

void Ship::Switch::ThrowMissingOTR(std::string otrPath) {
    Ship::Switch::ShowErrorApplet("You've launched the Ship without an OTR/O2R file.\n"
                                        "Please relaunch making sure %s exists.",
                                        otrPath.c_str());
    exit(2);
}
#endif

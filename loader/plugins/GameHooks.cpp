// The loader's own game hooks, each hooked once, feeding Events.cpp and the Modloader button and screen.
// ImGui::Render and GUIManager::Load are hooked even without the menu (they drive events); Camera::SetDefaults only
// if MAP_LOADED is subscribed, because the renderer calls it many times per frame.
#include "Loader.h"

#include "gui/GameUi.h"

using namespace gameui;

namespace {

HMODULE Self()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Self), &self);
    return self;
}

// The game's active list is already current: SetModAsActive runs per click.
void SyncEnabledMods()
{
    if (!modList.ok) {
        Plugins_SyncEnabled(nullptr); // options.xml, as the game last saved it
        return;
    }

    std::vector<std::string> active;
    if (ActiveModPaths(&active)) {
        Plugins_SyncEnabled(&active);
    } else {
        LogF("mod list: couldn't read the game's list of active mods this time");
    }
}

int GuiLoadPre(DK2ML_Regs*, void*)
{
    SyncEnabledMods();
    Menu_OnGuiLoadBegin();
    return DK2ML_CALL_ORIGINAL;
}

void GuiLoadPost(DK2ML_Regs*, void*)
{
    Menu_OnGuiLoadEnd();
    GuiKit_OnGuiLoaded(Menu_Ready()); // Load wiped the event consumers: register again
    Menu_OnGuiLoaded();

    void* client = nullptr;
    int64_t state = GameHooks_GameState(&client);
    Events_Dispatch(DK2ML_EVENT_GUI_LOADED, client, state, state);
}

// ImGui::Render, the frame tick, runs only once ImGui is initialized: 1.12 did it at startup, 1.13 only in dev mode.
// The loader does it itself (not dev mode, which switches on the game's dev features). Init clears the frame flag, so
// ImGui::Render starts with the next update's NewFrame, as the game's own late init (toggling dev mode) does.
// ImGui_Init looks up the game's "editor" font and falls back to its first one, so it needs CFontManager loaded with
// at least one font. Build 332BF417 (1.13, 2026-11-28) renders frames before that: called then, ImGui_Init crashed.
bool g_imguiInitDone = false; // tried (or not needed)
bool g_imguiInitWaited = false;

int ClientRenderPre(DK2ML_Regs*, void*)
{
    if (g_imguiInitDone) {
        return DK2ML_CALL_ORIGINAL;
    }
    if (*ev.imguiIsInit) {
        g_imguiInitDone = true;
        return DK2ML_CALL_ORIGINAL; // the game did it (1.12, or 1.13 in dev mode)
    }
    void* fonts = *ev.fontManager;
    if (!fonts || Field<int32_t>(fonts, ev.fontList + ev.fontCount) <= 0) {
        if (!g_imguiInitWaited) {
            g_imguiInitWaited = true;
            LogF("frame: waiting for the game's fonts before initializing ImGui");
        }
        return DK2ML_CALL_ORIGINAL; // next frame
    }
    g_imguiInitDone = true;
    ev.imguiInit();
    if (*ev.imguiIsInit) {
        LogF("frame: the game didn't initialize ImGui (1.13 does only in dev mode): initialized it, so the frame tick, "
             "the Modloader menu and plugins' ImGui windows work");
    } else {
        LogF("frame: the game didn't initialize ImGui and ImGui_Init didn't either: no frame tick (FRAME, tasks, the "
             "Modloader menu)");
    }
    return DK2ML_CALL_ORIGINAL;
}

bool g_ticked = false;

int FrameTickPre(DK2ML_Regs*, void*)
{
    if (!g_ticked) {
        g_ticked = true;
        LogF("frame: ticking");
    }
    Menu_OnFrame();

    void* client = nullptr;
    int64_t state = GameHooks_GameState(&client);
    Events_Frame(client, state);
    return DK2ML_CALL_ORIGINAL;
}

// MAP_LOADED: SetDefaults on GameClient's camera (every map load); the renderer's temporary cameras don't count.
int SetDefaultsPre(DK2ML_Regs* r, void*)
{
    r->scratch[0] = r->rcx; // the Camera
    return DK2ML_CALL_ORIGINAL;
}

void SetDefaultsPost(DK2ML_Regs* r, void*)
{
    void* client = nullptr;
    int64_t state = GameHooks_GameState(&client);
    if (client && r->scratch[0] == reinterpret_cast<uint64_t>(client) + ev.clientCamera) {
        Events_Dispatch(DK2ML_EVENT_MAP_LOADED, client, state, state);
    }
}

// CaptureGameInput: IsAnyMenuOpened returns true while anyone captures; IsGameMenuOpen asks without them.
thread_local bool t_askingGameOnly = false;

int IsAnyMenuOpenedPre(DK2ML_Regs* r, void*)
{
    if (t_askingGameOnly || !Gui_AnyCapture()) {
        return DK2ML_CALL_ORIGINAL;
    }
    r->rax = (r->rax & ~0xFFull) | 1; // bool true
    return DK2ML_SKIP_ORIGINAL;
}

// WINDOW_RESIZED: the window's client size (GetClientRect)
void OnWindowResizedPost(DK2ML_Regs*, void*)
{
    RECT rect = {};
    HWND window = static_cast<HWND>(GuiKit_GameWindow());
    if (!window || !GetClientRect(window, &rect)) {
        return;
    }

    void* client = nullptr;
    int64_t state = GameHooks_GameState(&client);
    Events_DispatchResize(client, state, rect.right - rect.left, rect.bottom - rect.top);
}

// Replay data (Replays.cpp). Watching right after a mission, StopRecording runs inside RequestReplayStart.
std::wstring g_userDir; // Plugins_SaveDir: the game's folder under %LOCALAPPDATA%

int StopRecordingPre(DK2ML_Regs*, void*)
{
    Replays_OnStopRecordingPre(g_userDir);
    return DK2ML_CALL_ORIGINAL;
}

void StopRecordingPost(DK2ML_Regs*, void*)
{
    Replays_OnStopRecordingPost(g_userDir);
}

int ReplayStartPre(DK2ML_Regs* r, void*)
{
    Replays_OnReplayStartPre(g_userDir, reinterpret_cast<const char*>(r->rdx)); // the path
    return DK2ML_CALL_ORIGINAL;
}

void ReplayStartPost(DK2ML_Regs*, void*)
{
    Replays_OnReplayStartPost();
}

// both or neither: saving without loading would only grow the files
bool InstallReplayHooks()
{
    if (!svc.stopRecording || !svc.requestReplayStart) {
        return false;
    }
    g_userDir = Plugins_SaveDir();
    if (g_userDir.empty()) {
        LogF("replay data: the game's user folder (%%LOCALAPPDATA%%\\KillHouseGames\\DoorKickers2) is unknown");
        return false;
    }

    if (!GameHooks_Install(svc.stopRecording, StopRecordingPre, StopRecordingPost, "Replay::StopRecording")) {
        return false;
    }
    bool start =
        GameHooks_Install(svc.requestReplayStart, ReplayStartPre, ReplayStartPost, "GameClient::RequestReplayStart");
    if (!start) {
        SafeHook_SetEnabled(svc.stopRecording, Self(), false);
    }
    return start;
}

bool g_captureHooked = false;

bool AnyPluginRunning()
{
    bool anyRunning = false;
    for (const ModEntry& e : Plugins_Mods()) {
        anyRunning |= e.status == ModStatus::Loaded;
    }
    return anyRunning;
}

// The game's version label (GameRenderer::RenderStats, "v%s" + "1.12"): the same call with our format
constexpr char kVersionLabel[] = "v%s \xC2\xB7 Modloader " DK2ML_VERSION; // middle dot (UTF-8)
uintptr_t g_versionLabelReturn = 0;

int PrintTextPre(DK2ML_Regs* r, void*)
{
    if (r->stack[0] == g_versionLabelReturn) {
        r->stack[5] = reinterpret_cast<uint64_t>(kVersionLabel); // arg 4, the format
    }
    return DK2ML_CALL_ORIGINAL;
}

// plugins made for another game version: shown, not enforced
void LogGameVersion()
{
    uint32_t version = GuiKit_GameVersion();
    LogF("game version: %u%s", version, version ? "" : " (unknown)");

    for (const ModEntry& e : Plugins_Mods()) {
        for (size_t k = 0; k < e.manifests.size() && k < e.dllNames.size(); ++k) {
            uint32_t madeFor = e.manifests[k].gameVersion;
            bool otherVersion = version && madeFor && madeFor != version;
            if (otherVersion) {
                LogF("%ls says it was made for game version %u (this is %u): if it misbehaves, look for an update",
                     e.dllNames[k].c_str(), madeFor, version);
            }
        }
    }
}

} // namespace

bool GameHooks_Install(void* target, DK2ML_PreFn pre, DK2ML_PostFn post, const char* what)
{
    bool created = SafeHook_Create(target, pre, post, nullptr, Self()) == DK2ML_OK;
    bool ok = created && SafeHook_SetEnabled(target, Self(), true) > 0;
    if (!ok) {
        LogF("cannot hook %s (%p)", what, target);
    }
    return ok;
}

int GameHooks_IsGameMenuOpen()
{
    bool haveGameGui = svc.isAnyMenuOpened && svc.gameGui && *svc.gameGui;
    if (!haveGameGui) {
        return 0;
    }

    t_askingGameOnly = true;
    bool open = reinterpret_cast<bool (*)(void*)>(svc.isAnyMenuOpened)(*svc.gameGui);
    t_askingGameOnly = false;
    return open ? 1 : 0;
}

int GameHooks_IsReplaying()
{
    void* client = ev.gameClient ? *ev.gameClient : nullptr;
    if (!client || svc.clientFlags < 0 || !svc.flagReplaying) {
        return 0;
    }
    return (Field<uint32_t>(client, svc.clientFlags) & static_cast<uint32_t>(svc.flagReplaying)) != 0 ? 1 : 0;
}

int64_t GameHooks_GameState(void** gameClient)
{
    void* client = ev.gameClient ? *ev.gameClient : nullptr;
    if (gameClient) {
        *gameClient = client;
    }

    if (!client || ev.clientState < 0) {
        return -1;
    }
    return Field<int>(client, ev.clientState);
}

void GameHooks_Init()
{
    gameui::ResolveEvents();
    if (!gameui::ResolveModList()) {
        LogF("mod list: the game's list of active mods isn't available in this build: Mods menu changes are read from "
             "options.xml instead");
    }
    GuiKit_Init();

    bool frame = ev.frame && GameHooks_Install(ev.imguiRender, FrameTickPre, nullptr, "the frame tick, ImGui::Render");
    if (!frame) {
        Events_SetTasksAvailable(false); // AddTask's tasks run from the frame tick
    }
    if (frame && !(ev.imguiInitAvailable &&
                   GameHooks_Install(ev.clientRender, ClientRenderPre, nullptr, "GameClient::Render (ImGui init)"))) {
        LogF("frame: can't make sure ImGui is initialized in this build (names above): if the game doesn't do it "
             "itself, the frame tick never runs");
    }
    bool guiLoad = ev.guiLoaded && GameHooks_Install(ev.guiLoad, GuiLoadPre, GuiLoadPost, "GUIManager::Load");
    Menu_Init(frame && guiLoad);

    bool mapLoadedWanted = ev.mapLoaded && Events_Wanted(DK2ML_EVENT_MAP_LOADED);
    bool mapLoaded = mapLoadedWanted &&
                     GameHooks_Install(ev.cameraSetDefaults, SetDefaultsPre, SetDefaultsPost, "Camera::SetDefaults");
    bool resizedWanted = svc.onWindowResized && Events_Wanted(DK2ML_EVENT_WINDOW_RESIZED);
    bool resized = resizedWanted && GameHooks_Install(svc.onWindowResized, nullptr, OnWindowResizedPost,
                                                      "GameRenderer::OnWindowResized");

    g_versionLabelReturn = svc.printTextVarg ? FindVersionLabelCall() : 0;
    if (g_versionLabelReturn) {
        GameHooks_Install(svc.printTextVarg, PrintTextPre, nullptr, "Render2D::PrintText_varg");
    }

    // CaptureGameInput is a runtime call, so hook whenever plugins run
    bool canCapture = svc.isAnyMenuOpened && svc.gameGui;
    if (AnyPluginRunning() && canCapture) {
        g_captureHooked =
            GameHooks_Install(svc.isAnyMenuOpened, IsAnyMenuOpenedPre, nullptr, "GameGUI::IsAnyMenuOpened");
    }

    // a subscribed event this build can't provide never arrives: log it
    struct {
        DK2ML_EventType type;
        bool available;
        const char* name;
    } events[] = {{DK2ML_EVENT_FRAME, frame, "FRAME"},
                  {DK2ML_EVENT_GUI_LOADED, guiLoad, "GUI_LOADED"},
                  {DK2ML_EVENT_STATE_CHANGED, frame && ev.state, "STATE_CHANGED"},
                  {DK2ML_EVENT_MAP_LOADED, mapLoaded, "MAP_LOADED"},
                  {DK2ML_EVENT_GUI_EVENT, guiLoad && GuiKit_GuiEventsAvailable(), "GUI_EVENT"},
                  {DK2ML_EVENT_WINDOW_RESIZED, resized, "WINDOW_RESIZED"}};

    for (const auto& e : events) {
        if (Events_Wanted(e.type) && !e.available) {
            LogF("events: %s isn't available in this game build (missing names above): its subscribers won't get it",
                 e.name);
        }
    }
    Events_LogSubscribers();

    if (Replays_Wanted()) {
        Replays_Log();
        if (!InstallReplayHooks()) {
            LogF("replay data: not available in this game build (see above): plugins' data isn't saved into replays");
        }
    }

    LogGameVersion();
}

// Which plugin called the API (Callers_Resolve), for Plugins.cpp's DK2ML_API entries.
//
// _ReturnAddress() alone isn't enough: a plugin callback ending in an API call compiles to a tail jump, so the address
// is in the loader code that called the callback. t_callbackOwner covers that and calls through a plugin's helper DLL.
// Only modules loaded as plugins are ever returned, never the loader or the game.
#include "Loader.h"

#include <algorithm>

namespace {

SRWLOCK g_lock = SRWLOCK_INIT; // plugin threads ask while later plugins load
std::vector<HMODULE> g_plugins;

HMODULE ModuleAt(void* address)
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &module);
    return module;
}

} // namespace

void Callers_AddPlugin(HMODULE module)
{
    AcquireSRWLockExclusive(&g_lock);
    if (module && std::find(g_plugins.begin(), g_plugins.end(), module) == g_plugins.end()) {
        g_plugins.push_back(module);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

bool Callers_IsPlugin(HMODULE module)
{
    if (!module) {
        return false;
    }
    AcquireSRWLockShared(&g_lock);
    bool plugin = std::find(g_plugins.begin(), g_plugins.end(), module) != g_plugins.end();
    ReleaseSRWLockShared(&g_lock);
    return plugin;
}

HMODULE Callers_Resolve(void* returnAddress)
{
    HMODULE direct = ModuleAt(returnAddress);
    if (Callers_IsPlugin(direct)) {
        return direct;
    }
    HMODULE running = t_callbackOwner;
    return Callers_IsPlugin(running) ? running : nullptr;
}

#include "optiscaler.h"

#include <windows.h>
#include <psapi.h>

#include <vector>

namespace opwsu {

namespace {

template <typename T>
bool Load(HMODULE m, const char* name, T* out) {
    *out = reinterpret_cast<T>(GetProcAddress(m, name));
    return *out != nullptr;
}

}  // namespace

std::optional<OptiScalerApi> FindOptiScaler(void* selfModule) {
    std::vector<HMODULE> mods(1024);
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                               &needed))
        return std::nullopt;
    mods.resize(std::min<size_t>(mods.size(), needed / sizeof(HMODULE)));
    for (HMODULE m : mods) {
        if (m == selfModule) continue;
        OptiScalerApi api;
        api.module = m;
        if (!Load(m, "NVSDK_NGX_D3D11_Init_Ext", &api.initExt) ||
            !Load(m, "NVSDK_NGX_D3D11_GetCapabilityParameters", &api.getCapabilityParameters) ||
            !Load(m, "NVSDK_NGX_D3D11_AllocateParameters", &api.allocateParameters) ||
            !Load(m, "NVSDK_NGX_D3D11_DestroyParameters", &api.destroyParameters) ||
            !Load(m, "NVSDK_NGX_D3D11_CreateFeature", &api.createFeature) ||
            !Load(m, "NVSDK_NGX_D3D11_ReleaseFeature", &api.releaseFeature) ||
            !Load(m, "NVSDK_NGX_D3D11_EvaluateFeature", &api.evaluateFeature))
            continue;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        api.path = path;
        return api;
    }
    return std::nullopt;
}

}  // namespace opwsu

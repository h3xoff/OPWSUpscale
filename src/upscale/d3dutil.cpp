#include "d3dutil.h"

#include <windows.h>

#include "engine.h"
#include "memory.h"

namespace opwsu {

namespace {
ID3D11Texture2D* QueryTexture(void* unknown) {
    ID3D11Texture2D* t = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(unknown)->QueryInterface(__uuidof(ID3D11Texture2D),
                                                                   reinterpret_cast<void**>(&t))))
            t = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t = nullptr;
    }
    return t;
}
}  // namespace

ID3D11Texture2D* TextureOf(const void* engineTex) {
    void* res = nullptr;
    if (!engineTex ||
        !opws::SafeCopy(&res, static_cast<const uint8_t*>(engineTex) + layout::kTexResource, sizeof(res)) || !res)
        return nullptr;
    return QueryTexture(res);
}

}  // namespace opwsu

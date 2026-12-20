#pragma once
// Access to the engine's D3D11 textures from its texture objects (shared by the validation and the upscaler pass).
#include <d3d11.h>

namespace opwsu {

// The ID3D11Texture2D of an engine texture object (+0x10), referenced: the caller releases it. nullptr when the
// object or its resource is missing or is not a 2D texture (QueryInterface is SEH-guarded: the pointer comes from
// engine memory).
ID3D11Texture2D* TextureOf(const void* engineTex);

}  // namespace opwsu

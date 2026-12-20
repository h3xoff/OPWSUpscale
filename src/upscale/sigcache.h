#pragma once
// Every signature the mod uses, resolved once at startup: DllMain runs under the loader lock, so each scan of .text
// delays the game. The hooks look their addresses up here instead of scanning again.
#include <cstddef>

#include "pe_image.h"
#include "signatures.h"

namespace opwsu::sigcache {

struct Summary {
    size_t resolved = 0, total = 0;
};
// Resolves every signature except the ones only the offline tests use; logs each one that does not resolve.
Summary ResolveAll(const opws::ImageInfo& img);
// The result for `name`, from the cache (resolved now if ResolveAll did not). An unknown name gives no address.
opws::SigResult Get(const opws::ImageInfo& img, const char* name);

}  // namespace opwsu::sigcache

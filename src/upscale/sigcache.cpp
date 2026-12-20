#include "sigcache.h"

#include <cstring>
#include <vector>

#include "log.h"

namespace opwsu::sigcache {

namespace {

// Checked by tests/tests.cpp --exe only (the view B layout); nothing at runtime reads them.
constexpr const char* kTestOnly[] = {"view.b_invvp", "view.b_camera"};

std::vector<opws::SigResult> g_results;  // parallel to opws::AllSignatures()
std::vector<bool> g_done;

bool TestOnly(const char* name) {
    for (const char* t : kTestOnly)
        if (std::strcmp(t, name) == 0) return true;
    return false;
}

const opws::SigResult& At(const opws::ImageInfo& img, size_t i) {
    const auto& defs = opws::AllSignatures();
    if (g_results.size() != defs.size()) {
        g_results.assign(defs.size(), {});
        g_done.assign(defs.size(), false);
    }
    if (!g_done[i]) {
        g_results[i] = opws::Resolve(img, defs[i]);
        g_done[i] = true;
    }
    return g_results[i];
}

}  // namespace

Summary ResolveAll(const opws::ImageInfo& img) {
    Summary s;
    const auto& defs = opws::AllSignatures();
    for (size_t i = 0; i < defs.size(); ++i) {
        if (TestOnly(defs[i].name)) continue;
        ++s.total;
        const auto& r = At(img, i);
        if (r.ok())
            ++s.resolved;
        else
            OPWS_LOG("signature %s: %s", defs[i].name, r.matches ? "ambiguous" : "not found");
    }
    return s;
}

opws::SigResult Get(const opws::ImageInfo& img, const char* name) {
    const auto& defs = opws::AllSignatures();
    for (size_t i = 0; i < defs.size(); ++i)
        if (std::strcmp(defs[i].name, name) == 0) return At(img, i);
    return {};
}

}  // namespace opwsu::sigcache

#include "inplace.h"

#include <cstring>

namespace opwsu::inplace {

ObjState ReadObj(const uint8_t* obj) {
    ObjState s;
    std::memcpy(&s.resource, obj + kObjResource, sizeof(s.resource));
    std::memcpy(&s.w, obj + kObjW, sizeof(s.w));
    std::memcpy(&s.h, obj + kObjH, sizeof(s.h));
    return s;
}

void BuildPostInput(uint8_t* dst, const uint8_t* src, void* resource, void* srv) {
    std::memcpy(dst, src, kObjSize);
    void* const none = nullptr;
    std::memcpy(dst + kObjResource, &resource, sizeof(resource));
    std::memcpy(dst + kObjSrv, &srv, sizeof(srv));
    std::memcpy(dst + kObjUav, &none, sizeof(none));
    std::memcpy(dst + kObjRtv, &none, sizeof(none));
}

bool Tracker::SeedNeeded(int idxBefore, const ObjState& cur, uint32_t outW, uint32_t outH) const {
    return stale_ >= 0 && stale_ == idxBefore && cur == staleObj_ && cur.resource && cur.w == outW && cur.h == outH;
}

Post Tracker::OnPost(int idx, const ObjState& obj, uint32_t outW, uint32_t outH) {
    const bool fits = idx >= 0 && obj.resource && obj.w == outW && obj.h == outH;
    Post r = Post::Keep;
    if (armed_ >= 0)
        r = idx == armed_ && fits ? Post::SubstituteArmed : Post::Mismatch;
    else if (stale_ >= 0 && idx == stale_ && fits && obj == staleObj_)
        r = Post::SubstituteStale;
    if (r == Post::SubstituteArmed || r == Post::SubstituteStale) {
        stale_ = idx;
        staleObj_ = obj;
    } else {
        stale_ = -1;
    }
    armed_ = -1;
    return r;
}

Copy NodeCopy(bool inPlace, bool ran, bool ok, bool upscaling, bool gated) {
    if (ran && ok) return inPlace ? Copy::None : Copy::OutputToHistory;
    // evaluation failed: history[idx] has no image of this frame unless the TAA drew it at native scale
    if (ran) return upscaling || gated ? Copy::OutputToHistory : Copy::None;
    // fault before this node: a gated TAA draw ran, so history[idx] holds the TAA image of this frame
    if (upscaling) return Copy::OutputToHistory;  // the post chain was recorded at full resolution: last upscaled image
    return inPlace ? Copy::HistoryToOutput : Copy::None;
}

}  // namespace opwsu::inplace

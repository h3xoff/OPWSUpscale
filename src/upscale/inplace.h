#pragma once
// 0.10.0 "upscaler output without the extra copy" ([Upscaler] InPlaceOutput): pure logic, unit-tested.
//
// In AA mode 2 the scene recorder passes the TAA's output object, history[idx], to the post chain (call at 0x1AFD13,
// r9). The chain reads only the object's SRV (+0x18, copied into the command list by value at record time) and its
// size (+0x30/+0x34). Instead of copying the upscaler output over history[idx] every frame, the post chain gets a copy
// of the object whose SRV is the upscaler output's. Only on frames whose upscaler node was recorded with the TAA draw
// gated (the TAA image is not used): anything else keeps the 0.9.0 copy.
//
// Two things the copy used to provide are kept:
//  - a scene that calls the post chain without the TAA (taa.half_gate) re-reads the last object: it is substituted
//    again while nothing changed (same index, same texture, same size);
//  - the next TAA pass that really draws reads history[idxBefore] as its history: when the last scene read the
//    upscaler output in its place, a "seed" copy (output -> history[idxBefore]) is put in front of the TAA's nodes.
#include <cstddef>
#include <cstdint>

namespace opwsu::inplace {

// Engine texture object (layout::kTexObjectStride bytes).
constexpr size_t kObjSize = 0x60;
constexpr size_t kObjResource = 0x10, kObjSrv = 0x18, kObjUav = 0x20, kObjW = 0x30, kObjH = 0x34, kObjRtv = 0x50;

// What the post chain uses of a history object, plus the texture identity (a re-creation changes it).
struct ObjState {
    const void* resource = nullptr;
    uint32_t w = 0, h = 0;
    bool operator==(const ObjState&) const = default;
};
ObjState ReadObj(const uint8_t* obj);  // obj: kObjSize readable bytes

// `dst` = `src` with the texture and SRV replaced; the UAV and RTV are cleared (the chain never uses them, and a
// stale view of the engine's texture must not be reachable through the copy).
void BuildPostInput(uint8_t* dst, const uint8_t* src, void* resource, void* srv);

enum class Post {
    Keep,             // the engine's object
    SubstituteArmed,  // this scene's upscaler node writes the output: the chain reads it (the node skips its copy)
    SubstituteStale,  // no TAA this scene: the chain re-reads the last substituted object, i.e. the output
    Mismatch,         // armed, but the chain got another object: the node copies as before
};

// Recording thread (one per process); every scene: SceneStart, [TAA: Arm or SeedNeeded], OnPost.
class Tracker {
public:
    // Scene start: an arm never consumed by a post chain is dropped.
    void SceneStart() { armed_ = -1; }
    // TAA hook: this scene's upscaler node writes the output and the TAA draw is gated; idx = this frame's history
    // index.
    void Arm(int idx) { armed_ = idx; }
    // TAA hook of a scene that is not armed, before the TAA draw runs: the TAA reads history[idxBefore] (`cur` = that
    // object now). True when the last post chain read the output in that object's place, the object is still the
    // same texture and has the output's size (outW x outH): the output must be copied into it first.
    bool SeedNeeded(int idxBefore, const ObjState& cur, uint32_t outW, uint32_t outH) const;
    // At the post-chain call. idx: which history object the chain gets (0/1; -1 = neither), obj: that object now,
    // outW/outH: the output's size. Decides, then remembers what the chain reads; always disarms.
    Post OnPost(int idx, const ObjState& obj, uint32_t outW, uint32_t outH);
    // The output was released or recreated: nothing read from it before is valid anymore.
    void Invalidate() { armed_ = stale_ = -1; }

    int armed() const { return armed_; }
    int stale() const { return stale_; }

private:
    int armed_ = -1;
    int stale_ = -1;    // history index whose object the last post chain read as the output (-1 = none)
    ObjState staleObj_;  // that object when it was substituted
};

enum class Copy { None, OutputToHistory, HistoryToOutput };
// The copy the upscaler node makes on the RHI Thread. ran: no fault before the node, so it evaluated (ok = succeeded);
// otherwise the gated TAA draw saw the fault and ran. inPlace: the post chain reads the output. Every 0.9.0 copy is
// kept (after a failure history[idx] holds the output, so a TAA draw the fault lets through reads valid history);
// in place, a success needs none and a fault seen before a native-scale node shows the TAA image by copying it into
// the output.
Copy NodeCopy(bool inPlace, bool ran, bool ok, bool upscaling, bool gated);

}  // namespace opwsu::inplace

#include "cmdbuf.h"

namespace opwsu {

namespace {
uint8_t* Align8(uint8_t* p) {
    return reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(p) + 7) & ~static_cast<uintptr_t>(7));
}
}  // namespace

NodeHeader* AppendNode(CmdBuf* cb, size_t size, GrowFn grow, NodeFn fn) {
    if (!cb || !grow || !fn || size < sizeof(NodeHeader) || !cb->tailLink) return nullptr;
    uint8_t* p = Align8(cb->cursor);
    if (!cb->cursor || p + size > cb->end) {
        grow(&cb->chunks, size + 8);
        p = Align8(cb->cursor);
        if (!cb->cursor || p + size > cb->end) return nullptr;
    }
    cb->cursor = p + size;
    auto* node = reinterpret_cast<NodeHeader*>(p);
    node->fn = fn;
    node->next = nullptr;
    *cb->tailLink = node;
    cb->tailLink = &node->next;
    return node;
}

NodeHeader* InsertNode(CmdBuf* cb, void** link, size_t size, GrowFn grow, NodeFn fn) {
    if (!link || !cb) return nullptr;
    void** const tail = cb->tailLink;
    NodeHeader* const node = AppendNode(cb, size, grow, fn);
    if (!node || link == tail) return node;  // appended right where it belongs
    // unlink from the tail, relink at `link`
    *tail = nullptr;
    cb->tailLink = tail;
    node->next = *link;
    *link = node;
    return node;
}

}  // namespace opwsu

#pragma once
// The engine's render command buffer, as its recorder wrappers use it (e.g. FUN_14044F510, FUN_140455460):
//   p = align8(cursor); if p + size > end: grow(&chunks, size + 8), realign; cursor = p + size;
//   *tailLink = p; tailLink = &node->next; node = {fn, next = 0, payload...}
// The RHI Thread later walks head -> next and calls node->fn(node) (RCX = node) on the immediate context; it reads
// next before calling fn. Node memory lives until the list has executed (chunks are freed on reacquire), so a payload
// must be plain data and must not be referenced after its node has run. Pure (no Win32): unit-tested with a fake
// allocator.
#include <cstddef>
#include <cstdint>

namespace opwsu {

struct CmdBuf {
    void* head;       // +0x00 first node
    void** tailLink;  // +0x08 &last_node->next (initially &head)
    void* chunks;     // +0x10 chunk allocator: {head chunk, cursor, end}
    uint8_t* cursor;  // +0x18
    uint8_t* end;     // +0x20
};
static_assert(offsetof(CmdBuf, tailLink) == 0x08 && offsetof(CmdBuf, chunks) == 0x10 &&
              offsetof(CmdBuf, cursor) == 0x18 && offsetof(CmdBuf, end) == 0x20);

using NodeFn = void (*)(void* node);
struct NodeHeader {
    NodeFn fn;
    void* next;
};
static_assert(sizeof(NodeHeader) == 0x10);

// The engine's growth function (FUN_140425380): allocates a chunk of at least minBytes and points cursor/end at it.
using GrowFn = void (*)(void* chunkAllocator, size_t minBytes);

// Appends a node of `size` bytes (header included, payload at +0x10) exactly like the engine's wrappers, but
// links it only if memory was obtained. Returns the node (header filled in) or nullptr.
NodeHeader* AppendNode(CmdBuf* cb, size_t size, GrowFn grow, NodeFn fn);

// Like AppendNode, but links the node at `link` (the `next` field of an earlier node, or &cb->head): it runs before
// the nodes recorded after that point. `link` must belong to this list. Returns the node or nullptr (list unchanged).
NodeHeader* InsertNode(CmdBuf* cb, void** link, size_t size, GrowFn grow, NodeFn fn);

}  // namespace opwsu

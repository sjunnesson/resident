#ifndef RESIDENT_LUA_HEAP_H
#define RESIDENT_LUA_HEAP_H

// The Lua state's heap: the allocator Lua calls, a count of what it holds,
// and a limit on that count while an app runs.
//
// Objects of up to 512 bytes come from a SlabArena (ResidentSlabAlloc.h),
// the rest from the system allocator. Lua states the old size of every block
// it frees or resizes, so a system block is told from an arena slot, and the
// bytes held are counted, without asking the heap.
//
// The limit. An app that keeps a little more with every tick would end up
// with all the memory there is, and the network, which needs some for each
// message, stops before the app does. Refusing the block that goes past a
// limit is the plain way to stop it, and has two faults:
//
// - Lua collects and asks again only for its own objects. The buffers of the
//   string and table libraries (string.rep, table.concat, a long
//   string.format) take the first refusal for the last word, so an app that
//   keeps little and throws much away would now and then be told it is out
//   of memory.
// - The refusal lands wherever the app happens to be, which may be inside a
//   driver's C++. Lua leaves that with a longjmp, and a String or a lock the
//   driver holds is never let go of.
//
// So the block that goes past the limit is granted, and the owner is told
// (the notice). The sandbox then stops the app at its next Lua instruction,
// where a collection can run and an error can be raised (Sandbox::
// memoryHook). What a C function takes before that instruction is bounded by
// `slack`: a block further past the limit than that is refused after all.
//
// A shrink is never refused, whatever the limit and the system say: Lua
// takes it to be infallible.
//
// Pure C++, no platform headers: the device, the sim and the native tests
// run the same code (test/unit/test/test_app_memory).

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "ResidentSlabAlloc.h"

namespace Resident {

class LuaHeap {
public:
  // The system allocator. A realloc that fails leaves the block as it was.
  struct Backing {
    void* (*alloc)(size_t bytes) = nullptr;
    void* (*realloc)(void* p, size_t bytes) = nullptr;
    void (*free)(void* p) = nullptr;
  };

  // Called from inside an allocation: of the whole Lua API it may use only
  // lua_sethook, which is made to be called at any moment.
  using Notice = void (*)(void* ctx);

  void begin(Backing backing) { _backing = backing; }

  // Not begun, the arena serves nothing and every block is the system's.
  SlabArena& arena() { return _arena; }
  const SlabArena& arena() const { return _arena; }

  // Bytes Lua has asked for and not given back, garbage included. The
  // library's buffers are in it, which lua_gc's own count leaves out.
  size_t held() const { return _held; }

  void onPastLimit(Notice notice, void* ctx) {
    _notice = notice;
    _noticeCtx = ctx;
  }

  void setLimit(size_t limit, size_t slack) {
    _limit = limit;
    _slack = slack;
    _told = false;
  }
  void clearLimit() { setLimit(kNoLimit, 0); }
  bool pastLimit() const { return _held > _limit; }

  // The notice has been dealt with: the next block past the limit gives
  // another. Until then none does.
  void settle() { _told = false; }

  // The lua_Alloc, with the heap as its `ud`.
  static void* luaAlloc(void* ud, void* ptr, size_t osize, size_t nsize) {
    LuaHeap& h = *static_cast<LuaHeap*>(ud);
    if (!ptr) osize = 0;   // for a new block Lua says its type here
    // Lua asks for at most 2 GB at a time: the sum doesn't wrap.
    if (nsize > osize && h._held + (nsize - osize) > h._limit &&
        !h.admit(nsize - osize)) {
      return nullptr;
    }
    void* p = h.place(ptr, osize, nsize);
    if (p || nsize == 0) h._held += nsize - osize;   // wraps right, for less
    return p;
  }

private:
  static constexpr size_t kNoLimit = SIZE_MAX;

  // `more` bytes do not fit under the limit.
  bool admit(size_t more) {
    const size_t past = _held + more - _limit;
    if (past > _slack) return false;
    if (!_told && _notice) {
      _told = true;
      _notice(_noticeCtx);
    }
    return true;
  }

  void* place(void* ptr, size_t osize, size_t nsize) {
    const size_t kSmall = SlabArena::kMaxSmall;
    if (nsize == 0) {
      if (!ptr) return nullptr;
      if (_arena.owns(ptr)) _arena.free(ptr);
      else _backing.free(ptr);
      return nullptr;
    }
    if (!ptr) {
      if (nsize <= kSmall && _arena.ready()) {
        if (void* p = _arena.alloc(nsize)) return p;
      }
      return _backing.alloc(nsize);
    }
    if (_arena.owns(ptr)) {
      const size_t have = _arena.sizeOf(ptr);
      if (nsize <= have && SlabArena::slotSize(nsize) == have) return ptr;
      void* q = nsize <= kSmall ? _arena.alloc(nsize) : nullptr;
      if (!q) q = _backing.alloc(nsize);
      if (!q) return nsize <= have ? ptr : nullptr;   // the slot is big enough
      memcpy(q, ptr, osize < nsize ? osize : nsize);
      _arena.free(ptr);
      return q;
    }
    if (nsize <= kSmall && _arena.ready()) {
      if (void* q = _arena.alloc(nsize)) {
        memcpy(q, ptr, osize < nsize ? osize : nsize);
        _backing.free(ptr);
        return q;
      }
    }
    void* q = _backing.realloc(ptr, nsize);
    return q || nsize > osize ? q : ptr;              // the block is big enough
  }

  SlabArena _arena;
  Backing _backing;
  size_t _held = 0;
  size_t _limit = kNoLimit;
  size_t _slack = 0;
  bool _told = false;
  Notice _notice = nullptr;
  void* _noticeCtx = nullptr;
};

}  // namespace Resident

#endif  // RESIDENT_LUA_HEAP_H

// What happens when memory runs out: LuaHeap (ResidentLuaHeap.h), which
// counts what the Lua state holds; the limit SandboxConfig::appMemoryBytes
// sets on an app; and, with or without a limit, a system that has no more to
// give. An app may fail for it. The device may not: Lua ends an error raised
// outside a protected call with abort(), which would end this suite too.
#include <unity.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ResidentSandbox.cpp"

using Resident::LuaHeap;
using Resident::SlabArena;

namespace {

// ── LuaHeap over malloc ──────────────────────────────────────────────────

bool g_refuse = false;   // the system has no more
void* sysAlloc(size_t n) { return g_refuse ? nullptr : malloc(n); }
void* sysRealloc(void* p, size_t n) { return g_refuse ? nullptr : realloc(p, n); }

struct Heap : LuaHeap {
  explicit Heap(bool arena = true) {
    Backing b;
    b.alloc = sysAlloc;
    b.realloc = sysRealloc;
    b.free = free;
    begin(b);
    if (arena) {
      SlabArena::Backend r;
      r.alloc = sysAlloc;
      r.free = free;
      this->arena().begin(r, 8);
    }
    onPastLimit([](void* self) { static_cast<Heap*>(self)->told++; }, this);
  }
  ~Heap() { arena().reset(); }
  void* ask(void* p, size_t osize, size_t nsize) { return luaAlloc(this, p, osize, nsize); }
  int told = 0;
};

uint32_t g_rng = 0x1234567u;
uint32_t rnd() {
  g_rng ^= g_rng << 13;
  g_rng ^= g_rng >> 17;
  g_rng ^= g_rng << 5;
  return g_rng;
}

// ── A sandbox ────────────────────────────────────────────────────────────

Resident::Sandbox* sandbox = nullptr;
std::vector<std::string>* telemetry = nullptr;

constexpr size_t KB = 1024;

void build(size_t appMemoryBytes, uint32_t deadlineMs = 0) {
  Resident::SandboxConfig cfg;
  cfg.deviceType = "native-test";
  cfg.persistApps = false;
  cfg.executionDeadlineMs = deadlineMs;
  cfg.appMemoryBytes = appMemoryBytes;
  sandbox = new Resident::Sandbox(cfg);
  sandbox->setTelemetryCallback([](const char* json) {
    telemetry->push_back(json ? json : "");
  });
  sandbox->setup();
}

void loadApp(const std::string& code) {
  JsonDocument doc;
  doc["channel"] = "system";
  doc["type"] = "app";
  doc["code"] = code;
  sandbox->injectMessage("test", "app", doc);
}

void sendEvent() {
  JsonDocument doc;
  doc["channel"] = "app";
  doc["type"] = "reading";
  doc["data"]["value"] = 21.5;
  doc["data"]["room"] = "the kitchen, by the window that faces north";
  doc["data"]["last"].add(1);
  doc["data"]["last"].add("two, which is a longer string than the rest");
  sandbox->injectMessage("test", "reading", doc);
}

// One loop pass that is due a tick.
void pump(unsigned long ms = 200) {
  testMillis() += ms;
  sandbox->loop();
}

int count(const char* name, const char* text = "") {
  int n = 0;
  for (auto& t : *telemetry) {
    if (t.find(std::string("\"name\":\"") + name + "\"") != std::string::npos &&
        t.find(text) != std::string::npos) {
      n++;
    }
  }
  return n;
}

int globalInt(const char* name) { return sandbox->luaGlobalIntForTest(name); }

// The system's last bytes: in front of the sandbox's heap, an allocator that
// grants `left` more requests for memory and refuses every one after them.
class LastBytes {
public:
  explicit LastBytes(long left) : _left(left) {
    _alloc = lua_getallocf(sandbox->luaStateForTest(), &_ud);
    lua_setallocf(sandbox->luaStateForTest(), grant, this);
  }
  ~LastBytes() { lua_setallocf(sandbox->luaStateForTest(), _alloc, _ud); }
  bool ranOut() const { return _refused; }

private:
  static void* grant(void* ud, void* ptr, size_t osize, size_t nsize) {
    LastBytes& self = *static_cast<LastBytes*>(ud);
    if (nsize > (ptr ? osize : 0)) {
      if (self._left == 0) {
        self._refused = true;
        return nullptr;
      }
      self._left--;
    }
    return self._alloc(self._ud, ptr, osize, nsize);
  }
  lua_Alloc _alloc = nullptr;
  void* _ud = nullptr;
  long _left;
  bool _refused = false;
};

}  // namespace

void setUp(void) {
  testMillis() = 0;
  g_refuse = false;
  g_rng = 0x1234567u;
  telemetry = new std::vector<std::string>();
}

void tearDown(void) {
  delete sandbox;
  sandbox = nullptr;
  delete telemetry;
  telemetry = nullptr;
}

// ── LuaHeap ──────────────────────────────────────────────────────────────

// A long random walk against a shadow: a block holds what was written to it
// through every resize, across the line between arena and system both ways,
// and the count is the sum of what was asked for.
void test_the_count_is_what_was_asked_for(void) {
  Heap heap;
  struct Block { uint8_t* p; size_t n; uint8_t seed; };
  std::vector<Block> live;
  size_t held = 0;
  auto size = [] { return 1 + rnd() % (rnd() % 4 ? 600 : 9000); };
  auto fill = [](Block& b) { for (size_t i = 0; i < b.n; i++) b.p[i] = (uint8_t)(b.seed + i * 7); };
  auto holds = [](const Block& b, size_t n) {
    for (size_t i = 0; i < n; i++) if (b.p[i] != (uint8_t)(b.seed + i * 7)) return false;
    return true;
  };
  for (int step = 0; step < 60000; step++) {
    const uint32_t what = rnd() % 10;
    if (live.empty() || (what < 4 && live.size() < 400)) {
      Block b{nullptr, size(), (uint8_t)rnd()};
      // For a new block Lua says its type where the old size would be.
      b.p = (uint8_t*)heap.ask(nullptr, rnd() % 9, b.n);
      TEST_ASSERT_NOT_NULL(b.p);
      fill(b);
      held += b.n;
      live.push_back(b);
    } else {
      Block& b = live[rnd() % live.size()];
      TEST_ASSERT_TRUE(holds(b, b.n));
      const size_t n = what < 8 ? size() : 0;
      uint8_t* q = (uint8_t*)heap.ask(b.p, b.n, n);
      held += n - b.n;
      if (n == 0) {
        TEST_ASSERT_NULL(q);
        b = live.back();
        live.pop_back();
      } else {
        b.p = q;
        TEST_ASSERT_TRUE(holds(b, n < b.n ? n : b.n));
        b.n = n;
        fill(b);
      }
    }
    TEST_ASSERT_EQUAL_UINT(held, heap.held());
  }
  for (Block& b : live) heap.ask(b.p, b.n, 0);
  TEST_ASSERT_EQUAL_UINT(0, heap.held());
}

void test_a_closed_state_has_given_everything_back(void) {
  Heap heap;
  lua_State* L = lua_newstate(LuaHeap::luaAlloc, &heap);
  luaL_openlibs(L);
  TEST_ASSERT_EQUAL_INT(LUA_OK, luaL_dostring(L,
      "t = {} for i = 1, 2000 do t[i] = ('x'):rep(i) .. i end s = table.concat(t)"));
  TEST_ASSERT_GREATER_THAN_UINT(2000 * KB, heap.held());
  lua_close(L);
  TEST_ASSERT_EQUAL_UINT(0, heap.held());
}

void test_past_the_limit_is_granted_and_told_once(void) {
  for (bool arena : {true, false}) {
    Heap heap(arena);
    heap.setLimit(1000, 5000);
    void* a = heap.ask(nullptr, 0, 400);
    void* b = heap.ask(nullptr, 0, 600);      // to the byte
    TEST_ASSERT_EQUAL_INT(0, heap.told);
    TEST_ASSERT_FALSE(heap.pastLimit());
    void* c = heap.ask(nullptr, 0, 1);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQUAL_INT(1, heap.told);
    TEST_ASSERT_TRUE(heap.pastLimit());
    b = heap.ask(b, 600, 3000);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_EQUAL_INT(1, heap.told);      // still the same notice
    b = heap.ask(b, 3000, 100);
    heap.settle();
    TEST_ASSERT_FALSE(heap.pastLimit());
    b = heap.ask(b, 100, 900);
    TEST_ASSERT_EQUAL_INT(2, heap.told);
    heap.clearLimit();
    heap.ask(a, 400, 0);
    heap.ask(b, 900, 0);
    heap.ask(c, 1, 0);
    TEST_ASSERT_EQUAL_UINT(0, heap.held());
  }
}

void test_past_the_slack_is_refused(void) {
  Heap heap;
  heap.setLimit(1000, 500);
  void* a = heap.ask(nullptr, 0, 900);
  TEST_ASSERT_NULL(heap.ask(nullptr, 0, 601));
  TEST_ASSERT_NULL(heap.ask(a, 900, 1501));
  TEST_ASSERT_EQUAL_UINT(900, heap.held());
  TEST_ASSERT_EQUAL_INT(0, heap.told);        // nothing was taken
  a = heap.ask(a, 900, 1500);
  TEST_ASSERT_NOT_NULL(a);
  // Past the limit already: what is left is the slack's rest, no more.
  TEST_ASSERT_NULL(heap.ask(nullptr, 0, 1));
  heap.ask(a, 1500, 0);
}

void test_a_shrink_is_never_refused(void) {
  Heap heap;
  void* big = heap.ask(nullptr, 0, 3000);
  void* small = heap.ask(nullptr, 0, 500);
  heap.setLimit(1, 0);
  g_refuse = true;
  big = heap.ask(big, 3000, 1000);
  TEST_ASSERT_NOT_NULL(big);
  big = heap.ask(big, 1000, 40);              // into the arena, or as it is
  TEST_ASSERT_NOT_NULL(big);
  small = heap.ask(small, 500, 10);
  TEST_ASSERT_NOT_NULL(small);
  TEST_ASSERT_EQUAL_UINT(50, heap.held());
  TEST_ASSERT_NULL(heap.ask(nullptr, 0, 5000));
  TEST_ASSERT_EQUAL_UINT(50, heap.held());
  heap.ask(big, 40, 0);
  heap.ask(small, 10, 0);
  TEST_ASSERT_EQUAL_UINT(0, heap.held());
}

// ── The app's limit ──────────────────────────────────────────────────────

void test_the_ceiling_is_fixed_at_setup(void) {
  build(0);
  TEST_ASSERT_EQUAL_UINT(0, sandbox->appMemoryCeiling());
  delete sandbox;

  build(256 * KB);
  const size_t ceiling = sandbox->appMemoryCeiling();
  TEST_ASSERT_GREATER_THAN_UINT(256 * KB, ceiling);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT(sandbox->appMemoryCharged(), ceiling - 256 * KB);
  loadApp("t = ('x'):rep(100000) function on_tick() end");
  TEST_ASSERT_EQUAL_UINT(ceiling, sandbox->appMemoryCeiling());
  TEST_ASSERT_GREATER_THAN_UINT(ceiling - 256 * KB + 100000, sandbox->appMemoryCharged());
}

// The bug this is for: a list that grows with every tick.
void test_an_app_that_keeps_more_and_more_is_stopped(void) {
  build(256 * KB);
  const size_t ceiling = sandbox->appMemoryCeiling();
  loadApp(
      "p = {}\n"
      "function on_tick(ctx, dt)\n"
      "  for i = 1, 100 do p[#p + 1] = { x = i, y = ctx.time_ms } end\n"
      "end\n");
  int ticks = 0;
  while (!sandbox->isAppSuspended() && ticks < 1000) {
    pump();
    ticks++;
    // A tick's own hundred points, and what one collection leaves to do.
    TEST_ASSERT_LESS_THAN_UINT(ceiling + 32 * KB, sandbox->appMemoryCharged());
  }
  TEST_ASSERT_TRUE(sandbox->isAppSuspended());
  TEST_ASSERT_GREATER_THAN_INT(5, ticks);
  TEST_ASSERT_EQUAL_INT(3, count("runtime_error", "app:3: not enough memory (limit 256 KB)"));
  TEST_ASSERT_EQUAL_INT(1, count("app_throttled", "3 hard aborts in 30 s (3 out of memory); app suspended"));

  // The next app has all of it again.
  loadApp("n = 0 t = ('x'):rep(100000) function on_tick() n = n + 1 end");
  pump();
  pump();
  TEST_ASSERT_EQUAL_INT(2, globalInt("n"));
  TEST_ASSERT_EQUAL_INT(3, count("runtime_error"));
}

// An app that holds over half its share and throws much away: the heap gets
// to the limit before the collector has begun, and what is in the way is
// garbage. The buffers of string.rep and table.concat are the hard part:
// Lua does not collect when one is refused.
void test_garbage_does_not_stop_an_app(void) {
  build(512 * KB);
  loadApp(
      "n, keep = 0, ('k'):rep(300 * 1024)\n"
      "function on_tick(ctx, dt)\n"
      "  local rows = {}\n"
      "  for i = 1, 40 do rows[i] = ('r'):rep(1500) .. i end\n"
      "  local page = table.concat(rows)\n"
      "  if #page > 60000 then n = n + 1 end\n"
      "end\n");
  for (int i = 0; i < 300; i++) pump();
  TEST_ASSERT_EQUAL_INT(300, globalInt("n"));
  TEST_ASSERT_EQUAL_INT(0, count("runtime_error"));
}

void test_an_app_cannot_catch_its_way_past_it(void) {
  build(256 * KB);
  loadApp(
      "p, caught, handled = {}, 0, 0\n"
      "local function fill() while true do p[#p + 1] = { #p } end end\n"
      "function on_tick(ctx, dt)\n"
      "  for i = 1, 5 do\n"
      "    if not pcall(fill) then caught = caught + 1 end\n"
      "    xpcall(fill, function() handled = handled + 1 end)\n"
      "  end\n"
      "end\n");
  pump();
  TEST_ASSERT_EQUAL_INT(0, globalInt("caught"));
  TEST_ASSERT_EQUAL_INT(0, globalInt("handled"));
  TEST_ASSERT_EQUAL_INT(1, count("runtime_error", "not enough memory (limit 256 KB)"));
  pump();
  pump();
  TEST_ASSERT_TRUE(sandbox->isAppSuspended());
}

// A hook belongs to one thread. With a deadline and with none: they share
// the tracking of which thread runs.
void test_a_coroutine_is_stopped_too(void) {
  for (uint32_t deadlineMs : {0u, 5000u}) {
    build(256 * KB, deadlineMs);
    loadApp(
        "p, after = {}, 0\n"
        "local function fill() while true do p[#p + 1] = { #p } end end\n"
        "function on_tick(ctx, dt)\n"
        "  local co = coroutine.create(function() coroutine.wrap(fill)() end)\n"
        "  coroutine.resume(co)\n"
        "  after = after + 1\n"
        "end\n");
    pump();
    TEST_ASSERT_EQUAL_INT(0, globalInt("after"));
    TEST_ASSERT_EQUAL_INT(1, count("runtime_error", "not enough memory (limit 256 KB)"));
    delete sandbox;
    sandbox = nullptr;
    telemetry->clear();
  }
}

// The hook that collected for one dispatch may be left on a coroutine. The
// next dispatch it runs in is not cut short by it.
void test_a_hook_left_on_a_coroutine_does_no_harm(void) {
  build(256 * KB);
  loadApp(
      "n = 0\n"
      "local keep = ('k'):rep(150 * 1024)\n"
      "local co = coroutine.wrap(function()\n"
      "  while true do\n"
      "    local s = ('g'):rep(40 * 1024)\n"
      "    coroutine.yield()\n"
      "    for i = 1, 100 do n = n + 1 end\n"
      "  end\n"
      "end)\n"
      "function on_tick(ctx, dt) co() end\n");
  for (int i = 0; i < 101; i++) pump();
  TEST_ASSERT_EQUAL_INT(10000, globalInt("n"));
  TEST_ASSERT_EQUAL_INT(0, count("runtime_error"));
}

// One block far past the limit is refused where it is asked for, as Lua
// does it when the system has none. That an app may catch, and carry on.
void test_a_huge_block_is_refused_and_can_be_caught(void) {
  build(256 * KB);
  loadApp(
      "n, caught = 0, 0\n"
      "function on_tick(ctx, dt)\n"
      "  if not pcall(string.rep, 'x', 50 * 1024 * 1024) then caught = caught + 1 end\n"
      "  n = n + 1\n"
      "end\n");
  for (int i = 0; i < 5; i++) pump();
  TEST_ASSERT_EQUAL_INT(5, globalInt("caught"));
  TEST_ASSERT_EQUAL_INT(5, globalInt("n"));
  TEST_ASSERT_EQUAL_INT(0, count("runtime_error"));
  TEST_ASSERT_FALSE(sandbox->isAppSuspended());
}

void test_init_and_events_are_under_it_too(void) {
  build(256 * KB);
  loadApp("function init() p = {} while true do p[#p + 1] = { #p } end end function on_tick() end");
  TEST_ASSERT_EQUAL_INT(1, count("runtime_error", "not enough memory (limit 256 KB)"));
  telemetry->clear();
  loadApp("p = {} function on_event(ctx, e) while true do p[#p + 1] = { e.data.value } end end");
  sendEvent();
  pump();
  TEST_ASSERT_EQUAL_INT(1, count("runtime_error", "not enough memory (limit 256 KB)"));
}

// ── The system has no more ───────────────────────────────────────────────

// Lua's own error is an abort like the limit's, the third suspends the app,
// and with the memory back the next one loads. No limit is set.
void test_without_a_limit_running_out_counts_against_the_app(void) {
  for (const char* tick : {"p[#p + 1] = { x = n, y = n }",             // LUA_ERRMEM
                           "p[#p + 1] = ('x'):rep(3000) .. n"}) {      // a buffer's own error
    build(0);
    loadApp(std::string("p, n = {}, 0\nfunction on_tick() n = n + 1 ") + tick + " end");
    {
      LastBytes last(500);
      for (int i = 0; i < 2000 && !sandbox->isAppSuspended(); i++) pump(50);
      TEST_ASSERT_TRUE(last.ranOut());
    }
    TEST_ASSERT_TRUE(sandbox->isAppSuspended());
    TEST_ASSERT_EQUAL_INT(1, count("app_throttled", "3 out of memory"));
    loadApp("n = 0 function on_tick() n = n + 1 end");
    pump();
    TEST_ASSERT_EQUAL_INT(1, globalInt("n"));
    delete sandbox;
    sandbox = nullptr;
    telemetry->clear();
  }
}

// Every allocation of a tick and of an event's delivery, refused in turn: the
// ones that build the callback's arguments as well as the callback's own.
void test_any_allocation_of_a_tick_or_an_event_may_fail(void) {
  build(0);
  loadApp(
      "ticks, events = 0, 0\n"
      "function on_tick(ctx, dt) local t = { ctx.time_ms, 'tick' .. ticks } ticks = ticks + 1 end\n"
      "function on_event(ctx, e) local t = { e.data.room .. events } events = events + 1 end\n");
  sendEvent();
  pump();
  TEST_ASSERT_EQUAL_INT(1, globalInt("ticks"));
  TEST_ASSERT_EQUAL_INT(1, globalInt("events"));
  int failed = 0;
  long n = 0;
  for (bool ranOut = true; ranOut; n++) {
    TEST_ASSERT_LESS_THAN_INT32(300, n);
    sendEvent();
    testMillis() += 60000;       // far enough apart not to add up
    LastBytes last(n);
    pump();
    ranOut = last.ranOut();
    failed += ranOut;
  }
  TEST_ASSERT_GREATER_THAN_INT(20, failed);
  TEST_ASSERT_FALSE(sandbox->isAppSuspended());
  const int ticks = globalInt("ticks"), events = globalInt("events");
  sendEvent();
  pump();
  TEST_ASSERT_EQUAL_INT(ticks + 1, globalInt("ticks"));
  TEST_ASSERT_EQUAL_INT(events + 1, globalInt("events"));
}

// And of a load: the app does not start, says why, and the next load is
// unharmed.
void test_any_allocation_of_a_load_may_fail(void) {
  build(0);
  const char* app =
      "n = 0\n"
      "local t = { 1, 2, 3, name = 'an app' }\n"
      "function init(ctx) started = true end\n"
      "function on_tick(ctx, dt) n = n + #t end\n"
      "function on_event(ctx, e) end\n";
  int failed = 0;
  long n = 0;
  for (bool ranOut = true; ranOut; n++) {
    TEST_ASSERT_LESS_THAN_INT32(1000, n);
    telemetry->clear();
    {
      LastBytes last(n);
      loadApp(app);
      ranOut = last.ranOut();
    }
    if (!ranOut) break;
    failed++;
    TEST_ASSERT_GREATER_THAN_INT(0, count("compile_error", "not enough memory") +
                                        count("runtime_error", "not enough memory"));
    pump();
  }
  TEST_ASSERT_GREATER_THAN_INT(100, failed);
  loadApp(app);
  telemetry->clear();
  const int before = globalInt("n");
  pump();
  TEST_ASSERT_EQUAL_INT(before + 3, globalInt("n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("started"));
  TEST_ASSERT_EQUAL_INT(0, count("runtime_error"));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_the_count_is_what_was_asked_for);
  RUN_TEST(test_a_closed_state_has_given_everything_back);
  RUN_TEST(test_past_the_limit_is_granted_and_told_once);
  RUN_TEST(test_past_the_slack_is_refused);
  RUN_TEST(test_a_shrink_is_never_refused);
  RUN_TEST(test_the_ceiling_is_fixed_at_setup);
  RUN_TEST(test_an_app_that_keeps_more_and_more_is_stopped);
  RUN_TEST(test_garbage_does_not_stop_an_app);
  RUN_TEST(test_an_app_cannot_catch_its_way_past_it);
  RUN_TEST(test_a_coroutine_is_stopped_too);
  RUN_TEST(test_a_hook_left_on_a_coroutine_does_no_harm);
  RUN_TEST(test_a_huge_block_is_refused_and_can_be_caught);
  RUN_TEST(test_init_and_events_are_under_it_too);
  RUN_TEST(test_without_a_limit_running_out_counts_against_the_app);
  RUN_TEST(test_any_allocation_of_a_tick_or_an_event_may_fail);
  RUN_TEST(test_any_allocation_of_a_load_may_fail);
  return UNITY_END();
}

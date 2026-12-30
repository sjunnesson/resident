// Lua `store` module: app-scoped persistent KV slot. Survives
// loadApp (same namespace) and reboot; a different storeNs clears it, or,
// where the PersistentStore keeps a set per app, loads that app's own;
// write-through to the PersistentStore is debounced plus flushed on app
// unload; 2KB budget with no partial writes.
#include <unity.h>
#include <map>
#include <string>
#include <vector>

#include "ResidentSandbox.cpp"

namespace {

class FakeStore : public Resident::PersistentStore {
public:
  // app-source slot (unused by most tests here)
  bool save(const char* source, size_t len) override {
    appValue = String(std::string(source, len));
    return true;
  }
  String load() override { return appValue; }
  void clear() override { appValue = String(); }

  // store slot
  int saveStoreCalls = 0;
  String storeBlob;
  bool saveStore(const char* json, size_t len) override {
    saveStoreCalls++;
    storeBlob = String(std::string(json, len));
    return true;
  }
  String loadStore() override { return storeBlob; }
  void clearStore() override { storeBlob = String(); }

  // a set per app: off unless a test turns it on before build()
  bool perApp = false;
  bool full = false;               // no room for another write
  int saveSetCalls = 0;
  std::map<std::string, std::string> sets;
  bool storesPerApp() override { return perApp; }
  bool saveStoreFor(const char* ns, const char* json, size_t len) override {
    saveSetCalls++;
    if (full) return false;
    sets[ns] = std::string(json, len);
    return true;
  }
  String loadStoreFor(const char* ns) override {
    auto at = sets.find(ns);
    return at == sets.end() ? String() : String(at->second);
  }

  String appValue;
};

FakeStore* store = nullptr;
Resident::Sandbox* sandbox = nullptr;

constexpr const char* IDLE_APP =
    "function init(ctx) end\n"
    "function on_tick(ctx, dt) end\n";

// init() reads the slot into globals so tests can observe what a freshly
// loaded app sees.
constexpr const char* READER_APP =
    "function init(ctx)\n"
    "  got = store.get('count')\n"
    "  got_is_nil = (got == nil)\n"
    "end\n"
    "function on_tick(ctx, dt) end\n";

void build() {
  Resident::SandboxConfig cfg;
  cfg.deviceType = "native-test";
  cfg.persistApps = true;
  cfg.persistentStore = store;
  sandbox = new Resident::Sandbox(cfg);
  sandbox->setup();
}

void loadAppNs(const char* code, const char* ns) {
  JsonDocument doc;
  doc["channel"] = "system";
  doc["type"] = "app";
  doc["code"] = code;
  if (ns) doc["storeNs"] = ns;
  sandbox->injectMessage("test", "app", doc);
}

void pump(int n = 1) {
  for (int i = 0; i < n; i++) { testMillis() += 200; sandbox->loop(); }
}
}  // namespace

void setUp(void) {
  testMillis() = 0;
  store = new FakeStore();
  sandbox = nullptr;
}

void tearDown(void) {
  delete sandbox; sandbox = nullptr;
  delete store; store = nullptr;
}

void test_store_scalar_round_trips(void) {
  build();
  loadAppNs(IDLE_APP, "t1");
  TEST_ASSERT_TRUE(sandbox->loadChunk(
      "ok = store.set('s', 'he said \"hi\"') and store.set('i', 7)\n"
      "     and store.set('f', 1.5) and store.set('bt', true)\n"
      "     and store.set('bf', false)\n"
      "round = store.get('s') == 'he said \"hi\"' and store.get('i') == 7\n"
      "        and math.type(store.get('i')) == 'integer'\n"
      "        and store.get('f') == 1.5 and store.get('bt') == true\n"
      "        and store.get('bf') == false\n"
      "        and store.get('missing') == nil\n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("ok"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("round"));
  // Non-scalars are rejected; nil deletes.
  TEST_ASSERT_TRUE(sandbox->loadChunk(
      "rejected = (store.set('t', {}) == false)\n"
      "store.set('i', nil)\n"
      "deleted = (store.get('i') == nil)\n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("rejected"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("deleted"));
}

void test_store_survives_loadapp_same_ns(void) {
  build();
  loadAppNs(IDLE_APP, "critter");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 7)"));
  loadAppNs(READER_APP, "critter");            // same identity → survives
  TEST_ASSERT_EQUAL_INT(7, sandbox->luaGlobalIntForTest("got"));
}

void test_store_cleared_on_different_ns(void) {
  build();
  loadAppNs(IDLE_APP, "critter");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 7)"));
  loadAppNs(READER_APP, "otherapp");           // new identity → fresh slot
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
}

void test_store_missing_ns_is_shared_default(void) {
  build();
  loadAppNs(IDLE_APP, nullptr);                // default ns "app"
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 3)"));
  loadAppNs(READER_APP, nullptr);              // same default → survives
  TEST_ASSERT_EQUAL_INT(3, sandbox->luaGlobalIntForTest("got"));
  loadAppNs(READER_APP, "named");              // leaving the default clears
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
}

void test_store_survives_reboot(void) {
  build();
  loadAppNs(IDLE_APP, "critter");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 42)"));
  pump(12);                                    // > 2s quiet → flushed to NVS
  TEST_ASSERT_NOT_NULL(strstr(store->storeBlob.c_str(), "\"ns\":\"critter\""));
  TEST_ASSERT_NOT_NULL(strstr(store->storeBlob.c_str(), "\"count\":42"));

  delete sandbox;                              // reboot: same NVS, new sandbox
  sandbox = nullptr;
  build();
  loadAppNs(READER_APP, "critter");            // same identity after reboot
  TEST_ASSERT_EQUAL_INT(42, sandbox->luaGlobalIntForTest("got"));

  delete sandbox;                              // reboot again, new identity
  sandbox = nullptr;
  build();
  loadAppNs(READER_APP, "stranger");
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
}

void test_store_debounced_write_through(void) {
  build();
  loadAppNs(IDLE_APP, "t2");
  int base = store->saveStoreCalls;            // ns switch flushed once
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('a', 1)"));
  pump(5);                                     // 1s of quiet: not yet
  TEST_ASSERT_EQUAL_INT(base, store->saveStoreCalls);
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('a', 2)"));  // resets quiet
  pump(5);                                     // 1s after last mutation
  TEST_ASSERT_EQUAL_INT(base, store->saveStoreCalls);
  pump(7);                                     // past 2s of quiet → one write
  TEST_ASSERT_EQUAL_INT(base + 1, store->saveStoreCalls);
  pump(10);                                    // no mutations → no more writes
  TEST_ASSERT_EQUAL_INT(base + 1, store->saveStoreCalls);
  TEST_ASSERT_NOT_NULL(strstr(store->storeBlob.c_str(), "\"a\":2"));
}

void test_store_flushed_on_app_unload(void) {
  build();
  loadAppNs(IDLE_APP, "t3");
  int base = store->saveStoreCalls;
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('a', 1)"));
  TEST_ASSERT_EQUAL_INT(base, store->saveStoreCalls);   // debounce pending
  loadAppNs(IDLE_APP, "t3");                   // unload boundary → flush now
  TEST_ASSERT_EQUAL_INT(base + 1, store->saveStoreCalls);
  TEST_ASSERT_NOT_NULL(strstr(store->storeBlob.c_str(), "\"a\":1"));
}

void test_store_budget_rejected_no_partial_write(void) {
  build();
  loadAppNs(IDLE_APP, "t4");
  // A single over-budget value: rejected outright, key absent.
  TEST_ASSERT_TRUE(sandbox->loadChunk(
      "big_rejected = (store.set('big', string.rep('x', 3000)) == false)\n"
      "big_absent = (store.get('big') == nil)\n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("big_rejected"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("big_absent"));
  // Fill near the limit, then push over: the write is rejected whole and
  // the existing value is untouched (no partial state).
  TEST_ASSERT_TRUE(sandbox->loadChunk(
      "ok1 = store.set('base', string.rep('y', 1900))\n"
      "over = (store.set('more', string.rep('z', 500)) == false)\n"
      "intact = (#store.get('base') == 1900) and (store.get('more') == nil)\n"
      "overwrite_over = (store.set('base', string.rep('w', 2500)) == false)\n"
      "still_y = store.get('base'):sub(1, 1) == 'y'\n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("ok1"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("over"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("intact"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("overwrite_over"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("still_y"));
}

void test_store_keys_and_clear(void) {
  build();
  loadAppNs(IDLE_APP, "t5");
  TEST_ASSERT_TRUE(sandbox->loadChunk(
      "store.set('one', 1); store.set('two', 2)\n"
      "ks = store.keys()\n"
      "n = #ks\n"
      "seen = {}\n"
      "for _, k in ipairs(ks) do seen[k] = true end\n"
      "both = (seen.one and seen.two) == true\n"
      "store.clear()\n"
      "empty = (#store.keys() == 0) and (store.get('one') == nil)\n"));
  TEST_ASSERT_EQUAL_INT(2, sandbox->luaGlobalIntForTest("n"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("both"));
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("empty"));
  pump(12);                                    // clear persists after quiet
  TEST_ASSERT_NOT_NULL(strstr(store->storeBlob.c_str(), "\"kv\":{}"));
}

// ── A set per app ─────────────────────────────────────────────────────────

void reboot() {
  delete sandbox;
  sandbox = nullptr;
  build();
}

void test_each_app_comes_back_to_its_own_set(void) {
  store->perApp = true;
  build();
  loadAppNs(IDLE_APP, "pond");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 7)"));
  loadAppNs(READER_APP, "timer");              // another app: nothing of the pond's
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
  TEST_ASSERT_EQUAL_STRING("timer", sandbox->storeNamespace().c_str());
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 3)"));
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_EQUAL_INT(7, sandbox->luaGlobalIntForTest("got"));
  loadAppNs(READER_APP, "timer");
  TEST_ASSERT_EQUAL_INT(3, sandbox->luaGlobalIntForTest("got"));
  TEST_ASSERT_EQUAL_STRING("{\"ns\":\"pond\",\"kv\":{\"count\":7}}",
                           store->sets["pond"].c_str());
}

// Flash wears, and a device may switch apps many times a day: a switch
// writes only what an app changed. (The saved app's name is the exception.)
void test_a_switch_writes_only_what_changed(void) {
  store->perApp = true;
  build();
  loadAppNs(IDLE_APP, "a");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('x', 1)"));
  loadAppNs(IDLE_APP, "b");
  TEST_ASSERT_EQUAL_INT(1, store->saveSetCalls);
  loadAppNs(IDLE_APP, "a");
  loadAppNs(IDLE_APP, "b");
  pump(20);
  TEST_ASSERT_EQUAL_INT(1, store->saveSetCalls);
  TEST_ASSERT_EQUAL_INT(1, (int)store->sets.size());   // b kept nothing
}

void test_a_cleared_set_stays_cleared(void) {
  store->perApp = true;
  build();
  loadAppNs(IDLE_APP, "a");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 1)"));
  loadAppNs(IDLE_APP, "b");
  loadAppNs(IDLE_APP, "a");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.clear()"));
  loadAppNs(IDLE_APP, "b");
  loadAppNs(READER_APP, "a");
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
}

// The saved app starts again at a reboot with its own values, whatever was
// loaded after it: here an app that never compiled, so was never saved.
void test_the_saved_app_reboots_to_its_own_set(void) {
  store->perApp = true;
  build();
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 42)"));
  loadAppNs("this is not lua(", "broken");
  TEST_ASSERT_FALSE(sandbox->isAppRunning());
  TEST_ASSERT_EQUAL_STRING("broken", sandbox->storeNamespace().c_str());

  reboot();
  pump(200);                                   // past the boot countdown
  TEST_ASSERT_TRUE(sandbox->isAppRunning());
  TEST_ASSERT_EQUAL_STRING("pond", sandbox->storeNamespace().c_str());
  TEST_ASSERT_EQUAL_INT(42, sandbox->luaGlobalIntForTest("got"));
}

// The host's own loads: with a name as over the wire, without one as ever.
void test_loadapp_takes_a_name(void) {
  store->perApp = true;
  build();
  sandbox->loadApp(IDLE_APP, "own");
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 9)"));
  sandbox->loadApp(READER_APP);                // no name: the set that is loaded
  TEST_ASSERT_EQUAL_INT(9, sandbox->luaGlobalIntForTest("got"));
  sandbox->loadApp(READER_APP, "other");
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
  sandbox->loadApp(READER_APP, "own");
  TEST_ASSERT_EQUAL_INT(9, sandbox->luaGlobalIntForTest("got"));
}

// A device whose firmware had the one slot until now keeps what is in it.
void test_the_single_slot_moves_to_a_set_once(void) {
  const char* before = "{\"ns\":\"pond\",\"kv\":{\"count\":5}}";
  store->perApp = true;
  store->storeBlob = String(before);
  build();
  TEST_ASSERT_EQUAL_STRING(before, store->sets["pond"].c_str());
  TEST_ASSERT_EQUAL_STRING("{\"ns\":\"pond\"}", store->storeBlob.c_str());
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_EQUAL_INT(5, sandbox->luaGlobalIntForTest("got"));

  // Not again, over what the app has saved since.
  TEST_ASSERT_TRUE(sandbox->loadChunk("store.set('count', 6)"));
  pump(20);
  store->storeBlob = String(before);
  reboot();
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_EQUAL_INT(6, sandbox->luaGlobalIntForTest("got"));
  TEST_ASSERT_EQUAL_STRING("{\"ns\":\"pond\"}", store->storeBlob.c_str());
}

void test_a_slot_that_cannot_move_is_kept(void) {
  const char* before = "{\"ns\":\"pond\",\"kv\":{\"count\":5}}";
  store->perApp = true;
  store->full = true;
  store->storeBlob = String(before);
  build();
  TEST_ASSERT_EQUAL_STRING(before, store->storeBlob.c_str());
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_EQUAL_INT(5, sandbox->luaGlobalIntForTest("got"));
}

// A store may key its sets by less than the name. What it hands back for a
// name that isn't in the blob is someone else's.
void test_another_apps_set_under_the_same_key_is_not_taken(void) {
  store->perApp = true;
  store->sets["pond"] = "{\"ns\":\"dnop\",\"kv\":{\"count\":5}}";
  build();
  loadAppNs(READER_APP, "pond");
  TEST_ASSERT_TRUE(sandbox->luaGlobalBoolForTest("got_is_nil"));
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_store_scalar_round_trips);
  RUN_TEST(test_store_survives_loadapp_same_ns);
  RUN_TEST(test_store_cleared_on_different_ns);
  RUN_TEST(test_store_missing_ns_is_shared_default);
  RUN_TEST(test_store_survives_reboot);
  RUN_TEST(test_store_debounced_write_through);
  RUN_TEST(test_store_flushed_on_app_unload);
  RUN_TEST(test_store_keys_and_clear);
  RUN_TEST(test_store_budget_rejected_no_partial_write);
  RUN_TEST(test_each_app_comes_back_to_its_own_set);
  RUN_TEST(test_a_switch_writes_only_what_changed);
  RUN_TEST(test_a_cleared_set_stays_cleared);
  RUN_TEST(test_the_saved_app_reboots_to_its_own_set);
  RUN_TEST(test_loadapp_takes_a_name);
  RUN_TEST(test_the_single_slot_moves_to_a_set_once);
  RUN_TEST(test_a_slot_that_cannot_move_is_kept);
  RUN_TEST(test_another_apps_set_under_the_same_key_is_not_taken);
  return UNITY_END();
}

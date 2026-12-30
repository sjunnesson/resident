// src/ResidentPersistentStore.h
#ifndef RESIDENT_PERSISTENT_STORE_H
#define RESIDENT_PERSISTENT_STORE_H

#include <Arduino.h>   // String
#include <cstddef>
#include <cstdint>

namespace Resident {

// A place to persist the last successfully-loaded app source across reboots.
// Device builds use NVS (ResidentNvsStore.h); native tests inject a fake.
class PersistentStore {
public:
  // Open/prepare the backing store. Return false if unavailable (then the
  // Sandbox treats persistence as disabled). Default: nothing to do.
  virtual bool begin() { return true; }

  // Persist `len` bytes of `source`. Return false if it could not be stored
  // (e.g. too large for the medium) — the Sandbox emits `persist_too_big`.
  virtual bool save(const char* source, size_t len) = 0;

  // Return the stored source, or an empty String if nothing is stored.
  virtual String load() = 0;

  // Remove any stored source.
  virtual void clear() = 0;

  // ── Second slot: the app-scoped Lua `store` KV blob ───────────────────
  // A single JSON blob {"ns":"...","kv":{...}}, independent of the app
  // source slot above. Defaults are inert so existing PersistentStore
  // implementations keep compiling; without overrides the Lua store is
  // RAM-only (works, but doesn't survive reboot).
  virtual bool saveStore(const char* json, size_t len) {
    (void)json; (void)len;
    return false;
  }
  virtual String loadStore() { return String(); }
  virtual void clearStore() {}

  // ── The same, for every app ───────────────────────────────────────────
  // The slot above has room for one app's values, so an app that takes
  // another's place clears them. A store with more room (a file system) can
  // keep a set for each app: return true from storesPerApp(), and an app
  // that comes back finds what it left. `ns` is the app's `storeNs`, at most
  // 32 characters, but any characters: hash it before it names a file. The
  // blob is the one above, {"ns":"...","kv":{...}}, and loadStoreFor returns
  // it whole, or an empty String. How many sets are kept, and which one goes
  // when there are too many, is the store's to decide. saveStore/loadStore
  // then hold only the name that goes with the saved app, {"ns":"..."}; a
  // set found there from before is moved once. Asked once, in setup().
  virtual bool storesPerApp() { return false; }
  virtual bool saveStoreFor(const char* ns, const char* json, size_t len) {
    (void)ns; (void)json; (void)len;
    return false;
  }
  virtual String loadStoreFor(const char* ns) {
    (void)ns;
    return String();
  }

  // ── Third slot: the framework slot (0.8) ──────────────────────────────
  // A single JSON blob {"name":"...","version":N,"code":"..."} holding an
  // over-the-wire framework update, loaded at boot in preference to the
  // firmware built-in. Independent of both slots above. Inert defaults:
  // without overrides, framework updates apply for the session but do not
  // survive reboot.
  virtual bool saveFramework(const char* json, size_t len) {
    (void)json; (void)len;
    return false;
  }
  virtual String loadFramework() { return String(); }
  virtual void clearFramework() {}

  // ── Fourth slot: the app quarantine ───────────────────────────────────
  // The source hash of an app that crashed the device too many times in a
  // row, and how many times it took (see ResidentAppHealth.h). Independent
  // of the slots above: the quarantined app's source stays in the app slot
  // so a person can choose to run it again. Inert defaults: without
  // overrides a quarantine holds for the boot it tripped in only.
  virtual bool saveQuarantine(uint32_t hash, uint32_t crashes) {
    (void)hash; (void)crashes;
    return false;
  }
  virtual bool loadQuarantine(uint32_t& hash, uint32_t& crashes) {
    (void)hash; (void)crashes;
    return false;
  }
  virtual void clearQuarantine() {}

  virtual ~PersistentStore() = default;
};

} // namespace Resident

#endif // RESIDENT_PERSISTENT_STORE_H

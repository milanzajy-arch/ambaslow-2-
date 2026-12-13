// LeviLauncher "Kecepatan" (game speed) native module.
//
// Slows down everything the game itself perceives as time: tick rate, water and
// texture animation, UI animation, shader time uniforms, particles, and (through
// FMOD) sound. It does this by presenting a "virtual" monotonic clock to code that
// lives inside the game and the other LeviLauncher mods, while the Android framework keeps the real clock
// (so the launcher UI, vsync and networking stay healthy).
//
// Packaged as a standalone LeviLauncher native mod (.levipack). The speed is changed
// live from the in-game Mod Menu (module "Kecepatan"). 1.0 = normal.

#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <time.h>
#include <errno.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#define LOG_TAG "LeviSlowMo"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int64_t kNsPerSec = 1000000000LL;

// ---------------------------------------------------------------- virtual clock

struct Anchor {
  int64_t real = 0;
  int64_t virt = 0;
  double speed = 1.0;
};

// The anchor is published as an immutable object through one atomic pointer, so the hot
// clock paths never take a lock (old anchors are intentionally leaked; they are tiny and
// only created when the speed changes).
const Anchor gIdentityAnchor{};
std::atomic<const Anchor *> gAnchor{&gIdentityAnchor};
std::atomic<bool> gSlow{false};

const Anchor &loadAnchor() { return *gAnchor.load(std::memory_order_acquire); }

void publishAnchor(int64_t real, int64_t virt, double speed) {
  gAnchor.store(new Anchor{real, virt, speed}, std::memory_order_release);
}

int64_t nsOf(const timespec &t) {
  return static_cast<int64_t>(t.tv_sec) * kNsPerSec + t.tv_nsec;
}

timespec tsOf(int64_t ns) {
  if (ns < 0) ns = 0;
  timespec t;
  t.tv_sec = static_cast<time_t>(ns / kNsPerSec);
  t.tv_nsec = static_cast<long>(ns % kNsPerSec);
  return t;
}

int64_t toVirtual(int64_t real) {
  const Anchor &a = loadAnchor();
  return a.virt + static_cast<int64_t>(static_cast<double>(real - a.real) * a.speed);
}

int64_t toReal(int64_t virt) {
  const Anchor &a = loadAnchor();
  return a.real + static_cast<int64_t>(static_cast<double>(virt - a.virt) / a.speed);
}

double currentSpeed() { return loadAnchor().speed; }

bool isMonotonic(clockid_t id) {
  return id == CLOCK_MONOTONIC || id == CLOCK_MONOTONIC_RAW ||
         id == CLOCK_MONOTONIC_COARSE;
}

// Anti-freeze helpers.
//
// Frame pacing and vsync code compares the game's clock with real system timestamps. A
// slowed clock falls further behind real time every second, so such code can end up
// waiting for seconds ("screen freeze"). Two protections:
//   1. On the thread that presents frames (eglSwapBuffers / vkQueuePresentKHR) the game's own
//      code keeps the real clock. If that turns out to be the same thread that updates audio (= the game logic
//      thread) the protection switches itself off, because it would defeat the slowdown.
//   2. No hooked sleep or wait is ever longer than kMaxSleepNs.
constexpr int64_t kMaxSleepNs = 100LL * 1000 * 1000;
thread_local bool tlsRenderThread = false;
std::atomic<bool> gRenderRealtime{true};

// ------------------------------------------------------------ original functions

using SteadyNowFn = int64_t (*)();
using ClockGettimeFn = int (*)(clockid_t, timespec *);
using ClockNanosleepFn = int (*)(clockid_t, int, const timespec *, timespec *);
using NanosleepFn = int (*)(const timespec *, timespec *);
using SleepForFn = void (*)(const int64_t *);

SteadyNowFn gOrigSteadyNow = nullptr;
ClockGettimeFn gOrigClockGettime = nullptr;
ClockNanosleepFn gOrigClockNanosleep = nullptr;
NanosleepFn gOrigNanosleep = nullptr;
SleepForFn gOrigSleepFor = nullptr;

int64_t rawMonotonicNs() {
  timespec t;
  if (gOrigClockGettime) {
    gOrigClockGettime(CLOCK_MONOTONIC, &t);
  } else {
    clock_gettime(CLOCK_MONOTONIC, &t);
  }
  return nsOf(t);
}

// ------------------------------------------- "which callers get the slow clock?"
//
// Everything that is not part of Android itself: the game, other LeviLauncher mods,
// shader loaders, ... Android system libraries keep the real clock so vsync, audio and
// networking stay healthy. The list of modules is refreshed regularly so mods that load
// later are picked up too.

struct Range {
  uintptr_t lo;
  uintptr_t hi;
};

constexpr int kMaxRanges = 192;
Range gRanges[2][kMaxRanges];
std::atomic<int> gCounts[2] = {{0}, {0}};
std::atomic<int> gActiveSet{0};

bool startsWith(const char *text, const char *prefix) {
  return strncmp(text, prefix, strlen(prefix)) == 0;
}

const char *baseName(const char *path) {
  const char *slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

bool isGameLibrary(const char *path) {
  return path && strcmp(baseName(path), "libminecraftpe.so") == 0;
}

bool isScalable(const char *path) {
  if (!path || !*path) return false;
  if (isGameLibrary(path)) return true;
  if (!strchr(path, '/')) return false; // loaded by soname = system library
  static const char *const kSystemPrefixes[] = {"/system/", "/apex/",      "/vendor/",
                                                "/product/", "/system_ext/", "/odm/"};
  for (const char *prefix : kSystemPrefixes) {
    if (startsWith(path, prefix)) return false;
  }
  const char *base = baseName(path);
  static const char *const kSkipNames[] = {"libc++_shared.so", "libpreloader.so",
                                           "libkecepatan.so",  "libslowmo.so",
                                           "libinbuiltmods.so", "libworldtools.so"};
  for (const char *name : kSkipNames) {
    if (strcmp(base, name) == 0) return false;
  }
  if (startsWith(base, "libfmod") || startsWith(base, "libHttpClient")) return false;
  return true;
}

struct Collector {
  Range *out;
  int count;
  bool game;
  uintptr_t gameLo;
  uintptr_t gameHi;
};

std::atomic<uintptr_t> gGameLo{0};
std::atomic<uintptr_t> gGameHi{0};

int collectCallback(dl_phdr_info *info, size_t, void *data) {
  auto *collector = static_cast<Collector *>(data);
  const char *name = info->dlpi_name;
  if (!isScalable(name) || collector->count >= kMaxRanges) return 0;
  uintptr_t lo = UINTPTR_MAX;
  uintptr_t hi = 0;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    const uintptr_t start =
        static_cast<uintptr_t>(info->dlpi_addr) + static_cast<uintptr_t>(ph.p_vaddr);
    const uintptr_t end = start + static_cast<uintptr_t>(ph.p_memsz);
    lo = std::min<uintptr_t>(lo, start);
    hi = std::max<uintptr_t>(hi, end);
  }
  if (hi > lo) {
    collector->out[collector->count++] = Range{lo, hi};
    if (isGameLibrary(name)) {
      collector->game = true;
      collector->gameLo = lo;
      collector->gameHi = hi;
    }
  }
  return 0;
}

// Rebuilds the list of modules that get the slow clock. Returns true once the game
// library itself is loaded.
bool refreshModules() {
  const int next = 1 - gActiveSet.load();
  Collector collector{gRanges[next], 0, false, 0, 0};
  dl_iterate_phdr(collectCallback, &collector);
  std::sort(collector.out, collector.out + collector.count,
            [](const Range &x, const Range &y) { return x.lo < y.lo; });
  gCounts[next].store(collector.count);
  gActiveSet.store(next);
  if (collector.game) {
    gGameLo.store(collector.gameLo);
    gGameHi.store(collector.gameHi);
  }
  return collector.game;
}

inline bool inScalable(const void *returnAddress) {
  const int set = gActiveSet.load(std::memory_order_relaxed);
  const int count = gCounts[set].load(std::memory_order_relaxed);
  const Range *ranges = gRanges[set];
  const uintptr_t address = reinterpret_cast<uintptr_t>(returnAddress);
  int lo = 0;
  int hi = count;
  while (lo < hi) {
    const int mid = (lo + hi) / 2;
    if (ranges[mid].hi <= address) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < count && address >= ranges[lo].lo;
}

inline bool inGame(const void *returnAddress) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(returnAddress);
  return address >= gGameLo.load(std::memory_order_relaxed) &&
         address < gGameHi.load(std::memory_order_relaxed);
}

// Should the code that called us see the slowed clock?
//
// The frame-presenting thread keeps the real clock only for the game's own code (its frame
// pacing). Other mods running on that thread, such as the screen recorder, still get the
// slowed clock, so their timestamps stay in game time (recordings play back sped up).
inline bool shouldScale(const void *returnAddress) {
  if (!gSlow.load(std::memory_order_relaxed)) return false;
  if (tlsRenderThread && gRenderRealtime.load(std::memory_order_relaxed) &&
      inGame(returnAddress)) {
    return false;
  }
  return inScalable(returnAddress);
}

// ------------------------------------------------------------------------ FMOD
//
// Sound is slowed by setting the pitch of FMOD's master channel group (speed and pitch
// drop together, like slow motion). The game may call FMOD through its C++ API, so both
// the C and the C++ entry points are hooked just to learn the FMOD system pointer.

using FmodMemberFn = int (*)(void *self);
using FmodInitFn = int (*)(void *, int, unsigned int, void *);
using FmodGetMasterFn = int (*)(void *, void **);
using FmodSetPitchFn = int (*)(void *, float);

FmodGetMasterFn gFmodGetMaster = nullptr;
FmodSetPitchFn gFmodSetPitch = nullptr;
std::atomic<void *> gFmodSystem{nullptr};
std::atomic<bool> gFmodReady{false};
std::atomic<bool> gFmodWarned{false};

void applyAudioSpeed(double speed) {
  void *system = gFmodSystem.load();
  if (!system || !gFmodGetMaster || !gFmodSetPitch) return;
  void *master = nullptr;
  const int r1 = gFmodGetMaster(system, &master);
  if (r1 != 0 || !master) {
    LOGW("FMOD getMasterChannelGroup failed (%d)", r1);
    return;
  }
  const int r2 = gFmodSetPitch(master, static_cast<float>(speed));
  LOGI("FMOD master pitch set to %.2f (result %d)", speed, r2);
}

void onFmodSystem(void *system) {
  if (!system || gFmodSystem.load() == system) return;
  gFmodSystem.store(system);
  LOGI("FMOD system captured");
  applyAudioSpeed(currentSpeed());
}

template <int N> struct FmodInitHook {
  static FmodInitFn orig;
  static int detour(void *system, int maxChannels, unsigned int flags, void *extra) {
    const int result = orig(system, maxChannels, flags, extra);
    if (result == 0) onFmodSystem(system);
    return result;
  }
};
template <int N> FmodInitFn FmodInitHook<N>::orig = nullptr;

template <int N> struct FmodUpdateHook {
  static FmodMemberFn orig;
  static int detour(void *system) {
    if (tlsRenderThread && gRenderRealtime.exchange(false)) {
      LOGW("the frame-presenting thread also updates audio: render-thread protection off");
    }
    onFmodSystem(system);
    return orig(system);
  }
};
template <int N> FmodMemberFn FmodUpdateHook<N>::orig = nullptr;

// --------------------------------------------------------------------- detours

int64_t hkSteadyNow() {
  const void *ra = __builtin_return_address(0);
  const int64_t raw = gOrigSteadyNow();
  if (!shouldScale(ra)) return raw;
  return toVirtual(raw);
}

int hkClockGettime(clockid_t id, timespec *ts) {
  const void *ra = __builtin_return_address(0);
  const int result = gOrigClockGettime(id, ts);
  if (result == 0 && ts && isMonotonic(id) && shouldScale(ra)) {
    *ts = tsOf(toVirtual(nsOf(*ts)));
  }
  return result;
}

// Sleeps are not stretched (the game re-checks its clock after waking); they are only
// converted when absolute and capped so a clock mismatch can never freeze a thread.
int hkClockNanosleep(clockid_t id, int flags, const timespec *req, timespec *rem) {
  const void *ra = __builtin_return_address(0);
  if (req && shouldScale(ra)) {
    if (flags & TIMER_ABSTIME) {
      if (isMonotonic(id)) {
        const int64_t target = std::min(toReal(nsOf(*req)), rawMonotonicNs() + kMaxSleepNs);
        const timespec t = tsOf(target);
        return gOrigClockNanosleep(id, flags, &t, rem);
      }
    } else {
      const timespec t = tsOf(std::min<int64_t>(nsOf(*req), kMaxSleepNs));
      return gOrigClockNanosleep(id, flags, &t, rem);
    }
  }
  return gOrigClockNanosleep(id, flags, req, rem);
}

int hkNanosleep(const timespec *req, timespec *rem) {
  const void *ra = __builtin_return_address(0);
  if (req && shouldScale(ra)) {
    const timespec t = tsOf(std::min<int64_t>(nsOf(*req), kMaxSleepNs));
    return gOrigNanosleep(&t, rem);
  }
  return gOrigNanosleep(req, rem);
}

// std::this_thread::sleep_for(const std::chrono::nanoseconds &)
void hkSleepFor(const int64_t *ns) {
  const void *ra = __builtin_return_address(0);
  if (ns && shouldScale(ra)) {
    const int64_t capped = std::min<int64_t>(*ns, kMaxSleepNs);
    gOrigSleepFor(&capped);
    return;
  }
  gOrigSleepFor(ns);
}

// Frame presentation: remember which thread presents frames.
using EglSwapFn = unsigned int (*)(void *, void *);
using EglSwapDamageFn = unsigned int (*)(void *, void *, void *, int);
using VkPresentFn = int (*)(void *, const void *);
EglSwapFn gOrigEglSwap = nullptr;
EglSwapDamageFn gOrigEglSwapDamage = nullptr;
VkPresentFn gOrigVkPresent = nullptr;

unsigned int hkEglSwap(void *display, void *surface) {
  tlsRenderThread = true;
  return gOrigEglSwap(display, surface);
}

unsigned int hkEglSwapDamage(void *display, void *surface, void *rects, int count) {
  tlsRenderThread = true;
  return gOrigEglSwapDamage(display, surface, rects, count);
}

int hkVkPresent(void *queue, const void *info) {
  tlsRenderThread = true;
  return gOrigVkPresent(queue, info);
}

// --------------------------------------------------------------------- install

bool installHook(const char *name, void *target, void *detour, void **orig) {
  if (!target) {
    LOGW("%s: symbol not found, skipped", name);
    return false;
  }
  const int result = pl::memory::hook(target, detour, orig);
  if (result != 0) {
    LOGW("%s: hook failed (%d)", name, result);
    return false;
  }
  LOGI("%s: hooked", name);
  return true;
}

void *findIn(const char *library, const char *symbol) {
  void *handle = dlopen(library, RTLD_NOW | RTLD_NOLOAD);
  if (!handle) return nullptr;
  return dlsym(handle, symbol);
}

char gFmodPath[512] = {0};

int fmodPathCallback(dl_phdr_info *info, size_t, void *) {
  const char *name = info->dlpi_name;
  if (!name || !*name) return 0;
  const char *base = baseName(name);
  if (strncmp(base, "libfmod", 7) == 0 && strncmp(base, "libfmodstudio", 13) != 0) {
    strncpy(gFmodPath, name, sizeof(gFmodPath) - 1);
    return 1;
  }
  return 0;
}

void *firstSymbol(void *handle, const char *a, const char *b = nullptr, const char *c = nullptr) {
  for (const char *name : {a, b, c}) {
    if (!name) continue;
    if (void *address = dlsym(handle, name)) return address;
  }
  return nullptr;
}

// Best effort and safe to call repeatedly: stops once the FMOD hooks are in.
void installFmod() {
  if (gFmodReady.load()) return;

  void *fmod = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
  if (!fmod) {
    gFmodPath[0] = 0;
    dl_iterate_phdr(fmodPathCallback, nullptr);
    if (gFmodPath[0]) fmod = dlopen(gFmodPath, RTLD_NOW | RTLD_NOLOAD);
  }
  if (!fmod) return; // not loaded yet, caller retries

  gFmodGetMaster = reinterpret_cast<FmodGetMasterFn>(firstSymbol(
      fmod, "FMOD_System_GetMasterChannelGroup",
      "_ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE"));
  gFmodSetPitch = reinterpret_cast<FmodSetPitchFn>(firstSymbol(
      fmod, "FMOD_ChannelGroup_SetPitch", "_ZN4FMOD12ChannelGroup8setPitchEf",
      "_ZN4FMOD14ChannelControl8setPitchEf"));
  if (!gFmodGetMaster || !gFmodSetPitch) {
    if (!gFmodWarned.exchange(true)) LOGW("FMOD pitch functions not found, sound speed disabled");
    return;
  }

  bool hooked = false;
  hooked |= installHook("FMOD_System_Init", dlsym(fmod, "FMOD_System_Init"),
                        reinterpret_cast<void *>(&FmodInitHook<0>::detour),
                        reinterpret_cast<void **>(&FmodInitHook<0>::orig));
  hooked |= installHook("FMOD::System::init", dlsym(fmod, "_ZN4FMOD6System4initEijPv"),
                        reinterpret_cast<void *>(&FmodInitHook<1>::detour),
                        reinterpret_cast<void **>(&FmodInitHook<1>::orig));
  hooked |= installHook("FMOD_System_Update", dlsym(fmod, "FMOD_System_Update"),
                        reinterpret_cast<void *>(&FmodUpdateHook<0>::detour),
                        reinterpret_cast<void **>(&FmodUpdateHook<0>::orig));
  hooked |= installHook("FMOD::System::update", dlsym(fmod, "_ZN4FMOD6System6updateEv"),
                        reinterpret_cast<void *>(&FmodUpdateHook<1>::detour),
                        reinterpret_cast<void **>(&FmodUpdateHook<1>::orig));
  if (hooked) {
    gFmodReady.store(true);
  } else if (!gFmodWarned.exchange(true)) {
    LOGW("no FMOD system entry point could be hooked, sound speed disabled");
  }
}

std::atomic<bool> gInstalled{false};

bool install() {
  if (gInstalled.load()) return true;

  if (!refreshModules()) return false; // game library not loaded yet, caller retries
  if (gInstalled.exchange(true)) return true;

  const int64_t now = rawMonotonicNs();
  publishAnchor(now, now, 1.0);

  bool timeHooked = false;
  timeHooked |= installHook("clock_gettime", dlsym(RTLD_DEFAULT, "clock_gettime"),
                            reinterpret_cast<void *>(&hkClockGettime),
                            reinterpret_cast<void **>(&gOrigClockGettime));
  timeHooked |= installHook("steady_clock::now",
                            findIn("libc++_shared.so", "_ZNSt6__ndk16chrono12steady_clock3nowEv"),
                            reinterpret_cast<void *>(&hkSteadyNow),
                            reinterpret_cast<void **>(&gOrigSteadyNow));
  installHook("clock_nanosleep", dlsym(RTLD_DEFAULT, "clock_nanosleep"),
              reinterpret_cast<void *>(&hkClockNanosleep),
              reinterpret_cast<void **>(&gOrigClockNanosleep));
  installHook("nanosleep", dlsym(RTLD_DEFAULT, "nanosleep"),
              reinterpret_cast<void *>(&hkNanosleep),
              reinterpret_cast<void **>(&gOrigNanosleep));
  installHook("this_thread::sleep_for",
              findIn("libc++_shared.so",
                     "_ZNSt6__ndk111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE"),
              reinterpret_cast<void *>(&hkSleepFor),
              reinterpret_cast<void **>(&gOrigSleepFor));

  installFmod();

  if (void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD)) {
    installHook("eglSwapBuffers", dlsym(egl, "eglSwapBuffers"),
                reinterpret_cast<void *>(&hkEglSwap),
                reinterpret_cast<void **>(&gOrigEglSwap));
    installHook("eglSwapBuffersWithDamageKHR", dlsym(egl, "eglSwapBuffersWithDamageKHR"),
                reinterpret_cast<void *>(&hkEglSwapDamage),
                reinterpret_cast<void **>(&gOrigEglSwapDamage));
  }
  if (void *vulkan = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD)) {
    installHook("vkQueuePresentKHR", dlsym(vulkan, "vkQueuePresentKHR"),
                reinterpret_cast<void *>(&hkVkPresent),
                reinterpret_cast<void **>(&gOrigVkPresent));
  }

  return timeHooked;
}

void setSpeed(double speed) {
  speed = std::clamp(speed, 0.05, 1.0);
  const int64_t real = rawMonotonicNs();
  const Anchor &old = loadAnchor();
  const int64_t virt =
      old.virt + static_cast<int64_t>(static_cast<double>(real - old.real) * old.speed);
  publishAnchor(real, virt, speed);
  gSlow.store(speed < 0.999);
  applyAudioSpeed(speed);
  LOGI("speed set to %.2f", speed);
}



constexpr const char *kModuleId = "kecepatan.tickrate";
constexpr const char *kTickKey = "tickrate";
constexpr const char *kRenderKey = "render_realtime";
constexpr int kNormalTps = 20;

class KecepatanMod {
public:
  static KecepatanMod &instance() {
    static KecepatanMod mod;
    return mod;
  }

  KecepatanMod() : mSelf(*ll::mod::NativeMod::current()) {}

  bool load(pl::mod::ModContext &context) {
    mConfigPath = context.configDir() / "tickrate.txt";
    mTps = readSavedTps();
    context.logger().info("Kecepatan loaded, saved tick rate {}", mTps.load());
    return true;
  }

  bool enable() {
    mEnabled = true;
    startWorkerThread();
    const bool registered = pl::modmenu::ModuleBuilder(kModuleId, "Kecepatan (Tick Rate)")
        .modId(mSelf.getId())
        .description("Tick rate game. 20 = normal, makin kecil makin lambat. "
                     "UI, animasi, air, texture, shader, dan suara ikut melambat.")
        .defaultEnabled(true)
        .onToggle(&KecepatanMod::onToggle)
        .config(kTickKey, "Tick rate (TPS)", pl::modmenu::ConfigType::SliderInt,
                std::to_string(mTps.load()), "1", "20")
        .config(kRenderKey, "Anti-freeze (pacing game waktu asli)",
                pl::modmenu::ConfigType::Toggle, mRenderRealtime.load() ? "true" : "false")
        .onConfigChanged(&KecepatanMod::onConfigChanged)
        .registerModule();
    if (registered) {
      mSelf.getLogger().info("Mod Menu module registered (mod id {})", mSelf.getId());
    } else {
      mSelf.getLogger().error("Mod Menu module registration failed (mod id {})", mSelf.getId());
    }
    return registered;
  }

  bool disable() {
    mEnabled = false;
    setSpeed(1.0);
    pl::modmenu::unregisterModule(kModuleId);
    return true;
  }

  bool unload() {
    mEnabled = false;
    mRunning = false;
    setSpeed(1.0);
    return true;
  }

private:
  ll::mod::NativeMod &mSelf;
  std::filesystem::path mConfigPath;
  std::atomic<int> mTps{kNormalTps};
  std::atomic<bool> mRenderRealtime{true};
  std::atomic<bool> mEnabled{false};
  std::atomic<bool> mRunning{false};
  std::atomic<bool> mThreadStarted{false};

  // File format: line 1 = tick rate, line 2 = anti-freeze (1/0).
  int readSavedTps() {
    std::ifstream in(mConfigPath);
    int value = kNormalTps;
    int render = 1;
    if (in >> value) {
      in >> render;
      mRenderRealtime = render != 0;
      gRenderRealtime = mRenderRealtime.load();
      return std::clamp(value, 1, kNormalTps);
    }
    return kNormalTps;
  }

  void saveSettings() const {
    std::error_code ec;
    std::filesystem::create_directories(mConfigPath.parent_path(), ec);
    std::ofstream out(mConfigPath, std::ios::trunc);
    out << mTps.load() << "\n" << (mRenderRealtime.load() ? 1 : 0) << "\n";
  }

  void applyCurrent() {
    const double speed = mEnabled.load() ? static_cast<double>(mTps.load()) / kNormalTps : 1.0;
    setSpeed(speed);
  }

  // The game library may load after this mod, and more mods may load later, so a small
  // background thread waits for the game, installs the hooks, then keeps the module list fresh.
  void startWorkerThread() {
    mRunning = true;
    if (mThreadStarted.exchange(true)) return;
    std::thread([this] {
      while (mRunning.load()) {
        if (!gInstalled.load()) {
          if (install()) applyCurrent();
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
        } else {
          refreshModules();
          installFmod();
          std::this_thread::sleep_for(std::chrono::seconds(2));
        }
      }
    }).detach();
  }

  static void onToggle(std::string_view, bool enabled) {
    auto &self = instance();
    self.mEnabled = enabled;
    self.applyCurrent();
  }

  static void onConfigChanged(std::string_view, std::string_view key, std::string_view value) {
    auto &self = instance();
    if (key == kRenderKey) {
      const bool on = value == "true" || value == "1";
      self.mRenderRealtime = on;
      gRenderRealtime = on;
      self.saveSettings();
      return;
    }
    if (key != kTickKey) return;
    int parsed = kNormalTps;
    try {
      parsed = static_cast<int>(std::stod(std::string(value)));
    } catch (...) {
      return;
    }
    self.mTps = std::clamp(parsed, 1, kNormalTps);
    self.saveSettings();
    self.applyCurrent();
  }
};

} // namespace

PL_REGISTER_MOD(KecepatanMod, KecepatanMod::instance())

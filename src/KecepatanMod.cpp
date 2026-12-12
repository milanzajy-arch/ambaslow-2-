// LeviLauncher "Kecepatan" (game speed) native module.
//
// Slows down everything the game itself perceives as time: tick rate, water and
// texture animation, UI animation, shader time uniforms, particles, and (through
// FMOD) sound. It does this by presenting a "virtual" monotonic clock to code that
// lives inside libminecraftpe.so, while the Android framework keeps the real clock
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

std::atomic_flag gLock;
Anchor gAnchor;
std::atomic<bool> gSlow{false};

struct SpinGuard {
  SpinGuard() {
    while (gLock.test_and_set(std::memory_order_acquire)) {
    }
  }
  ~SpinGuard() { gLock.clear(std::memory_order_release); }
};

Anchor loadAnchor() {
  SpinGuard guard;
  return gAnchor;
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
  const Anchor a = loadAnchor();
  return a.virt + static_cast<int64_t>(static_cast<double>(real - a.real) * a.speed);
}

int64_t toReal(int64_t virt) {
  const Anchor a = loadAnchor();
  return a.real + static_cast<int64_t>(static_cast<double>(virt - a.virt) / a.speed);
}

double currentSpeed() { return loadAnchor().speed; }

bool isMonotonic(clockid_t id) {
  return id == CLOCK_MONOTONIC || id == CLOCK_MONOTONIC_RAW ||
         id == CLOCK_MONOTONIC_COARSE;
}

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

// ------------------------------------------------------- "is the caller the game?"

std::atomic<uintptr_t> gGameLo{0};
std::atomic<uintptr_t> gGameHi{0};

int phdrCallback(dl_phdr_info *info, size_t, void *) {
  const char *name = info->dlpi_name;
  if (!name) return 0;
  const char *slash = strrchr(name, '/');
  const char *base = slash ? slash + 1 : name;
  if (strcmp(base, "libminecraftpe.so") != 0) return 0;
  uintptr_t lo = UINTPTR_MAX;
  uintptr_t hi = 0;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    const uintptr_t start = info->dlpi_addr + ph.p_vaddr;
    lo = std::min(lo, start);
    hi = std::max(hi, start + ph.p_memsz);
  }
  if (hi > lo) {
    gGameLo.store(lo);
    gGameHi.store(hi);
  }
  return 1;
}

inline bool inGame(const void *returnAddress) {
  const uintptr_t lo = gGameLo.load(std::memory_order_relaxed);
  const uintptr_t ra = reinterpret_cast<uintptr_t>(returnAddress);
  return lo != 0 && ra >= lo && ra < gGameHi.load(std::memory_order_relaxed);
}

// ------------------------------------------------------------------------ FMOD

using FmodInitFn = int (*)(void *, int, unsigned int, void *);
using FmodGetMasterFn = int (*)(void *, void **);
using FmodSetPitchFn = int (*)(void *, float);

FmodInitFn gOrigFmodInit = nullptr;
FmodGetMasterFn gFmodGetMaster = nullptr;
FmodSetPitchFn gFmodSetPitch = nullptr;
std::atomic<void *> gFmodSystem{nullptr};

void applyAudioSpeed(double speed) {
  void *system = gFmodSystem.load();
  if (!system || !gFmodGetMaster || !gFmodSetPitch) return;
  void *master = nullptr;
  if (gFmodGetMaster(system, &master) == 0 && master) {
    gFmodSetPitch(master, static_cast<float>(speed));
  }
}

int hkFmodInit(void *system, int maxChannels, unsigned int flags, void *extra) {
  const int result = gOrigFmodInit(system, maxChannels, flags, extra);
  if (result == 0) {
    gFmodSystem.store(system);
    applyAudioSpeed(currentSpeed());
  }
  return result;
}

// --------------------------------------------------------------------- detours

int64_t hkSteadyNow() {
  const void *ra = __builtin_return_address(0);
  const int64_t raw = gOrigSteadyNow();
  if (!gSlow.load(std::memory_order_relaxed) || !inGame(ra)) return raw;
  return toVirtual(raw);
}

int hkClockGettime(clockid_t id, timespec *ts) {
  const void *ra = __builtin_return_address(0);
  const int result = gOrigClockGettime(id, ts);
  if (result == 0 && ts && gSlow.load(std::memory_order_relaxed) &&
      isMonotonic(id) && inGame(ra)) {
    *ts = tsOf(toVirtual(nsOf(*ts)));
  }
  return result;
}

int hkClockNanosleep(clockid_t id, int flags, const timespec *req, timespec *rem) {
  const void *ra = __builtin_return_address(0);
  if (req && gSlow.load(std::memory_order_relaxed) && inGame(ra)) {
    if (flags & TIMER_ABSTIME) {
      if (isMonotonic(id)) {
        const timespec target = tsOf(toReal(nsOf(*req)));
        return gOrigClockNanosleep(id, flags, &target, rem);
      }
    } else {
      const double speed = currentSpeed();
      const timespec scaled = tsOf(static_cast<int64_t>(nsOf(*req) / speed));
      timespec left{};
      const int result = gOrigClockNanosleep(id, flags, &scaled, rem ? &left : nullptr);
      if (result == EINTR && rem) {
        *rem = tsOf(static_cast<int64_t>(nsOf(left) * speed));
      }
      return result;
    }
  }
  return gOrigClockNanosleep(id, flags, req, rem);
}

int hkNanosleep(const timespec *req, timespec *rem) {
  const void *ra = __builtin_return_address(0);
  if (req && gSlow.load(std::memory_order_relaxed) && inGame(ra)) {
    const double speed = currentSpeed();
    const timespec scaled = tsOf(static_cast<int64_t>(nsOf(*req) / speed));
    timespec left{};
    const int result = gOrigNanosleep(&scaled, rem ? &left : nullptr);
    if (result != 0 && rem) {
      *rem = tsOf(static_cast<int64_t>(nsOf(left) * speed));
    }
    return result;
  }
  return gOrigNanosleep(req, rem);
}

// std::this_thread::sleep_for(const std::chrono::nanoseconds &)
void hkSleepFor(const int64_t *ns) {
  const void *ra = __builtin_return_address(0);
  if (ns && gSlow.load(std::memory_order_relaxed) && inGame(ra)) {
    const int64_t scaled = static_cast<int64_t>(static_cast<double>(*ns) / currentSpeed());
    gOrigSleepFor(&scaled);
    return;
  }
  gOrigSleepFor(ns);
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

std::atomic<bool> gInstalled{false};

bool install() {
  if (gInstalled.load()) return true;

  dl_iterate_phdr(phdrCallback, nullptr);
  if (!gGameLo.load()) return false; // game library not loaded yet, caller retries
  if (gInstalled.exchange(true)) return true;

  const int64_t now = rawMonotonicNs();
  {
    SpinGuard guard;
    gAnchor.real = now;
    gAnchor.virt = now;
    gAnchor.speed = 1.0;
  }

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

  // Audio is best-effort: if FMOD symbols are missing, only sound stays at normal speed.
  void *fmod = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
  if (fmod) {
    gFmodGetMaster = reinterpret_cast<FmodGetMasterFn>(
        dlsym(fmod, "FMOD_System_GetMasterChannelGroup"));
    gFmodSetPitch = reinterpret_cast<FmodSetPitchFn>(dlsym(fmod, "FMOD_ChannelGroup_SetPitch"));
    installHook("FMOD_System_Init", dlsym(fmod, "FMOD_System_Init"),
                reinterpret_cast<void *>(&hkFmodInit),
                reinterpret_cast<void **>(&gOrigFmodInit));
  } else {
    LOGW("libfmod.so not loaded, sound speed disabled");
  }

  return timeHooked;
}

void setSpeed(double speed) {
  speed = std::clamp(speed, 0.05, 1.0);
  const int64_t real = rawMonotonicNs();
  {
    SpinGuard guard;
    const int64_t virt =
        gAnchor.virt + static_cast<int64_t>(static_cast<double>(real - gAnchor.real) * gAnchor.speed);
    gAnchor.real = real;
    gAnchor.virt = virt;
    gAnchor.speed = speed;
  }
  gSlow.store(speed < 0.999);
  applyAudioSpeed(speed);
  LOGI("speed set to %.2f", speed);
}



constexpr const char *kModuleId = "kecepatan.speed";
constexpr const char *kSpeedKey = "speed";

class KecepatanMod {
public:
  static KecepatanMod &instance() {
    static KecepatanMod mod;
    return mod;
  }

  bool load(pl::mod::ModContext &context) {
    mConfigPath = context.configDir() / "speed.txt";
    mPercent = readSavedPercent();
    context.logger().info("Kecepatan loaded, saved speed {}%", mPercent.load());
    return true;
  }

  bool enable() {
    mEnabled = true;
    startInstallThread();
    return pl::modmenu::ModuleBuilder(kModuleId, "Kecepatan")
        .modId("kecepatan")
        .description("Memperlambat semua hal di game: UI, animasi, air, texture, shader, dan suara.")
        .defaultEnabled(true)
        .onToggle(&KecepatanMod::onToggle)
        .config(kSpeedKey, "Kecepatan (%)", pl::modmenu::ConfigType::SliderInt,
                std::to_string(mPercent.load()), "10", "100")
        .onConfigChanged(&KecepatanMod::onConfigChanged)
        .registerModule();
  }

  bool disable() {
    mEnabled = false;
    setSpeed(1.0);
    pl::modmenu::unregisterModule(kModuleId);
    return true;
  }

  bool unload() {
    mEnabled = false;
    setSpeed(1.0);
    return true;
  }

private:
  std::filesystem::path mConfigPath;
  std::atomic<int> mPercent{100};
  std::atomic<bool> mEnabled{false};
  std::atomic<bool> mThreadStarted{false};

  int readSavedPercent() const {
    std::ifstream in(mConfigPath);
    int value = 100;
    if (in >> value) return std::clamp(value, 10, 100);
    return 100;
  }

  void savePercent(int value) const {
    std::error_code ec;
    std::filesystem::create_directories(mConfigPath.parent_path(), ec);
    std::ofstream out(mConfigPath, std::ios::trunc);
    out << value << "\n";
  }

  void applyCurrent() {
    setSpeed(mEnabled.load() ? mPercent.load() / 100.0 : 1.0);
  }

  // The game library may load after the mod does, so keep trying for a minute.
  void startInstallThread() {
    if (mThreadStarted.exchange(true)) return;
    std::thread([this] {
      for (int i = 0; i < 240; ++i) {
        if (install()) {
          applyCurrent();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      LOGW("libminecraftpe.so never appeared, speed control disabled");
    }).detach();
  }

  static void onToggle(std::string_view, bool enabled) {
    auto &self = instance();
    self.mEnabled = enabled;
    self.applyCurrent();
  }

  static void onConfigChanged(std::string_view, std::string_view key, std::string_view value) {
    if (key != kSpeedKey) return;
    int parsed = 100;
    try {
      parsed = static_cast<int>(std::stod(std::string(value)));
    } catch (...) {
      return;
    }
    auto &self = instance();
    self.mPercent = std::clamp(parsed, 10, 100);
    self.savePercent(self.mPercent.load());
    self.applyCurrent();
  }
};

} // namespace

PL_REGISTER_MOD(KecepatanMod, KecepatanMod::instance())

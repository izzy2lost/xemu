#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_system.h>

#include <GLES3/gl3.h>
#include <toml++/toml.h>

#include <android/log.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <jni.h>

#include <atomic>
#include <climits>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/system_properties.h>
#include <errno.h>
#include <unistd.h>

#include "xemu-settings.h"
#include "hw/xbox/nv2a/debug.h"
#include "xemu_lan.h"

extern "C" void xemu_set_fp_safe(bool enable);
extern "C" bool xemu_get_fp_safe(void);
extern "C" void xemu_set_fast_fences(bool enable);
extern "C" bool xemu_get_fast_fences(void);
extern "C" void xemu_set_fp_jit(bool enable);
extern "C" bool xemu_get_fp_jit(void);
extern "C" void xemu_set_draw_reorder(bool enable);
extern "C" bool xemu_get_draw_reorder(void);
extern "C" void xemu_set_draw_merge(bool enable);
extern "C" bool xemu_get_draw_merge(void);
extern "C" void xemu_set_bindless_textures(bool enable);
extern "C" bool xemu_get_bindless_textures(void);
extern "C" void xemu_set_async_compile(bool enable);
extern "C" bool xemu_get_async_compile(void);
extern "C" void xemu_set_frame_skip(bool enable);
extern "C" bool xemu_get_frame_skip(void);
extern "C" void xemu_set_submit_frames(int count);
extern "C" int xemu_get_submit_frames(void);
extern "C" void xemu_set_tier1_threshold(int value);
extern "C" int xemu_get_tier1_threshold(void);
extern "C" bool runstate_is_running(void);
extern "C" void xemu_android_pause_emulation(void);
extern "C" void xemu_android_resume_emulation(void);
extern "C" void xemu_android_request_exit(void);
extern "C" void xemu_android_set_qemu_thread_finished(bool finished);
extern "C" void xemu_android_set_display_mode_setting(int mode);

extern "C" bool xemu_android_is_debug_logging_enabled(void)
{
    return false; // TODO: wire to settings toggle
}

/* Stub: old GL display readback — replaced by texture-based path in new GL display.c.
 * ui/xemu.c still calls this; returning false makes it use the fallback. */
extern "C" bool nv2a_android_copy_readback(uint8_t **buffer, size_t *buffer_size,
                                            int *width, int *height)
{
    (void)buffer; (void)buffer_size; (void)width; (void)height;
    return false;
}

#ifdef CONFIG_VULKAN
#include <adrenotools/driver.h>
#include <dlfcn.h>
#include <volk.h>

static void* g_custom_vulkan_library = nullptr;
/* True only when a user-installed GPU driver ZIP was loaded (e.g. Turnip). */
static bool g_vulkan_custom_driver_zip_loaded = false;

extern "C" PFN_vkGetInstanceProcAddr xemu_android_get_vk_proc_addr(void)
{
    if (!g_custom_vulkan_library) {
        return nullptr;
    }
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(g_custom_vulkan_library, "vkGetInstanceProcAddr"));
}

extern "C" bool xemu_android_vulkan_custom_driver_zip_loaded(void)
{
    return g_vulkan_custom_driver_zip_loaded;
}
#else
extern "C" bool xemu_android_vulkan_custom_driver_zip_loaded(void)
{
    return false;
}
#endif

static int g_dvd_fd = -1;
// QEMU's fdset matches on the exact access mode: a request for O_RDONLY will
// not accept an O_RDWR descriptor, nor the other way round. media=cdrom asks
// for O_RDONLY while media=disk (Chihiro) may ask for either, so publish both
// descriptors in set 0 and let QEMU pick the one it wants.
static int g_dvd_fd_rw = -1;
// True when no writable descriptor could be obtained (SAF providers do not
// always grant one); the drive is then marked readonly=on to match.
static bool g_dvd_fd_readonly = true;

// A split image's parts after the first (name.2.iso ...), read by the
// "x1disc" block driver (block_x1disc.c) for the drive's file. Open for the
// whole run.
static std::vector<int> g_dvd_later_fds;
extern "C" void x1box_disc_set_later_parts(const char* filename, const int* fds, unsigned n);
extern "C" unsigned x1box_disc_later_part_paths(const char* path, char* out[15]);

static void CloseDvdLaterParts() {
  x1box_disc_set_later_parts(nullptr, nullptr, 0);
  for (int fd : g_dvd_later_fds) {
    close(fd);
  }
  g_dvd_later_fds.clear();
}

// Consumed by system/vl.c when it builds the -drive for the disc.
extern "C" int xemu_android_dvd_fd_is_readonly(void) {
  return g_dvd_fd_readonly ? 1 : 0;
}
static std::atomic_bool g_return_to_library_on_exit{false};

namespace {
constexpr const char* kLogTag = "xemu-android";
constexpr const char* kPrefsName = "x1box_prefs";

static JNIEnv* GetEnv();
static jobject GetActivity(JNIEnv* env);
static bool HasException(JNIEnv* env, const char* context);

static void LogInfo(const char* msg) {
  __android_log_print(ANDROID_LOG_INFO, kLogTag, "%s", msg);
}

static void LogInfoFmt(const char* fmt, const char* detail) {
  __android_log_print(ANDROID_LOG_INFO, kLogTag, fmt, detail);
}

static void LogInfoInt(const char* fmt, int value) {
  __android_log_print(ANDROID_LOG_INFO, kLogTag, fmt, value);
}

static void LogError(const char* msg) {
  __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", msg);
}

static void LogErrorInt(const char* fmt, int value) {
  __android_log_print(ANDROID_LOG_ERROR, kLogTag, fmt, value);
}

static void LogErrorFmt(const char* fmt, const char* detail) {
  __android_log_print(ANDROID_LOG_ERROR, kLogTag, fmt, detail);
}

static bool EnsureDirExists(const std::string& path) {
  if (path.empty()) return false;
  if (mkdir(path.c_str(), 0755) == 0) return true;
  return errno == EEXIST;
}

static bool FileExists(const std::string& path) {
  if (path.empty()) return false;
  struct stat st {};
  return stat(path.c_str(), &st) == 0;
}

static int64_t FileSize(const std::string& path) {
  if (path.empty()) return -1;
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) return -1;
  return static_cast<int64_t>(st.st_size);
}

static uint64_t GetPhysicalMemoryBytes() {
  const long pages = sysconf(_SC_PHYS_PAGES);
  const long pageSize = sysconf(_SC_PAGE_SIZE);
  if (pages > 0 && pageSize > 0) {
    return static_cast<uint64_t>(pages) * static_cast<uint64_t>(pageSize);
  }
  return 0;
}

static bool IsLowMemoryDevice() {
  constexpr uint64_t kFourGiB = 4ULL * 1024 * 1024 * 1024;
  const uint64_t physicalBytes = GetPhysicalMemoryBytes();
  return physicalBytes > 0 && physicalBytes <= kFourGiB;
}

static int DefaultSubmitFramesForDevice() {
  if (IsLowMemoryDevice()) {
    /*
     * Each additional submit frame owns a complete VRAM mirror plus upload
     * arenas. On a 64 MiB Xbox configuration the second slot costs about
     * 117 MiB. Low-memory Android devices benefit more from avoiding reclaim
     * and swap stalls than from one extra frame of GPU queue depth.
     *
     * sysconf reports usable memory (about 3.56 GiB on a nominal 4 GiB
     * phone), so comparing with 4 GiB includes the intended device class.
     */
    return 1;
  }
  return 2;
}

static void LogQcow2Info(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return;

  uint8_t hdr[72];
  if (fread(hdr, 1, sizeof(hdr), f) < sizeof(hdr)) {
    fclose(f);
    return;
  }

  uint32_t magic = (uint32_t)hdr[0] << 24 | hdr[1] << 16 | hdr[2] << 8 | hdr[3];
  if (magic != 0x514649fbu) {
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "QCOW2 check: %s is raw (magic=0x%08x)", path.c_str(), magic);
    fclose(f);
    return;
  }

  uint64_t backing_offset = 0;
  uint32_t backing_size = 0;
  for (int i = 0; i < 8; i++) backing_offset = (backing_offset << 8) | hdr[8 + i];
  for (int i = 0; i < 4; i++) backing_size   = (backing_size   << 8) | hdr[16 + i];

  uint64_t virtual_size = 0;
  for (int i = 0; i < 8; i++) virtual_size = (virtual_size << 8) | hdr[24 + i];

  __android_log_print(ANDROID_LOG_INFO, kLogTag,
                      "QCOW2: %s  virtual_size=%" PRIu64 " (%.1f GB)  file_size=%" PRId64,
                      path.c_str(), virtual_size,
                      (double)virtual_size / (1024.0 * 1024.0 * 1024.0),
                      FileSize(path));

  if (backing_offset != 0 && backing_size != 0 && backing_size < 4096) {
    std::vector<char> backing(backing_size + 1, '\0');
    fseek(f, (long)backing_offset, SEEK_SET);
    fread(backing.data(), 1, backing_size, f);
    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                        "QCOW2 WARNING: backing file = '%s'  -- reads of unmodified "
                        "sectors will FAIL if this file is missing!",
                        backing.data());
  }
  fclose(f);
}

static bool IsTcgTuningEnabled() {
  const char* value = SDL_getenv("XEMU_ANDROID_TCG_TUNING");
  return !(value && value[0] == '0');
}

static void LoadGameControllerMappingsFromAssets() {
  constexpr const char* kDbAssetName = "gamecontrollerdb.txt";

  JNIEnv* env = GetEnv();
  jobject activity = GetActivity(env);
  if (!env || !activity) {
    LogInfo("Controller mappings: JNI unavailable");
    return;
  }

  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getAssets = env->GetMethodID(
      activityClass, "getAssets", "()Landroid/content/res/AssetManager;");
  if (!getAssets) {
    LogInfo("Controller mappings: Activity.getAssets() not found");
    return;
  }

  jobject assetManagerObj = env->CallObjectMethod(activity, getAssets);
  if (HasException(env, "Activity.getAssets") || !assetManagerObj) {
    LogInfo("Controller mappings: could not access AssetManager");
    return;
  }

  AAssetManager* assetManager = AAssetManager_fromJava(env, assetManagerObj);
  env->DeleteLocalRef(assetManagerObj);
  if (!assetManager) {
    LogInfo("Controller mappings: AssetManager bridge failed");
    return;
  }

  AAsset* asset = AAssetManager_open(assetManager, kDbAssetName, AASSET_MODE_STREAMING);
  if (!asset) {
    LogInfo("Controller mappings: no custom gamecontrollerdb.txt in assets");
    return;
  }

  const off_t length = AAsset_getLength(asset);
  if (length <= 0 || length > INT_MAX) {
    AAsset_close(asset);
    LogError("Controller mappings: invalid gamecontrollerdb.txt size");
    return;
  }

  std::vector<char> data(static_cast<size_t>(length));
  size_t total = 0;
  while (total < data.size()) {
    const int read = AAsset_read(asset, data.data() + total,
                                 static_cast<size_t>(data.size() - total));
    if (read <= 0) {
      break;
    }
    total += static_cast<size_t>(read);
  }
  AAsset_close(asset);

  if (total == 0) {
    LogError("Controller mappings: gamecontrollerdb.txt is empty");
    return;
  }
  data.resize(total);

  SDL_IOStream* rw = SDL_IOFromConstMem(data.data(), static_cast<int>(data.size()));
  if (!rw) {
    LogErrorFmt("Controller mappings: SDL_IOFromConstMem failed: %s", SDL_GetError());
    return;
  }

  const int added = SDL_AddGamepadMappingsFromIO(rw, true);
  if (added < 0) {
    LogErrorFmt("Controller mappings: failed to parse gamecontrollerdb.txt: %s", SDL_GetError());
    return;
  }

  LogInfoInt("Controller mappings loaded from assets: %d", added);
}

static const char* GetTcgThreadFromEnv() {
  const char* value = SDL_getenv("XEMU_ANDROID_TCG_THREAD");
  if (value && strcmp(value, "single") == 0) {
    return "single";
  }
  return "multi";
}

static int GetTcgTbSizeFromEnv() {
  constexpr int kMinTbSize = 32;
  constexpr int kMaxTbSize = 512;
  const int defaultTbSize = IsLowMemoryDevice() ? 128 : 256;

  const char* value = SDL_getenv("XEMU_ANDROID_TCG_TB_SIZE");
  if (!value || value[0] == '\0') {
    return defaultTbSize;
  }

  char* end = nullptr;
  long parsed = strtol(value, &end, 10);
  if (end == value || (end && *end != '\0')) {
    return defaultTbSize;
  }
  if (parsed < kMinTbSize) {
    parsed = kMinTbSize;
  } else if (parsed > kMaxTbSize) {
    parsed = kMaxTbSize;
  }
  if (IsLowMemoryDevice() && parsed > 128) {
    parsed = 128;
  }
  return static_cast<int>(parsed);
}

static JNIEnv* GetEnv() {
  return static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
}

static jobject GetActivity(JNIEnv* env) {
  (void)env;
  return reinterpret_cast<jobject>(SDL_GetAndroidActivity());
}

static bool HasException(JNIEnv* env, const char* context) {
  if (!env->ExceptionCheck()) return false;
  env->ExceptionDescribe();
  env->ExceptionClear();
  LogErrorFmt("JNI exception in %s", context);
  return true;
}

static std::string JStringToString(JNIEnv* env, jstring value) {
  if (!value) return {};
  const char* utf = env->GetStringUTFChars(value, nullptr);
  if (!utf) return {};
  std::string out(utf);
  env->ReleaseStringUTFChars(value, utf);
  return out;
}

extern "C" void xemu_android_session_begin(const char* path);
extern "C" void xemu_android_session_set_state(const char* state);
extern "C" void xemu_android_session_end(void);

/*
 * If a session marker survived, the previous run never reached its clean exit.
 * Turn that into a human-readable report the debug export can include.
 *
 * This exists because the interesting case -- Android's lowmemorykiller
 * reclaiming the :xemu process -- is invisible to us: it is reported only to
 * logcat -b system, which needs READ_LOGS, a signature|privileged permission a
 * normal app cannot hold. Without this the export is simply empty, which is
 * exactly what a user's "it just crashes" report looked like.
 */
static void ReportPreviousSession(const std::string& marker_path,
                                  const std::string& report_path) {
  if (marker_path.empty() || report_path.empty()) {
    return;
  }

  std::ifstream marker(marker_path);
  if (!marker.is_open()) {
    /* Clean shutdown last time; drop any stale report. */
    remove(report_path.c_str());
    return;
  }

  std::string line, state = "unknown";
  long long start_ms = 0, update_ms = 0;
  int sig = 0, pid = 0;
  while (std::getline(marker, line)) {
    const char* c = line.c_str();
    if (!strncmp(c, "state=", 6)) state = line.substr(6);
    else if (!strncmp(c, "start_ms=", 9)) start_ms = atoll(c + 9);
    else if (!strncmp(c, "update_ms=", 10)) update_ms = atoll(c + 10);
    else if (!strncmp(c, "signal=", 7)) sig = atoi(c + 7);
    else if (!strncmp(c, "pid=", 4)) pid = atoi(c + 4);
  }
  marker.close();

  const char* verdict;
  if (sig != 0) {
    verdict = "terminated by a signal (see Crash Buffer for the fault)";
  } else if (state == "background") {
    verdict = "killed while backgrounded, most likely by the Android "
              "lowmemorykiller reclaiming the emulator process";
  } else {
    verdict = "died in the foreground without crashing -- an external kill "
              "(lowmemorykiller / user swipe / watchdog)";
  }

  std::ostringstream out;
  out << "Previous session did NOT shut down cleanly.\n"
      << "  verdict:  " << verdict << "\n"
      << "  state:    " << state << "\n"
      << "  signal:   " << sig << (sig ? "" : " (none recorded)") << "\n"
      << "  pid:      " << pid << "\n";
  if (start_ms && update_ms >= start_ms) {
    out << "  ran for:  " << (update_ms - start_ms) / 1000 << " s before the "
        << "last recorded state change\n";
  }

  std::ofstream report(report_path, std::ios::trunc);
  if (report.is_open()) {
    report << out.str();
  }
  __android_log_print(ANDROID_LOG_WARN, kLogTag,
                      "Previous session ended abnormally: %s "
                      "(state=%s signal=%d)",
                      verdict, state.c_str(), sig);
}

static bool HasInlineAioCrashFlag(const std::string& flag_path) {
  if (flag_path.empty()) {
    return false;
  }
  struct stat st {};
  return stat(flag_path.c_str(), &st) == 0;
}

static bool ShouldEnableInlineAioWorkaround(const std::string& crash_flag_path) {
  const char* forced = SDL_getenv("XEMU_ANDROID_INLINE_AIO");
  if (forced) {
    return forced[0] != '\0' && forced[0] != '0';
  }

  if (HasInlineAioCrashFlag(crash_flag_path)) {
    LogInfoFmt("Inline AIO enabled from crash marker: %s",
               crash_flag_path.c_str());
  }

  return true;
}

static std::string GetPrefString(JNIEnv* env, jobject activity, const char* key) {
  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getPrefs = env->GetMethodID(activityClass, "getSharedPreferences",
                                        "(Ljava/lang/String;I)Landroid/content/SharedPreferences;");
  if (!getPrefs) return {};
  jstring prefsName = env->NewStringUTF(kPrefsName);
  jobject prefs = env->CallObjectMethod(activity, getPrefs, prefsName, 0);
  env->DeleteLocalRef(prefsName);
  if (HasException(env, "getSharedPreferences") || !prefs) return {};

  jclass prefsClass = env->GetObjectClass(prefs);
  jmethodID getString = env->GetMethodID(
      prefsClass, "getString", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
  if (!getString) return {};

  std::string runtimeKeyStr = std::string("runtime_override_") + key;
  jstring jRuntimeKey = env->NewStringUTF(runtimeKeyStr.c_str());
  jstring runtimeValue = static_cast<jstring>(
      env->CallObjectMethod(prefs, getString, jRuntimeKey, nullptr));
  env->DeleteLocalRef(jRuntimeKey);
  if (!HasException(env, "SharedPreferences.getString") && runtimeValue) {
    std::string override = JStringToString(env, runtimeValue);
    env->DeleteLocalRef(runtimeValue);
    if (!override.empty()) {
      return override;
    }
  }

  jstring jkey = env->NewStringUTF(key);
  jstring jdefault = nullptr;
  jstring value = static_cast<jstring>(env->CallObjectMethod(prefs, getString, jkey, jdefault));
  env->DeleteLocalRef(jkey);
  if (HasException(env, "SharedPreferences.getString")) return {};

  std::string out = JStringToString(env, value);
  if (value) env->DeleteLocalRef(value);
  return out;
}

static int GetPrefInt(JNIEnv* env, jobject activity, const char* key, int defaultValue) {
  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getPrefs = env->GetMethodID(activityClass, "getSharedPreferences",
                                        "(Ljava/lang/String;I)Landroid/content/SharedPreferences;");
  if (!getPrefs) return defaultValue;
  jstring prefsName = env->NewStringUTF(kPrefsName);
  jobject prefs = env->CallObjectMethod(activity, getPrefs, prefsName, 0);
  env->DeleteLocalRef(prefsName);
  if (HasException(env, "getSharedPreferences") || !prefs) return defaultValue;

  jclass prefsClass = env->GetObjectClass(prefs);
  jmethodID getString = env->GetMethodID(
      prefsClass, "getString", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
  if (getString) {
    std::string runtimeKeyStr = std::string("runtime_override_") + key;
    jstring jRuntimeKey = env->NewStringUTF(runtimeKeyStr.c_str());
    jstring runtimeValue = static_cast<jstring>(
        env->CallObjectMethod(prefs, getString, jRuntimeKey, nullptr));
    env->DeleteLocalRef(jRuntimeKey);
    if (!HasException(env, "SharedPreferences.getString") && runtimeValue) {
      std::string override = JStringToString(env, runtimeValue);
      env->DeleteLocalRef(runtimeValue);
      if (!override.empty()) {
        char* end = nullptr;
        long parsed = strtol(override.c_str(), &end, 10);
        if (end && *end == '\0') {
          return static_cast<int>(parsed);
        }
      }
    }
  }

  jmethodID getInt = env->GetMethodID(prefsClass, "getInt", "(Ljava/lang/String;I)I");
  if (!getInt) return defaultValue;

  jstring jkey = env->NewStringUTF(key);
  jint result = env->CallIntMethod(prefs, getInt, jkey, (jint)defaultValue);
  env->DeleteLocalRef(jkey);
  if (HasException(env, "SharedPreferences.getInt")) return defaultValue;

  return result;
}

static bool GetPrefBool(JNIEnv* env, jobject activity, const char* key, bool defaultValue) {
  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getPrefs = env->GetMethodID(activityClass, "getSharedPreferences",
                                        "(Ljava/lang/String;I)Landroid/content/SharedPreferences;");
  if (!getPrefs) return defaultValue;
  jstring prefsName = env->NewStringUTF(kPrefsName);
  jobject prefs = env->CallObjectMethod(activity, getPrefs, prefsName, 0);
  env->DeleteLocalRef(prefsName);
  if (HasException(env, "getSharedPreferences") || !prefs) return defaultValue;

  jclass prefsClass = env->GetObjectClass(prefs);

  // Check for per-game runtime override (stored as string "true"/"false")
  jmethodID getStringMethod = env->GetMethodID(prefsClass, "getString",
      "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
  if (getStringMethod) {
    std::string runtimeKeyStr = std::string("runtime_override_") + key;
    jstring jRuntimeKey = env->NewStringUTF(runtimeKeyStr.c_str());
    jstring override = static_cast<jstring>(
        env->CallObjectMethod(prefs, getStringMethod, jRuntimeKey, nullptr));
    env->DeleteLocalRef(jRuntimeKey);
    if (!HasException(env, "SharedPreferences.getString") && override) {
      std::string overrideStr = JStringToString(env, override);
      env->DeleteLocalRef(override);
      if (overrideStr == "true") return true;
      if (overrideStr == "false") return false;
    }
  }

  jmethodID getBool = env->GetMethodID(prefsClass, "getBoolean", "(Ljava/lang/String;Z)Z");
  if (!getBool) return defaultValue;

  jstring jkey = env->NewStringUTF(key);
  jboolean result = env->CallBooleanMethod(prefs, getBool, jkey, (jboolean)defaultValue);
  env->DeleteLocalRef(jkey);
  if (HasException(env, "SharedPreferences.getBoolean")) return defaultValue;

  return result;
}

static int OpenUriAsNativeFd(JNIEnv* env, jobject activity, const std::string& uriString,
                             const char* openMode = "r") {
  if (uriString.empty()) return -1;

  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getContentResolver = env->GetMethodID(activityClass, "getContentResolver",
                                                   "()Landroid/content/ContentResolver;");
  if (!getContentResolver) return -1;
  jobject resolver = env->CallObjectMethod(activity, getContentResolver);
  if (HasException(env, "getContentResolver") || !resolver) return -1;

  jclass uriClass = env->FindClass("android/net/Uri");
  jmethodID parse = env->GetStaticMethodID(uriClass, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
  jstring juri = env->NewStringUTF(uriString.c_str());
  jobject uri = env->CallStaticObjectMethod(uriClass, parse, juri);
  env->DeleteLocalRef(juri);
  if (HasException(env, "Uri.parse") || !uri) return -1;

  jclass resolverClass = env->GetObjectClass(resolver);
  jmethodID openFd = env->GetMethodID(resolverClass, "openFileDescriptor",
      "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;");
  if (!openFd) return -1;

  jstring mode = env->NewStringUTF(openMode);
  jobject pfd = env->CallObjectMethod(resolver, openFd, uri, mode);
  env->DeleteLocalRef(mode);
  if (HasException(env, "openFileDescriptor") || !pfd) return -1;

  jclass pfdClass = env->GetObjectClass(pfd);
  jmethodID detach = env->GetMethodID(pfdClass, "detachFd", "()I");
  if (!detach) {
    jmethodID closePfd = env->GetMethodID(pfdClass, "close", "()V");
    if (closePfd) env->CallVoidMethod(pfd, closePfd);
    return -1;
  }

  jint fd = env->CallIntMethod(pfd, detach);
  if (HasException(env, "ParcelFileDescriptor.detachFd")) return -1;

  return static_cast<int>(fd);
}

// MainActivity.discLaterPartUris: a split image's later parts, one URI a line.
static std::vector<std::string> GetDiscLaterPartUris(JNIEnv* env, jobject activity,
                                                     const std::string& uriString) {
  std::vector<std::string> out;
  jclass activityClass = env->GetObjectClass(activity);
  jmethodID method = env->GetMethodID(activityClass, "discLaterPartUris",
                                      "(Ljava/lang/String;)Ljava/lang/String;");
  if (!method) {
    env->ExceptionClear();
    return out;
  }
  jstring juri = env->NewStringUTF(uriString.c_str());
  jstring result = static_cast<jstring>(env->CallObjectMethod(activity, method, juri));
  env->DeleteLocalRef(juri);
  if (HasException(env, "discLaterPartUris") || !result) return out;
  const std::string all = JStringToString(env, result);
  env->DeleteLocalRef(result);
  size_t start = 0;
  while (start < all.size()) {
    size_t end = all.find('\n', start);
    if (end == std::string::npos) end = all.size();
    if (end > start) out.push_back(all.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

// Opens a split image's later parts and hands them to the block driver.
static void SetupDvdLaterParts(JNIEnv* env, jobject activity, const std::string& drivePath,
                               const std::string& dvdPath, const std::string& dvdUri) {
  CloseDvdLaterParts();
  if (drivePath == dvdPath && !dvdPath.empty()) {
    char* paths[15];
    const unsigned n = x1box_disc_later_part_paths(dvdPath.c_str(), paths);
    for (unsigned i = 0; i < n; i++) {
      const int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
      if (fd >= 0) g_dvd_later_fds.push_back(fd);
      free(paths[i]);
      if (fd < 0) break;
    }
  } else if (drivePath == "/dev/fdset/0" && !dvdUri.empty()) {
    for (const std::string& uri : GetDiscLaterPartUris(env, activity, dvdUri)) {
      const int fd = OpenUriAsNativeFd(env, activity, uri);
      if (fd < 0) {
        LogError("Split image: a later part can't be opened");
        break;
      }
      g_dvd_later_fds.push_back(fd);
    }
  }
  if (!g_dvd_later_fds.empty()) {
    x1box_disc_set_later_parts(drivePath.c_str(), g_dvd_later_fds.data(),
                               (unsigned)g_dvd_later_fds.size());
    LogInfoInt("Split image: %d parts", (int)g_dvd_later_fds.size() + 1);
  }
}

static bool CopyUriToPath(JNIEnv* env, jobject activity, const std::string& uriString, const std::string& path) {
  if (uriString.empty() || path.empty()) return false;

  jclass activityClass = env->GetObjectClass(activity);
  jmethodID getContentResolver = env->GetMethodID(activityClass, "getContentResolver",
                                                 "()Landroid/content/ContentResolver;");
  if (!getContentResolver) return false;
  jobject resolver = env->CallObjectMethod(activity, getContentResolver);
  if (HasException(env, "getContentResolver") || !resolver) return false;

  jclass uriClass = env->FindClass("android/net/Uri");
  jmethodID parse = env->GetStaticMethodID(uriClass, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
  jstring juri = env->NewStringUTF(uriString.c_str());
  jobject uri = env->CallStaticObjectMethod(uriClass, parse, juri);
  env->DeleteLocalRef(juri);
  if (HasException(env, "Uri.parse") || !uri) return false;

  jclass resolverClass = env->GetObjectClass(resolver);
  jmethodID openInputStream = env->GetMethodID(
      resolverClass, "openInputStream", "(Landroid/net/Uri;)Ljava/io/InputStream;");
  jobject inputStream = env->CallObjectMethod(resolver, openInputStream, uri);
  if (HasException(env, "openInputStream") || !inputStream) return false;

  jclass fosClass = env->FindClass("java/io/FileOutputStream");
  jmethodID fosCtor = env->GetMethodID(fosClass, "<init>", "(Ljava/lang/String;)V");
  jstring jpath = env->NewStringUTF(path.c_str());
  jobject outputStream = env->NewObject(fosClass, fosCtor, jpath);
  env->DeleteLocalRef(jpath);
  if (HasException(env, "FileOutputStream.<init>") || !outputStream) return false;

  jclass inputClass = env->GetObjectClass(inputStream);
  jclass outputClass = env->GetObjectClass(outputStream);
  jmethodID readMethod = env->GetMethodID(inputClass, "read", "([B)I");
  jmethodID closeInput = env->GetMethodID(inputClass, "close", "()V");
  jmethodID writeMethod = env->GetMethodID(outputClass, "write", "([BII)V");
  jmethodID closeOutput = env->GetMethodID(outputClass, "close", "()V");
  if (!readMethod || !writeMethod) return false;

  bool ok = true;
  int64_t totalBytes = 0;
  const int kBufferSize = 64 * 1024;
  jbyteArray buffer = env->NewByteArray(kBufferSize);
  while (true) {
    jint read = env->CallIntMethod(inputStream, readMethod, buffer);
    if (HasException(env, "InputStream.read")) { ok = false; break; }
    if (read <= 0) break;
    env->CallVoidMethod(outputStream, writeMethod, buffer, 0, read);
    if (HasException(env, "OutputStream.write")) { ok = false; break; }
    totalBytes += read;
  }
  env->DeleteLocalRef(buffer);
  env->CallVoidMethod(inputStream, closeInput);
  env->CallVoidMethod(outputStream, closeOutput);
  HasException(env, "close streams");

  __android_log_print(ANDROID_LOG_INFO, kLogTag,
                      "CopyUriToPath: %s -> %s  bytes=%" PRId64 " ok=%d",
                      uriString.c_str(), path.c_str(), totalBytes, ok);
  if (ok && totalBytes == 0) {
    LogError("CopyUriToPath: source was empty or unreadable");
    ok = false;
  }
  return ok;
}

struct SetupFiles {
  std::string mcpx;
  std::string flash;
  std::string hdd;
  std::string dvd;
  std::string eeprom;
  std::string config_path;
  std::string inline_aio_flag_path;
  std::string session_marker_path;
  std::string last_session_report_path;
  std::string audio_driver;  // SDL audio driver hint ("aaudio", "android", "dummy")
};

struct DisplaySettings {
  int surface_scale = 1;
  int mem_limit_mib = 64;
  bool chihiro = false;  // Sega Chihiro arcade board (implies 128 MiB)
  std::string chihiro_controls = "gun";  // or "driving"
  bool chihiro_widescreen = false;  // 16:9 camera patch for known games
  bool vsync = false;
  bool unlock_framerate = true;
  bool validation_layers = false;
  bool skip_boot_anim = true;
  bool fp_jit = true;
  bool use_dsp = false;
  bool use_dsp_jit = true;
  bool hrtf = false;
  bool cache_shaders = true;
  bool net_enable = false;
  // Loopback endpoints of the System Link relay; empty when it is not running.
  std::string lan_bind;
  std::string lan_remote;
  std::string renderer = "vulkan";
  std::string filtering = "nearest";
  std::string aspect_ratio = "fit";
  std::string tcg_thread = "multi";
  std::string audio_driver = "openslES";
};

static bool WriteConfigToml(const std::string& config_path,
                            const std::string& mcpx,
                            const std::string& flash,
                            const std::string& hdd,
                            const std::string& dvd,
                            const std::string& eeprom,
                            int tcg_tb_size = 128,
                            const DisplaySettings& ds = {}) {
  if (config_path.empty()) return false;
  toml::table tbl;

  if (FileExists(config_path)) {
    try {
      tbl = toml::parse_file(config_path);
    } catch (const toml::parse_error&) {
      // Ignore parse errors; we'll rewrite a clean config.
    }
  }

  auto EnsureTable = [](toml::table& parent, std::string_view key) -> toml::table* {
    if (auto* node = parent.get(key)) {
      if (auto* existing = node->as_table()) {
        return existing;
      }
    }
    parent.insert_or_assign(key, toml::table{});
    return parent.get(key)->as_table();
  };

  toml::table* general = EnsureTable(tbl, "general");
  toml::table* display = EnsureTable(tbl, "display");
  toml::table* display_window = EnsureTable(*display, "window");
  toml::table* audio = EnsureTable(tbl, "audio");
  toml::table* audio_vp = EnsureTable(*audio, "vp");
  toml::table* android = EnsureTable(tbl, "android");
  toml::table* sys = EnsureTable(tbl, "sys");
  toml::table* files = EnsureTable(*sys, "files");
  if (!general || !display || !display_window || !audio || !audio_vp ||
      !android || !sys || !files) {
    LogErrorFmt("Failed to build config tables at %s", config_path.c_str());
    return false;
  }

  general->insert_or_assign("show_welcome", false);
  general->insert_or_assign("skip_boot_anim", ds.skip_boot_anim);
  display->insert_or_assign("renderer", ds.renderer);
  display->insert_or_assign("filtering", ds.filtering);
  display_window->insert_or_assign("vsync", ds.vsync);

  toml::table* display_quality = EnsureTable(*display, "quality");
  if (display_quality) {
    display_quality->insert_or_assign("surface_scale", ds.surface_scale);
  }

  toml::table* display_ui = EnsureTable(*display, "ui");
  if (display_ui) {
    display_ui->insert_or_assign("aspect_ratio", ds.aspect_ratio);
  }
  toml::table* display_vulkan = EnsureTable(*display, "vulkan");
  if (display_vulkan) {
    display_vulkan->insert_or_assign("validation_layers", ds.validation_layers);
  }
  if (!audio_vp->contains("num_workers")) {
    audio_vp->insert_or_assign("num_workers", 0);
  }
  audio->insert_or_assign("hrtf", ds.hrtf);
  audio->insert_or_assign("use_dsp", ds.use_dsp);
  audio->insert_or_assign("use_dsp_jit", ds.use_dsp_jit);
  if (!audio->contains("volume_limit")) {
    audio->insert_or_assign("volume_limit", 1.0);
  }
  if (!android->contains("force_cpu_blit")) {
    android->insert_or_assign("force_cpu_blit", false);
  }
  if (!android->contains("tcg_tuning")) {
    android->insert_or_assign("tcg_tuning", true);
  }
  android->insert_or_assign("tcg_thread",
                            ds.tcg_thread == "single" ? "single" : "multi");
  android->insert_or_assign("tcg_tb_size", tcg_tb_size);
  android->insert_or_assign("audio_driver", ds.audio_driver);

  toml::table* perf = EnsureTable(tbl, "perf");
  if (perf) {
    perf->insert_or_assign("unlock_framerate", ds.unlock_framerate);
    perf->insert_or_assign("fp_jit", ds.fp_jit);
    perf->insert_or_assign("cache_shaders", ds.cache_shaders);
  }

  toml::table* net = EnsureTable(tbl, "net");
  if (net) {
    if (!ds.lan_bind.empty()) {
      // System Link: QEMU's UDP netdev talks to the xemu_lan relay.
      net->insert_or_assign("enable", true);
      net->insert_or_assign("backend", "udp");
      toml::table* udp = EnsureTable(*net, "udp");
      if (udp) {
        udp->insert_or_assign("bind_addr", ds.lan_bind);
        udp->insert_or_assign("remote_addr", ds.lan_remote);
      }
    } else {
      net->insert_or_assign("enable", ds.net_enable);
      net->insert_or_assign("backend", "nat");
    }
  }

  sys->insert_or_assign("mem_limit", ds.mem_limit_mib == 128 ? "128" : "64");
  sys->insert_or_assign("chihiro", ds.chihiro);
  sys->insert_or_assign("chihiro_controls", ds.chihiro_controls);
  toml::table* chihiro = EnsureTable(tbl, "chihiro");
  toml::table* chihiro_settings = chihiro ? EnsureTable(*chihiro, "settings") : nullptr;
  if (chihiro_settings) {
    chihiro_settings->insert_or_assign("widescreen", ds.chihiro_widescreen);
  }

  files->insert_or_assign("bootrom_path", mcpx);
  files->insert_or_assign("flashrom_path", flash);
  files->insert_or_assign("eeprom_path", eeprom);
  files->insert_or_assign("hdd_path", hdd);
  files->insert_or_assign("dvd_path", dvd);

  std::ofstream out(config_path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    LogErrorFmt("Failed to write config at %s", config_path.c_str());
    return false;
  }
  out << tbl;
  out.close();
  return true;
}

// A readable game name for System Link discovery replies, from a file path
// or a SAF URI such as "content://.../primary%3AGames%2FHalo%20CE.iso".
static std::string GameNameFromPath(const std::string& path) {
  std::string decoded;
  for (size_t i = 0; i < path.size(); i++) {
    if (path[i] == '%' && i + 2 < path.size() &&
        isxdigit(uint8_t(path[i + 1])) && isxdigit(uint8_t(path[i + 2]))) {
      decoded += char(strtol(path.substr(i + 1, 2).c_str(), nullptr, 16));
      i += 2;
    } else {
      decoded += path[i];
    }
  }
  size_t sep = decoded.find_last_of("/:");
  std::string name = sep == std::string::npos ? decoded : decoded.substr(sep + 1);
  size_t dot = name.rfind('.');
  if (dot != std::string::npos && dot > 0) name.resize(dot);
  for (char& c : name) {
    if (c == '\n' || c == '\r') c = ' ';  // newlines delimit the reply
  }
  return name;
}

static void StartSystemLink(JNIEnv* env, jobject activity,
                            const std::string& game_path, DisplaySettings* ds) {
  xemu_lan::Config lan;
  lan.mode = xemu_lan::ParseMode(GetPrefString(env, activity, "setting_lan_mode"));
  if (lan.mode == xemu_lan::Mode::Off) return;
  lan.host_addr = GetPrefString(env, activity,
                                lan.mode == xemu_lan::Mode::Kai ? "setting_kai_host" : "setting_lan_host");
  char model[PROP_VALUE_MAX] = {};
  __system_property_get("ro.product.model", model);
  lan.name = model[0] ? model : "Android";
  lan.game = GameNameFromPath(game_path);
  if (xemu_lan::Start(lan, &ds->lan_bind, &ds->lan_remote)) {
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "System Link relay up (%s), QEMU %s -> %s",
                        lan.mode == xemu_lan::Mode::Host ? "host"
                        : lan.mode == xemu_lan::Mode::Kai ? "XLink Kai" : "join",
                        ds->lan_bind.c_str(), ds->lan_remote.c_str());
  } else {
    LogError("System Link relay failed to start; keeping the normal network setting");
  }
}

static SetupFiles SyncSetupFiles() {
  SetupFiles out{};
  JNIEnv* env = GetEnv();
  jobject activity = GetActivity(env);
  if (!env || !activity) {
    LogError("JNI environment not ready for setup sync");
    return out;
  }

  LogInfo("SyncSetupFiles: start");
  const char* basePath = SDL_GetAndroidInternalStoragePath();
  int extState = SDL_GetAndroidExternalStorageState();
  if (extState & SDL_ANDROID_EXTERNAL_STORAGE_WRITE) {
    const char* external = SDL_GetAndroidExternalStoragePath();
    if (external && external[0] != '\0') {
      basePath = external;
    }
  }
  if (!basePath || basePath[0] == '\0') {
    LogError("Storage path not available");
    return out;
  }
  LogInfoFmt("SyncSetupFiles: base path %s", basePath);

  std::string base = std::string(basePath) + "/x1box";
  EnsureDirExists(base);
  out.eeprom = base + "/eeprom.bin";
  out.inline_aio_flag_path = base + "/inline_aio_required.flag";
  out.session_marker_path = base + "/session.marker";
  out.last_session_report_path = base + "/last_session.txt";

  std::string envVars = GetPrefString(env, activity, "env_vars");
  if (!envVars.empty()) {
    std::istringstream stream(envVars);
    std::string line;
    while (std::getline(stream, line)) {
      if (line.empty()) continue;
      auto eq = line.find('=');
      if (eq == std::string::npos || eq == 0) continue;
      std::string key = line.substr(0, eq);
      std::string val = line.substr(eq + 1);
      setenv(key.c_str(), val.c_str(), 1);
      __android_log_print(ANDROID_LOG_INFO, kLogTag,
                          "env: %s=%s", key.c_str(), val.c_str());
    }
  }

  const std::string mcpxPath = GetPrefString(env, activity, "mcpxPath");
  const std::string flashPath = GetPrefString(env, activity, "flashPath");
  const std::string hddPath = GetPrefString(env, activity, "hddPath");
  const std::string dvdPath = GetPrefString(env, activity, "dvdPath");
  // A Chihiro game is a folder of its files with boot.id at the top (the
  // library unpacks .bin images into one): the machine follows the game,
  // a Chihiro with 128 MiB and the Chihiro BIOS, else an Xbox.
  const bool chihiroGame = !dvdPath.empty() && FileExists(dvdPath + "/boot.id");
  const std::string mcpxUri = GetPrefString(env, activity, "mcpxUri");
  const std::string flashUri = GetPrefString(env, activity, "flashUri");
  const std::string hddUri = GetPrefString(env, activity, "hddUri");
  const std::string dvdUri = GetPrefString(env, activity, "dvdUri");

  LogInfoFmt("Prefs mcpxPath=%s", mcpxPath.c_str());
  LogInfoFmt("Prefs flashPath=%s", flashPath.c_str());
  LogInfoFmt("Prefs hddPath=%s", hddPath.c_str());
  LogInfoFmt("Prefs dvdPath=%s", dvdPath.c_str());
  LogInfoFmt("Prefs mcpxUri=%s", mcpxUri.c_str());
  LogInfoFmt("Prefs flashUri=%s", flashUri.c_str());
  LogInfoFmt("Prefs hddUri=%s", hddUri.c_str());
  LogInfoFmt("Prefs dvdUri=%s", dvdUri.c_str());

  if (!mcpxPath.empty() && FileExists(mcpxPath)) {
    out.mcpx = mcpxPath;
  }
  if (out.mcpx.empty() && !mcpxUri.empty()) {
    out.mcpx = base + "/mcpx.bin";
    if (FileExists(out.mcpx)) {
      LogInfo("MCPX ROM already in app storage, skipping copy");
    } else if (CopyUriToPath(env, activity, mcpxUri, out.mcpx)) {
      LogInfo("MCPX ROM synced to app storage");
    } else {
      LogError("Failed to sync MCPX ROM");
    }
  }
  if (chihiroGame) {
    // Beside the media board ROM, which chihiro.c looks for next to the BIOS.
    const std::string chihiroBios = base + "/chihiro_bios.bin";
    if (FileExists(chihiroBios)) {
      out.flash = chihiroBios;
      LogInfo("Chihiro game: the Chihiro BIOS");
    } else {
      LogError("Chihiro game but no Chihiro BIOS installed");
    }
  } else if (!flashPath.empty() && FileExists(flashPath)) {
    out.flash = flashPath;
  }
  if (out.flash.empty() && !chihiroGame && !flashUri.empty()) {
    out.flash = base + "/flash.bin";
    if (FileExists(out.flash)) {
      LogInfo("Flash ROM already in app storage, skipping copy");
    } else if (CopyUriToPath(env, activity, flashUri, out.flash)) {
      LogInfo("Flash ROM synced to app storage");
    } else {
      LogError("Failed to sync flash ROM");
    }
  }
  if (!hddPath.empty() && FileExists(hddPath)) {
    out.hdd = hddPath;
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "HDD from pref: %s  size=%" PRId64, hddPath.c_str(), FileSize(hddPath));
  }
  if (out.hdd.empty() && !hddUri.empty()) {
    out.hdd = base + "/hdd.img";
    if (FileExists(out.hdd)) {
      LogInfo("HDD image already in app storage, skipping copy");
    } else if (CopyUriToPath(env, activity, hddUri, out.hdd)) {
      LogInfo("HDD image synced to app storage");
    } else {
      LogError("Failed to sync HDD image");
      unlink(out.hdd.c_str());
      out.hdd.clear();
    }
  }
  if (!out.hdd.empty()) {
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "HDD resolved: %s  size=%" PRId64, out.hdd.c_str(), FileSize(out.hdd));
    LogQcow2Info(out.hdd);
  }

  if (!dvdPath.empty() && FileExists(dvdPath)) {
    out.dvd = dvdPath;
  }
  if (out.dvd.empty() && !dvdUri.empty()) {
    if (g_dvd_fd >= 0) {
      close(g_dvd_fd);
      g_dvd_fd = -1;
    }
    if (g_dvd_fd_rw >= 0) {
      close(g_dvd_fd_rw);
      g_dvd_fd_rw = -1;
    }
    g_dvd_fd_readonly = true;
    // In Chihiro mode the disc is attached as an IDE disk rather than a
    // CD-ROM, so QEMU may want to write to it. Open a second, writable
    // descriptor for the same fdset when the provider allows it.
    if (chihiroGame) {
      g_dvd_fd_rw = OpenUriAsNativeFd(env, activity, dvdUri, "rw");
      if (g_dvd_fd_rw >= 0) {
        g_dvd_fd_readonly = false;
        LogInfoInt("Chihiro: disc also opened read-write via fd %d",
                   g_dvd_fd_rw);
      } else {
        LogInfo("Chihiro: disc is not writable, drive will be read-only");
      }
    }
    int fd = OpenUriAsNativeFd(env, activity, dvdUri);
    if (fd >= 0) {
      g_dvd_fd = fd;
      out.dvd = "/dev/fdset/0";
      LogInfoInt("DVD image opened via fd %d (zero-copy, fdset)", fd);
    } else {
      LogError("Failed to open DVD URI as fd, falling back to copy");
      std::string copy_dst = base + "/dvd.iso";
      if (CopyUriToPath(env, activity, dvdUri, copy_dst)) {
        out.dvd = copy_dst;
        LogInfo("DVD image synced to app storage (fallback copy)");
      } else {
        LogError("Failed to sync DVD image");
      }
    }
  }

  if (!out.dvd.empty() && !chihiroGame) {
    SetupDvdLaterParts(env, activity, out.dvd, dvdPath, dvdUri);
  }

  out.config_path = base + "/xemu.toml";
  int tbSize = GetPrefInt(env, activity, "tcg_tb_size",
                          IsLowMemoryDevice() ? 128 : 256);
  if (IsLowMemoryDevice() && tbSize > 128) {
    /*
     * Older installs persisted the former 256 MiB default in preferences,
     * so changing only the fallback would never help an upgraded 4 GiB
     * device. A 128 MiB translated-block cache is still ample for Xbox code
     * while returning another 128 MiB of addressable working set to Android.
     */
    __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                        "low-memory device: limiting TCG TB cache from %dMB "
                        "to 128MB", tbSize);
    tbSize = 128;
  }

  DisplaySettings ds;
  ds.surface_scale = GetPrefInt(
      env, activity, "setting_surface_scale",
      GetPrefInt(env, activity, "surface_scale", 1));
  if (ds.surface_scale < 1) ds.surface_scale = 1;
  if (ds.surface_scale > 6) ds.surface_scale = 6;
  ds.vsync = GetPrefBool(
      env, activity, "setting_vsync",
      GetPrefBool(env, activity, "vsync", false));
  ds.unlock_framerate = GetPrefBool(env, activity, "unlock_framerate", true);
  ds.validation_layers = GetPrefBool(env, activity, "validation_layers", false);
  ds.skip_boot_anim = GetPrefBool(env, activity, "setting_skip_boot_anim", true);
  ds.use_dsp = GetPrefBool(env, activity, "setting_use_dsp", false);
  ds.use_dsp_jit = GetPrefBool(env, activity, "setting_use_dsp_jit", true);
  ds.hrtf = GetPrefBool(env, activity, "setting_hrtf",
                         GetPrefBool(env, activity, "hrtf", false));
  ds.cache_shaders = GetPrefBool(env, activity, "setting_cache_shaders", true);
  ds.net_enable = GetPrefBool(env, activity, "setting_network_enable", false);
  StartSystemLink(env, activity, !dvdPath.empty() ? dvdPath : dvdUri, &ds);
  ds.mem_limit_mib = GetPrefInt(env, activity, "setting_system_memory_mib",
                                 GetPrefInt(env, activity, "sys_mem_mib", 64));
  ds.chihiro = chihiroGame;
  {
    std::string ctl = GetPrefString(env, activity, "setting_chihiro_controls");
    ds.chihiro_controls = (ctl == "driving") ? "driving" : "gun";
  }
  ds.chihiro_widescreen = GetPrefBool(env, activity, "setting_chihiro_widescreen", false);
  if (ds.chihiro) {
    ds.mem_limit_mib = 128;  // the baseboard is only wired up on a 128 MiB machine
  }
  {
    std::string thread = GetPrefString(env, activity, "setting_tcg_thread");
    if (thread.empty()) {
      thread = GetPrefString(env, activity, "tcg_thread");
    }
    ds.tcg_thread = thread == "single" ? "single" : "multi";
  }
  {
    std::string drv = GetPrefString(env, activity, "setting_audio_driver");
    if (drv == "dummy") {
      ds.audio_driver = "dummy";
    } else if (drv == "aaudio") {
      ds.audio_driver = "aaudio";
    } else {
      ds.audio_driver = "openslES";
    }
  }

  bool fp_safe = GetPrefBool(env, activity, "fp_safe", true);
  xemu_set_fp_safe(fp_safe);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "FP safe (native arithmetic): %s", fp_safe ? "ON" : "OFF");

  bool fp_jit = GetPrefBool(env, activity, "setting_hard_fpu",
                             GetPrefBool(env, activity, "fp_jit", true));
  ds.fp_jit = fp_jit;
  xemu_set_fp_jit(fp_jit);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "FP JIT (native storage + inline ops): %s", fp_jit ? "ON" : "OFF");

  bool fast_fences = GetPrefBool(env, activity, "fast_fences", false);
  xemu_set_fast_fences(fast_fences);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "fast fences: %s", fast_fences ? "ON" : "OFF");

  bool draw_reorder = GetPrefBool(env, activity, "draw_reorder", false);
  xemu_set_draw_reorder(draw_reorder);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "draw reorder: %s", draw_reorder ? "ON" : "OFF");

  /*
   * Draw merging replays a batch of draws with the first draw's state, and
   * state it does not track (inline vertex attributes, shader constants)
   * made objects flicker darker for a frame or two in many games. hakuX, where
   * it came from, ships it off. Off by default; the key was renamed from
   * "draw_merge" so installs that stored the old "on" default start off.
   */
  bool draw_merge = GetPrefBool(env, activity, "draw_merge_v2", false);
  xemu_set_draw_merge(draw_merge);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "draw merge: %s", draw_merge ? "ON" : "OFF");

  bool bindless_tex = GetPrefBool(env, activity, "bindless_textures", false);
  xemu_set_bindless_textures(bindless_tex);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "bindless textures: %s", bindless_tex ? "ON" : "OFF");

  bool async_compile = GetPrefBool(env, activity, "async_compile", false);
  xemu_set_async_compile(async_compile);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "async compile: %s", async_compile ? "ON" : "OFF");

  bool frame_skip = GetPrefBool(env, activity, "frame_skip", false);
  xemu_set_frame_skip(frame_skip);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "frame skip: %s", frame_skip ? "ON" : "OFF");

  int submit_frames = GetPrefInt(env, activity, "submit_frames",
                                 DefaultSubmitFramesForDevice());
  xemu_set_submit_frames(submit_frames);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "submit frames: %d", submit_frames);

  int tier1_threshold = GetPrefInt(env, activity, "tier1_threshold", 64);
  xemu_set_tier1_threshold(tier1_threshold);
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "tier1 threshold: %d", tier1_threshold);

  std::string rendererPref = GetPrefString(env, activity, "setting_renderer");
  if (rendererPref.empty()) {
    rendererPref = GetPrefString(env, activity, "renderer");
  }
  if (rendererPref == "opengl") {
    ds.renderer = "opengl";
  } else if (rendererPref == "vulkan") {
    ds.renderer = "vulkan";
  }

  std::string filterPref = GetPrefString(env, activity, "setting_filtering");
  if (filterPref.empty()) {
    filterPref = GetPrefString(env, activity, "filtering");
  }
  if (!filterPref.empty()) ds.filtering = filterPref;
  int displayMode = GetPrefInt(env, activity, "setting_display_mode", -1);
  if (displayMode == 1) {
    ds.aspect_ratio = "4:3";
    xemu_android_set_display_mode_setting(1);
  } else if (displayMode == 2) {
    ds.aspect_ratio = "16:9";
    xemu_android_set_display_mode_setting(2);
  } else if (displayMode == 3) {
    ds.aspect_ratio = "auto";
    xemu_android_set_display_mode_setting(3);
  } else if (displayMode == 0) {
    ds.aspect_ratio = "fit";
    xemu_android_set_display_mode_setting(0);
  } else {
    std::string arPref = GetPrefString(env, activity, "aspect_ratio");
    if (!arPref.empty()) {
      ds.aspect_ratio = arPref;
    } else {
      ds.aspect_ratio = "auto";
      xemu_android_set_display_mode_setting(3);
    }
  }

  WriteConfigToml(out.config_path, out.mcpx, out.flash, out.hdd, out.dvd, out.eeprom, tbSize, ds);
  LogInfoFmt("SyncSetupFiles: config %s", out.config_path.c_str());
  LogInfoFmt("Resolved mcpx=%s", out.mcpx.c_str());
  LogInfoFmt("Resolved flash=%s", out.flash.c_str());
  LogInfoFmt("Resolved hdd=%s", out.hdd.c_str());
  LogInfoFmt("Resolved dvd=%s", out.dvd.c_str());
  LogInfoFmt("Resolved eeprom=%s", out.eeprom.c_str());

  out.audio_driver = ds.audio_driver;

  {
    FILE *f = fopen(out.config_path.c_str(), "r");
    if (f) {
      char buf[4096];
      size_t n = fread(buf, 1, sizeof(buf) - 1, f);
      buf[n] = '\0';
      fclose(f);
      __android_log_print(ANDROID_LOG_INFO, "xemu-config",
                          "--- xemu.toml ---\n%s\n--- end ---", buf);
    }
  }
  return out;
}
}

extern "C" int xemu_android_main(int argc, char** argv);
extern "C" void qemu_init(int argc, char** argv);
extern "C" int (*qemu_main)(void);
extern "C" void xemu_android_display_preinit(void);
extern "C" void xemu_android_display_wait_ready(void);
extern "C" void xemu_android_display_loop(void);
extern "C" void xemu_android_set_inline_aio_crash_flag_path(const char* path);

#ifndef XEMU_OPT_THREAD_AFFINITY
#define XEMU_OPT_THREAD_AFFINITY 0
#endif

#if XEMU_OPT_THREAD_AFFINITY
#include <sys/syscall.h>
#include <sys/resource.h>

static void xemu_pin_to_big_cores_cpp(const char *label) {
  int ncpus = sysconf(_SC_NPROCESSORS_CONF);
  if (ncpus <= 0 || ncpus > 64) return;

  unsigned long max_freq = 0;
  unsigned long freqs[64];
  for (int i = 0; i < ncpus; i++) {
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
    FILE *f = fopen(path, "r");
    if (f) {
      if (fscanf(f, "%lu", &freqs[i]) != 1) freqs[i] = 0;
      fclose(f);
    } else {
      freqs[i] = 0;
    }
    if (freqs[i] > max_freq) max_freq = freqs[i];
  }
  if (max_freq == 0) return;

  unsigned long threshold = max_freq * 9 / 10;
  unsigned long mask = 0;
  int big_count = 0;
  for (int i = 0; i < ncpus && i < (int)(sizeof(mask) * 8); i++) {
    if (freqs[i] >= threshold) {
      mask |= (1UL << i);
      big_count++;
    }
  }
  if (big_count > 0 && big_count < ncpus) {
    if (syscall(__NR_sched_setaffinity, 0, sizeof(mask), &mask) == 0) {
      __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                          "%s: pinned to %d big cores (max_freq=%lu)",
                          label, big_count, max_freq);
    }
  }
  setpriority(PRIO_PROCESS, 0, -10);
}
#endif

struct QemuLaunchContext {
  int argc;
  char** argv;
};

static int SDLCALL QemuThreadMain(void* data) {
#if XEMU_OPT_THREAD_AFFINITY
  xemu_pin_to_big_cores_cpp("qemu_cpu_thread");
#endif
  auto* ctx = static_cast<QemuLaunchContext*>(data);
  xemu_android_set_qemu_thread_finished(false);
  LogInfoInt("QemuThreadMain: show_welcome=%d", g_config.general.show_welcome ? 1 : 0);
  LogInfoFmt("QemuThreadMain: bootrom=%s", g_config.sys.files.bootrom_path ? g_config.sys.files.bootrom_path : "(null)");
  LogInfo("QemuThreadMain: starting");
  const int rc = xemu_android_main(ctx->argc, ctx->argv);
  xemu_android_set_qemu_thread_finished(true);
  return rc;
}

#ifndef XEMU_OPT_TB_CACHE_HINTS
#define XEMU_OPT_TB_CACHE_HINTS 1
#endif

#if XEMU_OPT_TB_CACHE_HINTS
extern "C" void tb_cache_save(const char *path, uint32_t game_hash);
extern "C" int  tb_cache_load(const char *path, uint32_t game_hash);
extern "C" uint32_t tb_cache_compute_game_hash(const char *bootrom_path,
                                               const char *flashrom_path);
extern "C" void tb_cache_cleanup(void);

/*
 * Remembered from the load path so the cache can also be written when the app
 * is backgrounded. The save below qemu_main() only runs on a clean return,
 * which on Android effectively never happens -- the user hits Home and the
 * process is killed later -- so without this the file is never written and
 * every launch starts from an empty cache.
 */
static char     g_tb_cache_path[PATH_MAX];
static uint32_t g_tb_cache_hash;

static void xemu_android_save_tb_cache(void)
{
  if (!g_tb_cache_path[0]) {
    return;
  }
  tb_cache_save(g_tb_cache_path, g_tb_cache_hash);
}
#endif

/*
 * Called from the render loop once the VM has actually stopped (see
 * ui/xemu.c). The pause request from JNI is only a flag, so this is the first
 * point at which no vCPU can be translating -- and therefore the first point
 * at which the hint array is quiescent enough to serialise without racing
 * tb_cache_record_hint()'s realloc.
 */
extern "C" void xemu_android_persist_tb_cache(void)
{
#if XEMU_OPT_TB_CACHE_HINTS
  xemu_android_save_tb_cache();
#endif
}

/*
 * Android sends stdout and stderr to /dev/null, which swallowed every
 * fprintf(stderr) diagnostic in the core (the Chihiro board's in particular).
 * Pipe stderr into logcat, a line at a time, under the tag "xemu-stderr".
 */
static void* StderrPumpThread(void* arg) {
  int fd = (int)(intptr_t)arg;
  char buf[1024];
  size_t len = 0;
  for (;;) {
    ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
    if (n <= 0) {
      break;
    }
    len += (size_t)n;
    char* start = buf;
    char* nl;
    while ((nl = (char*)memchr(start, '\n', buf + len - start))) {
      *nl = '\0';
      __android_log_write(ANDROID_LOG_INFO, "xemu-stderr", start);
      start = nl + 1;
    }
    len -= (size_t)(start - buf);
    memmove(buf, start, len);
    if (len == sizeof(buf) - 1) {  // a line longer than the buffer
      buf[len] = '\0';
      __android_log_write(ANDROID_LOG_INFO, "xemu-stderr", buf);
      len = 0;
    }
  }
  return nullptr;
}

static void RedirectStderrToLogcat() {
  static bool done;
  int fds[2];
  if (done || pipe(fds) != 0) {
    return;
  }
  done = true;
  setvbuf(stderr, nullptr, _IOLBF, 0);
  dup2(fds[1], STDERR_FILENO);
  close(fds[1]);
  pthread_t thread;
  if (pthread_create(&thread, nullptr, StderrPumpThread,
                     (void*)(intptr_t)fds[0]) == 0) {
    pthread_detach(thread);
  }
}

extern "C" int xemu_android_main(int argc, char** argv) {
  RedirectStderrToLogcat();
  {
    // `setprop debug.xemu.chihiro_log ffb,jvs` (or "all") turns on the
    // Chihiro board's log categories; it reads them from the environment.
    char spec[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.xemu.chihiro_log", spec) > 0) {
      setenv("XEMU_CHIHIRO_LOG", spec, 1);
    }
  }
  if (!qemu_main) {
    LogError("xemu core not linked; qemu_main missing");
    return 1;
  }
  LogInfo("xemu_android_main: qemu_init");
  auto t_init_start = SDL_GetTicks();
  qemu_init(argc, argv);
  auto t_init_end = SDL_GetTicks();
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "qemu_init took %llu ms",
                      (unsigned long long)(t_init_end - t_init_start));

  /* qemu_init's cleanup_add_fd already closed the original fds */
  g_dvd_fd = -1;
  g_dvd_fd_rw = -1;

#if XEMU_OPT_TB_CACHE_HINTS
  /* Load translation block cache hints for pre-warming */
  const char *storage_load = SDL_GetAndroidInternalStoragePath();

  const char *dump_storage = NULL;
  if (SDL_GetAndroidExternalStorageState() & SDL_ANDROID_EXTERNAL_STORAGE_WRITE) {
    dump_storage = SDL_GetAndroidExternalStoragePath();
  }
  if (!dump_storage || !dump_storage[0]) {
    dump_storage = storage_load;
  }
  if (dump_storage) {
    char dump_dir[PATH_MAX];
    snprintf(dump_dir, sizeof(dump_dir), "%s/rt_dumps", dump_storage);
    nv2a_dbg_set_rt_dump_path(dump_dir);
  }

  /* Load translation block cache hints for pre-warming */
  if (storage_load) {
    char dir_path[PATH_MAX];
    snprintf(dir_path, sizeof(dir_path), "%s/x1box", storage_load);
    mkdir(dir_path, 0755);

    char cache_path[PATH_MAX];
    snprintf(cache_path, sizeof(cache_path), "%s/tb_cache.bin", dir_path);
    uint32_t game_hash = tb_cache_compute_game_hash(
        g_config.sys.files.bootrom_path, g_config.sys.files.flashrom_path);
    /* Fold code-generation-affecting settings into the hash so that a
     * cache saved with different FP modes is automatically rejected. */
    game_hash ^= (xemu_get_fp_safe() ? 0x1u : 0) | (xemu_get_fp_jit() ? 0x2u : 0);
    int nhints = tb_cache_load(cache_path, game_hash);
    __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                        "TB cache: loaded %d hints from %s", nhints, cache_path);

    /* Enable saving on pause (see xemu_android_save_tb_cache). */
    snprintf(g_tb_cache_path, sizeof(g_tb_cache_path), "%s", cache_path);
    g_tb_cache_hash = game_hash;
  }
#endif

  LogInfo("xemu_android_main: qemu_main");
  int rc = qemu_main();
  LogErrorInt("xemu_android_main: qemu_main returned %d", rc);

#if XEMU_OPT_TB_CACHE_HINTS
  /* Save translation block cache hints for next launch (clean-exit path). */
  xemu_android_save_tb_cache();
  tb_cache_cleanup();
#endif

  if (g_dvd_fd >= 0) {
    close(g_dvd_fd);
    g_dvd_fd = -1;
  }
  if (g_dvd_fd_rw >= 0) {
    close(g_dvd_fd_rw);
    g_dvd_fd_rw = -1;
  }
  CloseDvdLaterParts();

  return rc;
}

extern "C" int SDL_main(int argc, char* argv[]) {
  (void)argc;
  (void)argv;

  LogInfo("SDL_main: start");
  SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "aaudio,openslES",
                          SDL_HINT_OVERRIDE);
  SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
  SDL_DisableScreenSaver();

  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "SDL_Init failed: %s", SDL_GetError());
    return 1;
  }
  SDL_SetGamepadEventsEnabled(true);
  LoadGameControllerMappingsFromAssets();

  auto t_sync_start = SDL_GetTicks();
  SetupFiles setup = SyncSetupFiles();
  auto t_sync_end = SDL_GetTicks();
  __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                      "SyncSetupFiles took %llu ms",
                      (unsigned long long)(t_sync_end - t_sync_start));

  // Apply user's audio driver preference (overrides the default set above)
  if (!setup.audio_driver.empty()) {
    std::string hint = setup.audio_driver;
    if (hint == "aaudio") hint = "aaudio,openslES";
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, hint.c_str(), SDL_HINT_OVERRIDE);
    __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                        "audio driver hint: %s", hint.c_str());
  }

  xemu_android_set_inline_aio_crash_flag_path(setup.inline_aio_flag_path.empty()
                                                   ? nullptr
                                                   : setup.inline_aio_flag_path.c_str());

  /* Order matters: analyse the old marker before overwriting it. */
  ReportPreviousSession(setup.session_marker_path,
                        setup.last_session_report_path);
  xemu_android_session_begin(setup.session_marker_path.empty()
                                 ? nullptr
                                 : setup.session_marker_path.c_str());

  if (!SDL_getenv("XEMU_ANDROID_INLINE_AIO")) {
    const bool use_inline_aio =
        ShouldEnableInlineAioWorkaround(setup.inline_aio_flag_path);
    setenv("XEMU_ANDROID_INLINE_AIO", use_inline_aio ? "1" : "0", 1);
    LogInfoFmt("XEMU_ANDROID_INLINE_AIO=%s", use_inline_aio ? "1" : "0");
  }

  if (!setup.config_path.empty()) {
    LogInfo("SDL_main: loading config");
    xemu_settings_set_path(setup.config_path.c_str());
    if (!xemu_settings_load()) {
      const char* err = xemu_settings_get_error_message();
      if (!err) {
        err = "Failed to load config file";
      }
      LogError(err);
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
                               "Failed to load xemu config file",
                               err,
                               nullptr);
      SDL_Quit();
      return 1;
    }
    LogInfo("SDL_main: config loaded");
    LogInfoInt("Config show_welcome=%d", g_config.general.show_welcome ? 1 : 0);
    LogInfoFmt("Config bootrom=%s", g_config.sys.files.bootrom_path ? g_config.sys.files.bootrom_path : "(null)");
    LogInfoFmt("Config flashrom=%s", g_config.sys.files.flashrom_path ? g_config.sys.files.flashrom_path : "(null)");
    LogInfoFmt("Config hdd=%s", g_config.sys.files.hdd_path ? g_config.sys.files.hdd_path : "(null)");
    LogInfoFmt("Config dvd=%s", g_config.sys.files.dvd_path ? g_config.sys.files.dvd_path : "(null)");
    LogInfoFmt("Config eeprom=%s", g_config.sys.files.eeprom_path ? g_config.sys.files.eeprom_path : "(null)");

    // Ensure config strings are non-null and aligned with Android setup paths.
    if (!setup.mcpx.empty()) {
      xemu_settings_set_string(&g_config.sys.files.bootrom_path, setup.mcpx.c_str());
    } else if (!g_config.sys.files.bootrom_path) {
      xemu_settings_set_string(&g_config.sys.files.bootrom_path, "");
    }
    if (!setup.flash.empty()) {
      xemu_settings_set_string(&g_config.sys.files.flashrom_path, setup.flash.c_str());
    } else if (!g_config.sys.files.flashrom_path) {
      xemu_settings_set_string(&g_config.sys.files.flashrom_path, "");
    }
    if (!setup.hdd.empty()) {
      xemu_settings_set_string(&g_config.sys.files.hdd_path, setup.hdd.c_str());
    } else if (!g_config.sys.files.hdd_path) {
      xemu_settings_set_string(&g_config.sys.files.hdd_path, "");
    }
    if (!setup.dvd.empty()) {
      xemu_settings_set_string(&g_config.sys.files.dvd_path, setup.dvd.c_str());
    } else {
      xemu_settings_set_string(&g_config.sys.files.dvd_path, "");
    }
    if (!setup.eeprom.empty()) {
      xemu_settings_set_string(&g_config.sys.files.eeprom_path, setup.eeprom.c_str());
    } else if (!g_config.sys.files.eeprom_path) {
      xemu_settings_set_string(&g_config.sys.files.eeprom_path, "");
    }
    g_config.general.show_welcome = false;

    // Apply the early renderer selection from activity prefs/runtime overrides.
    {
      const char *renderer_pref = SDL_getenv("XEMU_RENDERER");
      if (renderer_pref && strcmp(renderer_pref, "opengl") == 0) {
        g_config.display.renderer = CONFIG_DISPLAY_RENDERER_OPENGL;
        LogInfo("Renderer override: OpenGL ES");
      } else if (renderer_pref && strcmp(renderer_pref, "vulkan") == 0) {
        g_config.display.renderer = CONFIG_DISPLAY_RENDERER_VULKAN;
        LogInfo("Renderer override: Vulkan");
      }
    }

    LogInfoInt("Config final show_welcome=%d", g_config.general.show_welcome ? 1 : 0);
    LogInfoInt("Config final skip_boot_anim=%d", g_config.general.skip_boot_anim ? 1 : 0);
    LogInfoInt("Config final cache_shaders=%d", g_config.perf.cache_shaders ? 1 : 0);
    LogInfoInt("Config final fp_jit=%d", g_config.perf.fp_jit ? 1 : 0);
    LogInfoInt("Config final renderer=%d", (int)g_config.display.renderer);
    LogInfoFmt("Config final bootrom=%s", g_config.sys.files.bootrom_path ? g_config.sys.files.bootrom_path : "(null)");
    LogInfoFmt("Config final flashrom=%s", g_config.sys.files.flashrom_path ? g_config.sys.files.flashrom_path : "(null)");
    LogInfoFmt("Config final hdd=%s", g_config.sys.files.hdd_path ? g_config.sys.files.hdd_path : "(null)");
    LogInfoFmt("Config final dvd=%s", g_config.sys.files.dvd_path ? g_config.sys.files.dvd_path : "(null)");
    LogInfoFmt("Config final eeprom=%s", g_config.sys.files.eeprom_path ? g_config.sys.files.eeprom_path : "(null)");

    std::vector<std::string> arg_storage;
    arg_storage.emplace_back("xemu");
    if (IsTcgTuningEnabled()) {
      const char* tcg_thread = GetTcgThreadFromEnv();
      int tcg_tb_size = GetTcgTbSizeFromEnv();
      char accel_opts[64];
      snprintf(accel_opts, sizeof(accel_opts), "tcg,thread=%s,tb-size=%d",
               tcg_thread, tcg_tb_size);
      arg_storage.emplace_back("-accel");
      arg_storage.emplace_back(accel_opts);
      LogInfoFmt("SDL_main: using accel %s", accel_opts);
    } else {
      LogInfo("SDL_main: TCG tuning disabled");
    }

    for (int dvd_fd : { g_dvd_fd, g_dvd_fd_rw }) {
      if (dvd_fd < 0) {
        continue;
      }
      int flags = fcntl(dvd_fd, F_GETFD);
      if (flags != -1 && (flags & FD_CLOEXEC)) {
        fcntl(dvd_fd, F_SETFD, flags & ~FD_CLOEXEC);
      }
      char add_fd_arg[64];
      snprintf(add_fd_arg, sizeof(add_fd_arg), "fd=%d,set=0", dvd_fd);
      arg_storage.emplace_back("-add-fd");
      arg_storage.emplace_back(add_fd_arg);
      LogInfoInt("SDL_main: passing DVD fd %d via -add-fd", dvd_fd);
    }

    std::vector<char*> xemu_argv;
    xemu_argv.reserve(arg_storage.size() + 1);
    for (auto& arg : arg_storage) {
      xemu_argv.push_back(const_cast<char*>(arg.c_str()));
    }
    xemu_argv.push_back(nullptr);
    LogInfo("SDL_main: launching xemu core");
    xemu_android_display_preinit();

    QemuLaunchContext launch_ctx{
      static_cast<int>(arg_storage.size()),
      xemu_argv.data(),
    };
    SDL_Thread* qemu_thread = SDL_CreateThread(QemuThreadMain, "qemu_main", &launch_ctx);
    if (!qemu_thread) {
      LogErrorFmt("Failed to start xemu thread: %s", SDL_GetError());
      return 1;
    }
    LogInfo("SDL_main: qemu thread started");
    xemu_android_set_qemu_thread_finished(false);
    xemu_android_display_wait_ready();
    LogInfo("SDL_main: display ready, entering render loop");
    xemu_android_display_loop();

    LogInfo("SDL_main: display loop exited, waiting for QEMU thread");
    int qemu_rc = 0;
    SDL_WaitThread(qemu_thread, &qemu_rc);
    LogInfoInt("SDL_main: QEMU thread exited with %d", qemu_rc);

    /* Always terminate the process on exit. Returning from SDL_main and
     * letting the JVM/SDL lifecycle tear down in-process is racy on Android:
     * window focus / surface callbacks can fire after SDL's event-queue
     * mutex has been destroyed, which aborts with
     * "pthread_mutex_lock called on a destroyed mutex". For the
     * "return to game library" path, MainActivity launches
     * GameLibraryActivity in a new task *before* calling into native, so
     * Android respawns the library UI once this process dies. */
    (void)g_return_to_library_on_exit.exchange(false);
    /* Reached the end under our own power -- clear the marker so the next
     * launch does not report this as an abnormal termination. */
    xemu_android_session_end();
    LogInfo("SDL_main: QEMU cleanup complete, terminating process");
    _exit(qemu_rc);
  }

  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

  SDL_Window* window = SDL_CreateWindow(
    "xemu (Android bootstrap)",
    1280,
    720,
    SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE
  );

  if (!window) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "SDL_CreateWindow failed: %s", SDL_GetError());
    SDL_Quit();
    return 1;
  }

  SDL_GLContext gl = SDL_GL_CreateContext(window);
  if (!gl) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "SDL_GL_CreateContext failed: %s", SDL_GetError());
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
  }

  SDL_GL_MakeCurrent(window, gl);
  SDL_GL_SetSwapInterval(1);

  LogInfo("xemu Android bootstrap running (core not wired yet)");

  bool running = true;
  while (running) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
      if (ev.type == SDL_EVENT_QUIT) {
        running = false;
      } else if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_AC_BACK) {
        running = false;
      }
    }

    int w = 0;
    int h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;

    glViewport(0, 0, w, h);
    glClearColor(0.05f, 0.07f, 0.09f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    SDL_GL_SwapWindow(window);
  }

  SDL_GL_DestroyContext(gl);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return 0;
}

/*
 * Light gun pointer, fed from the on-screen controller view.
 *
 * The overlay consumes every touch so that it can drive the pads, which means
 * SDL never sees a pointer and SDL_GetMouseState() -- what the desktop light
 * gun reads -- stays at the origin with no buttons down. Touches that miss a
 * control are forwarded here instead, in normalised view coordinates, and
 * xemu_android_lightgun_get() hands them to the JVS/XID gun code.
 */
static float g_lightgun_x = 0.0f;
static float g_lightgun_y = 0.0f;
static bool g_lightgun_down = false;
static bool g_lightgun_active = false;

extern "C" bool xemu_android_lightgun_get(float *x, float *y, bool *down)
{
  if (!g_lightgun_active) {
    return false;
  }
  *x = g_lightgun_x;
  *y = g_lightgun_y;
  *down = g_lightgun_down;
  return true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeSetLightGun(JNIEnv *, jobject,
                                                        jfloat x, jfloat y,
                                                        jboolean down)
{
  g_lightgun_x = x;
  g_lightgun_y = y;
  g_lightgun_down = (down == JNI_TRUE);
  g_lightgun_active = true;
}

/*
 * Physical controller remap, edited in the in-game menu (ControllerRemap.kt).
 *
 * One slot per Xbox input: 0..13 are the gp.buttons bits (A B X Y, D-pad
 * left/up/right/down, Back, Start, White, Black, LS, RS), 14 is LT and 15 is
 * RT. Each holds the SDL source driving it: an SDL_GamepadButton, 100/101 for
 * the left/right trigger axis, or -1 for unbound. xemu-input.c reads it while
 * building each pad's state, so the table only has to be self-consistent per
 * read, not swapped atomically.
 */
#define XEMU_ANDROID_REMAP_SLOTS 16
static std::atomic<int> g_remap[XEMU_ANDROID_REMAP_SLOTS];
static std::atomic<bool> g_remap_active{false};

extern "C" bool xemu_android_remap_get(int *out)
{
  if (!g_remap_active.load(std::memory_order_acquire)) {
    return false;
  }
  for (int i = 0; i < XEMU_ANDROID_REMAP_SLOTS; i++) {
    out[i] = g_remap[i].load(std::memory_order_relaxed);
  }
  return true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeSetControllerRemap(JNIEnv *env, jobject,
                                                               jintArray table)
{
  if (!table || env->GetArrayLength(table) != XEMU_ANDROID_REMAP_SLOTS) {
    g_remap_active.store(false, std::memory_order_release);
    return;
  }
  jint values[XEMU_ANDROID_REMAP_SLOTS];
  env->GetIntArrayRegion(table, 0, XEMU_ANDROID_REMAP_SLOTS, values);
  for (int i = 0; i < XEMU_ANDROID_REMAP_SLOTS; i++) {
    g_remap[i].store(values[i], std::memory_order_relaxed);
  }
  g_remap_active.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeGetFps(JNIEnv *, jobject)
{
    return static_cast<jint>(g_nv2a_stats.increment_fps);
}

// Next System Link event for the UI as (event << 32) | arg, or 0 when none.
extern "C" JNIEXPORT jlong JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativePollLanEvent(JNIEnv *, jobject)
{
    xemu_lan::Event event;
    int arg = 0;
    if (!xemu_lan::PollEvent(&event, &arg)) return 0;
    return (static_cast<jlong>(event) << 32) | static_cast<uint32_t>(arg);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeGetFramePacing(JNIEnv *env, jobject)
{
    char buf[256];
    nv2a_profile_get_pacing_str(buf, sizeof(buf));
    return env->NewStringUTF(buf);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeGetShaderStats(JNIEnv *env, jobject)
{
    char buf[256];
    nv2a_profile_get_shader_stats_str(buf, sizeof(buf));
    return env->NewStringUTF(buf);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeCaptureFrame(JNIEnv *, jobject)
{
#ifdef CONFIG_RENDERDOC
    if (nv2a_dbg_renderdoc_available()) {
        nv2a_dbg_renderdoc_capture_frames(1, false);
        return JNI_TRUE;
    }
#endif
    return JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeDumpDiagFrames(JNIEnv *, jobject, jint numFrames)
{
    nv2a_dbg_trigger_diag_frames((int)numFrames);
}

extern "C" char g_vulkan_driver_info[256];

extern "C" JNIEXPORT jstring JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeGetDriverInfo(JNIEnv *env, jobject)
{
    return env->NewStringUTF(g_vulkan_driver_info);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetFpSafe(JNIEnv *, jobject)
{
    return xemu_get_fp_safe() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetFpSafe(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_fp_safe(enable == JNI_TRUE);
    const char *storage = SDL_GetAndroidInternalStoragePath();
    if (storage) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/x1box/tb_cache.bin", storage);
        remove(path);
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetFastFences(JNIEnv *, jobject)
{
    return xemu_get_fast_fences() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetFastFences(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_fast_fences(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetDrawReorder(JNIEnv *, jobject)
{
    return xemu_get_draw_reorder() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetDrawReorder(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_draw_reorder(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetDrawMerge(JNIEnv *, jobject)
{
    return xemu_get_draw_merge() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetDrawMerge(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_draw_merge(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetBindlessTextures(JNIEnv *, jobject)
{
    return xemu_get_bindless_textures() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetBindlessTextures(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_bindless_textures(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetAsyncCompile(JNIEnv *, jobject)
{
    return xemu_get_async_compile() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetAsyncCompile(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_async_compile(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetFrameSkip(JNIEnv *, jobject)
{
    return xemu_get_frame_skip() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetFrameSkip(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_frame_skip(enable == JNI_TRUE);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetSubmitFrames(JNIEnv *, jobject)
{
    return static_cast<jint>(xemu_get_submit_frames());
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetSubmitFrames(JNIEnv *, jobject, jint count)
{
    xemu_set_submit_frames(static_cast<int>(count));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetTier1Threshold(JNIEnv *, jobject)
{
    return static_cast<jint>(xemu_get_tier1_threshold());
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetTier1Threshold(JNIEnv *, jobject, jint value)
{
    xemu_set_tier1_threshold(static_cast<int>(value));
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeGetFpJit(JNIEnv *, jobject)
{
    return xemu_get_fp_jit() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_SettingsActivity_nativeSetFpJit(JNIEnv *, jobject, jboolean enable)
{
    xemu_set_fp_jit(enable == JNI_TRUE);
    const char *storage = SDL_GetAndroidInternalStoragePath();
    if (storage) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/x1box/tb_cache.bin", storage);
        remove(path);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativePauseEmulation(JNIEnv *, jobject)
{
    xemu_android_pause_emulation();
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeResumeEmulation(JNIEnv *, jobject)
{
    xemu_android_resume_emulation();
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeSetReturnToLibraryOnExit(
    JNIEnv *, jobject, jboolean enable)
{
    g_return_to_library_on_exit.store(enable == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_MainActivity_nativeExitEmulation(JNIEnv *, jobject)
{
    xemu_android_request_exit();
}

#ifdef CONFIG_VULKAN
extern "C" JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_GpuDriverHelper_nativeSupportsCustomDriverLoading(JNIEnv *, jclass)
{
    return access("/dev/kgsl-3d0", F_OK) == 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_GpuDriverHelper_nativeInitializeDriver(
    JNIEnv *env, jclass,
    jstring hookLibDir, jstring customDriverDir,
    jstring customDriverName)
{
    const char *hook_dir = hookLibDir ? env->GetStringUTFChars(hookLibDir, nullptr) : nullptr;
    const char *driver_dir = customDriverDir ? env->GetStringUTFChars(customDriverDir, nullptr) : nullptr;
    const char *driver_name = customDriverName ? env->GetStringUTFChars(customDriverName, nullptr) : nullptr;

    void *handle = nullptr;
    g_vulkan_custom_driver_zip_loaded = false;

    if (driver_name && driver_name[0] != '\0') {
        __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                            "Loading custom Vulkan driver: %s from %s",
                            driver_name, driver_dir ? driver_dir : "(null)");
        handle = adrenotools_open_libvulkan(
            RTLD_NOW,
            ADRENOTOOLS_DRIVER_CUSTOM,
            nullptr,
            hook_dir,
            driver_dir,
            driver_name,
            nullptr,
            nullptr);

        if (handle) {
            g_custom_vulkan_library = handle;
            g_vulkan_custom_driver_zip_loaded = true;
            __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                                "Custom Vulkan driver loaded successfully via adrenotools");
        } else {
            __android_log_print(ANDROID_LOG_WARN, "xemu-android",
                                "adrenotools failed to load custom driver, will fall back to system default");
        }
    } else {
        /*
         * No Turnip/custom ZIP: still dlopen libvulkan through adrenotools with
         * featureFlags=0 (stock driver). That matches the volk dispatch path used
         * when a custom .so is loaded and applies adrenotools hooks from
         * nativeLibraryDir — avoiding OEM-specific quirks from mixing linker-
         * resolved Vulkan symbols with this code path.
         */
        if (hook_dir && hook_dir[0] != '\0') {
            handle = adrenotools_open_libvulkan(
                RTLD_NOW,
                0,
                (driver_dir && driver_dir[0] != '\0') ? driver_dir : nullptr,
                hook_dir,
                nullptr,
                nullptr,
                nullptr,
                nullptr);
        }
        if (handle) {
            g_custom_vulkan_library = handle;
            __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                                "System Vulkan driver opened via adrenotools (hooked dispatch)");
        } else {
            __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                                "Vulkan: default linkage (adrenotools system open not used)");
        }
    }

    if (driver_name) env->ReleaseStringUTFChars(customDriverName, driver_name);
    if (driver_dir) env->ReleaseStringUTFChars(customDriverDir, driver_dir);
    if (hook_dir) env->ReleaseStringUTFChars(hookLibDir, hook_dir);
}
#endif

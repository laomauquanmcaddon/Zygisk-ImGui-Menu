#include <cstring>
#include <string.h>
#include <time.h>
#include <cstdio>
#include <unistd.h>
#include <sys/system_properties.h>
#include <dlfcn.h>
#include <cstdlib>
#include <cinttypes>
#include <string>
#include <vector>
#include <sstream>
#include <fstream>
#include <atomic>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include "imgui.h"
#include "imgui_internal.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_android.h"
#include "KittyMemory/KittyMemory.h"
#include "KittyMemory/MemoryPatch.h"
#include "KittyMemory/KittyScanner.h"
#include "KittyMemory/KittyUtils.h"
#include "Includes/Dobby/dobby.h"
#include "Include/Unity.h"
#include "Misc.h"
#include "hook.h"
#include "Include/Roboto-Regular.h"
#include <iostream>
#include <chrono>
#include "Include/Quaternion.h"
#include "Rect.h"
#include <fstream>
#include <limits>

// =====================================================================
//  TARGET APP(S)
//
//  The old template hardcoded exactly one package here
//  ("com.vng.pubgmobile"), so on ANY other app the module silently did
//  nothing — the #1 reason for "menu không hiện trên ứng dụng".
//
//  Now: comma-separated list below (compiled in) PLUS an optional
//  on-device config file that overrides the list without rebuilding:
//      /data/local/tmp/zycheats_packages.txt
//      <app_data_dir>/zycheats_packages.txt
//  Format: one package per line, '#' comments allowed, or a single "*"
//  line to inject into (almost) every app for testing the overlay.
//  Example (root shell):
//      printf 'com.your.game\n' | su -c 'cat > /data/local/tmp/zycheats_packages.txt'
//
//  Keep "com.vng.pubgmobile" (original target) and
//  "com.scopely.stumbleguys" (game of the example offsets in
//  functions.h) here, and add your game's package.
// =====================================================================
#define TARGET_PACKAGES "com.vng.pubgmobile,com.scopely.stumbleguys"

int glHeight, glWidth;
int enable_hack = 0;
char *game_data_dir = NULL;
char g_detectedPackage[256] = {0};
volatile int g_imguiReady = 0;
volatile int g_exampleIl2CppEnabled = 0;
pthread_mutex_t g_renderMutex = PTHREAD_MUTEX_INITIALIZER;
volatile int g_glFramesDrawn = 0;
volatile int g_vkFramesDrawn = 0;
volatile int g_glDisabled = 0;

// Defined in hook.cpp further below (needs menu.h + vulkan_menu.h first);
// declared here so tryInstallEGLHook() above those includes can use them.
EGLBoolean (*old_eglSwapBuffers)(EGLDisplay dpy, EGLSurface surface);
EGLBoolean hook_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

namespace {
std::atomic<int> g_renderMode{0};

std::string trimCopy(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> loadCompiledTargets() {
    std::vector<std::string> out;
    std::string all = TARGET_PACKAGES;
    std::stringstream ss(all);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trimCopy(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

// Returns true + fills `out` if a readable config file with >=1 entry exists.
bool loadTargetsFromFile(const std::string &path, std::vector<std::string> &out) {
    std::ifstream f(path);
    if (!f) return false;
    out.clear();
    std::string line;
    while (std::getline(f, line)) {
        line = trimCopy(line);
        if (line.empty() || line[0] == '#') continue;
        out.push_back(line);
    }
    return !out.empty();
}

bool isSystemPackageToSkip(const std::string &pkg) {
    // Guard rails for the "*" wildcard only.
    return pkg == "android" || pkg == "com.android.systemui" ||
           pkg.rfind("com.miui.", 0) == 0 || pkg.rfind("com.xiaomi.", 0) == 0 ||
           pkg.rfind("com.android.", 0) == 0;
}
} // namespace

bool claimRenderMode(int mode) {
    int expected = 0;
    return g_renderMode.compare_exchange_strong(expected, mode);
}
int currentRenderMode() { return g_renderMode.load(); }
void setRenderMode(int mode) { g_renderMode.store(mode); }

bool isTargetPackage(const char *pkg) {
    if (!pkg || !pkg[0])
        return false;
    // Strip ":process" suffix (nice_name of a child process).
    std::string name(pkg);
    size_t colon = name.find(':');
    if (colon != std::string::npos)
        name = name.substr(0, colon);

    static std::vector<std::string> targets;
    static bool targetsLoaded = false;
    if (!targetsLoaded) {
        targetsLoaded = true;
        std::vector<std::string> fromFile;
        if (loadTargetsFromFile("/data/local/tmp/zycheats_packages.txt", fromFile) ||
            (game_data_dir && loadTargetsFromFile(std::string(game_data_dir) + "/zycheats_packages.txt", fromFile))) {
            targets = fromFile;
            LOGI("zyCheats: target list loaded from config file (%zu entries)", targets.size());
        } else {
            targets = loadCompiledTargets();
            LOGI("zyCheats: target list (compiled-in, %zu entries)", targets.size());
        }
    }
    bool wildcard = false;
    for (const auto &t : targets) {
        if (t == "*") wildcard = true;
        if (t == name) {
            std::strncpy(g_detectedPackage, name.c_str(), sizeof(g_detectedPackage) - 1);
            g_detectedPackage[sizeof(g_detectedPackage) - 1] = '\0';
            LOGI("zyCheats: ► target app: %s (wildcard=%d)", name.c_str(), (int)wildcard);
            return true;
        }
    }
    if (wildcard && !isSystemPackageToSkip(name)) {
        std::strncpy(g_detectedPackage, name.c_str(), sizeof(g_detectedPackage) - 1);
        g_detectedPackage[sizeof(g_detectedPackage) - 1] = '\0';
        LOGI("zyCheats: ► target app (wildcard): %s", name.c_str());
        return true;
    }
    LOGD("zyCheats: skip app: %s", name.c_str());
    return false;
}

int isGame(JNIEnv *env, jstring appDataDir)
{
    if (!env || !appDataDir)
        return 0;
    const char *app_data_dir = env->GetStringUTFChars(appDataDir, nullptr);
    if (!app_data_dir)
        return 0;
    // Remember our own data dir first: isTargetPackage() may read the
    // optional config file from inside it.
    if (!game_data_dir) {
        game_data_dir = strdup(app_data_dir);
    }
    char package_name[256];
    package_name[0] = '\0';
    int user = 0;
    bool parsed = (sscanf(app_data_dir, "/data/%*[^/]/%d/%255s", &user, package_name) == 2) ||
                  (sscanf(app_data_dir, "/data/%*[^/]/%255s", package_name) == 1);
    int result = 0;
    if (!parsed) {
        LOGW("zyCheats: can't parse app_data_dir: %s", app_data_dir);
    } else {
        result = isTargetPackage(package_name) ? 1 : 0;
    }
    env->ReleaseStringUTFChars(appDataDir, app_data_dir); // old code leaked this on the parse-fail path
    return result;
}

// ------------------------------------------------------------ input hooks
// Old code used the 32-bit path "/system/lib/libinput.so" (does not exist
// for 64-bit processes on Android 13) and a single symbol. Try lib64 first,
// several manglings, and fall back to the public NDK AInputQueue API.
HOOKAF(void, Input, void *thiz, void *ex_ab, void *ex_ac)
{
    origInput(thiz, ex_ab, ex_ac);
    if (g_imguiReady && thiz)
        ImGui_ImplAndroid_HandleInputEvent((AInputEvent *)thiz);
    return;
}

HOOKAF(int32_t, Consume, void *thiz, void *arg1, bool arg2, long arg3, uint32_t *arg4, AInputEvent **input_event)
{
    auto result = origConsume(thiz, arg1, arg2, arg3, arg4, input_event);
    // FIX: check the pointer itself before dereferencing it.
    if (result != 0 || !input_event || *input_event == nullptr)
        return result;
    if (g_imguiReady)
        ImGui_ImplAndroid_HandleInputEvent(*input_event);
    return result;
}

static int32_t (*origAInputQueueGetEvent)(void *queue, AInputEvent **outEvent) = nullptr;
static int32_t myAInputQueueGetEvent(void *queue, AInputEvent **outEvent) {
    int32_t result = origAInputQueueGetEvent(queue, outEvent);
    if (result == 0 && outEvent && *outEvent && g_imguiReady)
        ImGui_ImplAndroid_HandleInputEvent(*outEvent);
    return result;
}

static void *resolveInLib(const char *path, const char *sym) {
    void *p = nullptr;
    if (path) {
        p = DobbySymbolResolver(path, sym);
        if (p) return p;
        void *h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            p = dlsym(h, sym);
            if (p) return p;
        }
    }
    p = dlsym(RTLD_DEFAULT, sym);
    return p;
}

static bool g_inputHookDone = false;
static bool tryInstallInputHooks() {
    if (g_inputHookDone)
        return true;
    static const char *paths[] = {"/system/lib64/libinput.so", "libinput.so", "/system/lib/libinput.so"};
    static const char *consumeSyms[] = {
        // Android 10–13 InputConsumer::consume(factory, bool, nsecs_t, uint32_t*, InputEvent**)
        "_ZN7android13InputConsumer7consumeEPNS_26InputEventFactoryInterfaceEblPjPPNS_10InputEventE",
        "_ZN7android13InputConsumer7consumeEPNS_26InputEventFactoryInterfaceEbmPjPPNS_10InputEventE",
    };
    static const char *initMotionSyms[] = {
        // InputConsumer::initializeMotionEvent(MotionEvent*, InputMessage const*)
        "_ZN7android13InputConsumer21initializeMotionEventEPNS_10MotionEventEPKNS_12InputMessageE",
    };
    for (const char *path : paths) {
        for (const char *sym : consumeSyms) {
            void *addr = resolveInLib(path, sym);
            if (addr && DobbyHook(addr, (void *)myConsume, (void **)&origConsume) == 0) {
                LOGI("Input hook: InputConsumer::consume via %s @ %p", path, addr);
                g_inputHookDone = true;
                return true;
            }
        }
        for (const char *sym : initMotionSyms) {
            void *addr = resolveInLib(path, sym);
            if (addr && DobbyHook(addr, (void *)myInput, (void **)&origInput) == 0) {
                LOGI("Input hook: initializeMotionEvent via %s @ %p", path, addr);
                g_inputHookDone = true;
                return true;
            }
        }
    }
    // Last resort: public NDK API (works for games reading AInputQueue
    // directly; harmless — simply never fires — for Java-input games).
    void *addr = dlsym(RTLD_DEFAULT, "AInputQueue_getEvent");
    if (addr && DobbyHook(addr, (void *)myAInputQueueGetEvent, (void **)&origAInputQueueGetEvent) == 0) {
        LOGW("Input hook: libinput symbols not found on this Android build; "
             "fell back to NDK AInputQueue_getEvent @ %p (menu shows, touch may not work in Java-input games)", addr);
        g_inputHookDone = true;
        return true;
    }
    LOGD("Input hook: symbols not resolved yet, will retry");
    return false;
}

// ------------------------------------------------------------ EGL hook
static bool g_eglHookDone = false;
static bool tryInstallEGLHook() {
    if (g_eglHookDone)
        return true;
    // FIX: eglSwapBuffers lives in libEGL.so. The old code did
    // dlopen("libunity.so") + dlsym("eglSwapBuffers") with no NULL checks:
    // on non-Unity games (and many Unity ones) that is NULL -> DobbyHook(NULL)
    // -> nothing hooked -> menu never drawn.
    void *sym = nullptr;
    const char *from = nullptr;
    void *h = dlopen("libEGL.so", RTLD_NOW | RTLD_GLOBAL);
    if (h) { sym = dlsym(h, "eglSwapBuffers"); from = "libEGL.so"; }
    if (!sym) { sym = resolveInLib("/system/lib64/libEGL.so", "eglSwapBuffers"); from = "/system/lib64/libEGL.so"; }
    if (!sym) { sym = dlsym(RTLD_DEFAULT, "eglSwapBuffers"); from = "RTLD_DEFAULT"; }
    if (!sym) {
        void *uh = dlopen("libunity.so", RTLD_LAZY);
        if (uh) { sym = dlsym(uh, "eglSwapBuffers"); from = "libunity.so (fallback)"; }
    }
    if (!sym) {
        LOGD("EGL: eglSwapBuffers not resolved yet, will retry");
        return false;
    }
    if (DobbyHook(sym, (void *)hook_eglSwapBuffers, (void **)&old_eglSwapBuffers) != 0) {
        LOGE("EGL: DobbyHook(eglSwapBuffers @ %p) failed", sym);
        return false;
    }
    LOGI("EGL hook: eglSwapBuffers @ %p via %s", sym, from);
    g_eglHookDone = true;
    return true;
}

#include "functions.h"
#include "menu.h"
#include "vulkan_menu.h"

// ------------------------------------------------------------ EGL present
// Defined here (not in menu.h) so it can tear down the Vulkan backend when
// an early Vulkan claim turns out to be a splash surface, and vice versa in
// vulkan_menu.h. Early claims (< ~120 frames) are treated as splash/HWUI
// false starts and can be stolen by the other renderer; after that the
// first renderer owns the single ImGui context for good.
EGLBoolean hook_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (g_glDisabled || g_glBackendFailed ||
        dpy == EGL_NO_DISPLAY || surface == EGL_NO_SURFACE) {
        return old_eglSwapBuffers(dpy, surface);
    }
    int mode = currentRenderMode();
    if (mode == 2) {
        if (g_vkFramesDrawn > 120) {
            return old_eglSwapBuffers(dpy, surface);
        }
        LOGW("EGL: stealing render mode back from early Vulkan claim "
             "(vk frames=%d), tearing Vulkan overlay down", g_vkFramesDrawn);
        pthread_mutex_lock(&g_renderMutex);
        pthread_mutex_lock(&g_vkMutex);
        CleanupVulkanLocked();
        g_vkFailed = true;
        g_vkFramesDrawn = 0;
        setRenderMode(0);
        pthread_mutex_unlock(&g_vkMutex);
        pthread_mutex_unlock(&g_renderMutex);
        mode = 0;
    }
    if (mode == 0 && !claimRenderMode(1) && currentRenderMode() != 1) {
        return old_eglSwapBuffers(dpy, surface);
    }

    pthread_mutex_lock(&g_renderMutex);
    int w = 0, h = 0;
    eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
    // First surface(s) (splash, pbuffer) can be 0-sized: skip drawing instead
    // of baking a 0x0 DisplaySize into ImGui (the old code did exactly that,
    // which made the menu permanently invisible).
    if (w <= 0 || h <= 0) {
        pthread_mutex_unlock(&g_renderMutex);
        return old_eglSwapBuffers(dpy, surface);
    }
    glWidth = w;
    glHeight = h;

    EGLContext ctx = eglGetCurrentContext();
    if (g_imguiReady && ctx != EGL_NO_CONTEXT && ctx != g_glContext) {
        LOGW("EGL context changed (%p -> %p), recreating ImGui GL backend",
             (void *)g_glContext, (void *)ctx);
        ImGui_ImplOpenGL3_Shutdown();
        TeardownCommonImgui();
    }

    if (!g_imguiReady) {
        if (!SetupCommonImgui() || !ImGui_ImplOpenGL3_Init("#version 300 es")) {
            LOGE("ImGui OpenGL setup failed (GL version: %s)",
                 (const char *)glGetString(GL_VERSION));
            TeardownCommonImgui();
            g_glBackendFailed = true;
            pthread_mutex_unlock(&g_renderMutex);
            return old_eglSwapBuffers(dpy, surface);
        }
        g_glContext = ctx;
        g_imguiReady = 1;
        LOGI("ImGui (OpenGL ES) ready: %dx%d ctx=%p", w, h, (void *)ctx);
    }

    ImGuiIO &io = GetIO();
    NewFrameCommon(w, h);
    ImGui_ImplOpenGL3_NewFrame();
    NewFrame();
    DrawMenu();
    EndFrame();
    Render();
    glViewport(0, 0, (int)(io.DisplaySize.x * io.DisplayFramebufferScale.x),
               (int)(io.DisplaySize.y * io.DisplayFramebufferScale.y));
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    g_glFramesDrawn++;
    pthread_mutex_unlock(&g_renderMutex);
    return old_eglSwapBuffers(dpy, surface);
}

// ------------------------------------------------------------ threads
// Graphics + input: installed IMMEDIATELY, independent of the game engine.
// (The old hack_thread waited for libil2cpp.so first, so on UE4/Mono/native
// games the graphics hook was never installed at all.)
void *hack_thread(void *arg) {
    LOGI("zyCheats: graphics thread starting for %s", g_detectedPackage);
    bool eglDone = false, vkDone = false, inputDone = false;
    // Retry for up to ~90s: games load libEGL/libvulkan/libinput at
    // different times (splash -> engine init).
    for (int i = 0; i < 180 && !(eglDone && vkDone && inputDone); i++) {
        if (!eglDone) eglDone = tryInstallEGLHook();
        if (!vkDone) vkDone = InstallVulkanHooks();
        if (!inputDone) inputDone = tryInstallInputHooks();
        if (!(eglDone && vkDone && inputDone))
            usleep(500 * 1000);
    }
    LOGI("zyCheats: hooks installed — egl=%d vulkan=%d input=%d "
         "(vulkan/install failures are OK for OpenGL-only games and vice versa)",
         (int)eglDone, (int)vkDone, (int)inputDone);
    if (!eglDone && !vkDone)
        LOGE("zyCheats: NO graphics hook could be installed. "
             "Check logcat lines above; the game may use a custom renderer.");
    return nullptr;
}

// Il2Cpp example hooks: separate thread, with timeout, and only applied to
// the game those offsets belong to (functions.h). The menu overlay does
// NOT depend on this thread succeeding.
void *il2cpp_thread(void *arg) {
    LOGI("zyCheats: waiting for libil2cpp.so (example hooks only)…");
    for (int i = 0; i < 90; i++) {
        g_il2cppBaseMap = KittyMemory::getLibraryBaseMap("libil2cpp.so");
        if (g_il2cppBaseMap.isValid())
            break;
        sleep(1);
    }
    if (!g_il2cppBaseMap.isValid()) {
        LOGW("zyCheats: libil2cpp.so not found after 90s — this game is "
             "probably not Il2Cpp (UE4/PUBG, Mono, native…). Menu overlay "
             "still works; only the functions.h example hooks are skipped.");
        return nullptr;
    }
    LOGI("zyCheats: il2cpp base: %p", (void *)(g_il2cppBaseMap.startAddress));
    if (strcmp(g_detectedPackage, kExampleIl2CppPackage) != 0) {
        LOGI("zyCheats: libil2cpp found, but example offsets in functions.h "
             "belong to %s, not %s — skipping them (overlay unaffected). "
             "Adapt functions.h offsets + kExampleIl2CppPackage for your game.",
             kExampleIl2CppPackage, g_detectedPackage);
        return nullptr;
    }
    g_exampleIl2CppEnabled = 1;
    Pointers();
    Hooks();
    LOGI("zyCheats: example Il2Cpp hooks installed");
    return nullptr;
}


#ifndef ZygiskImGui_HOOK_H
#define ZygiskImGui_HOOK_H

#include <jni.h>
#include <android/log.h>
#include <pthread.h>

// NOTE: these used to be `static` in this header, which gave main.cpp and
// hook.cpp *separate* copies of enable_hack/game_data_dir. They are real
// globals now (defined once in hook.cpp).
extern int enable_hack;
extern char *game_data_dir;
// Package that matched (filled by isGame / isTargetPackage).
extern char g_detectedPackage[256];
// 1 once the shared ImGui context + first renderer backend are up.
// Input hooks check this before touching ImGui (events can arrive earlier).
extern volatile int g_imguiReady;
// 1 once the game-specific example Il2Cpp hooks in functions.h are known to
// belong to this game (see functions.h). DrawMenu() only applies Patches()
// then — applying another game's offsets would crash the app.
extern volatile int g_exampleIl2CppEnabled;
extern pthread_mutex_t g_renderMutex;
extern volatile int g_glFramesDrawn;
extern volatile int g_vkFramesDrawn;
extern volatile int g_glDisabled;

int isGame(JNIEnv *env, jstring appDataDir);
// True if `pkg` is in the compiled target list or in an on-device config
// file (see hook.cpp). Also records g_detectedPackage on a match.
bool isTargetPackage(const char *pkg);

void *hack_thread(void *arg);
void *il2cpp_thread(void *arg);

// Render-mode claim: whichever rasterizer (OpenGL or Vulkan) presents first
// owns the one ImGui context. 0 = none, 1 = OpenGL ES, 2 = Vulkan.
bool claimRenderMode(int mode);
int currentRenderMode();
void setRenderMode(int mode);

#define LOG_TAG "zyCheats"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

#define HOOKAF(ret, func, ...) \
    ret (*orig##func)(__VA_ARGS__); \
    ret my##func(__VA_ARGS__)

#endif //ZygiskImGui_HOOK_H

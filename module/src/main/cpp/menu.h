
//
// Created by lbert on 4/15/2023.
// Fixed for Redmi 12 5G / Android 13: correct TTF size, per-frame display
// size, EGL-context-change handling, throttled example patches.
//

#ifndef ZYGISK_MENU_TEMPLATE_MENU_H
#define ZYGISK_MENU_TEMPLATE_MENU_H

using namespace ImGui;

static bool g_commonSetupDone = false;
static EGLContext g_glContext = EGL_NO_CONTEXT;
static bool g_glBackendFailed = false;

void DrawMenu()
{
    static ImVec4 clear_color = ImVec4(0.45f, 0.55f, 0.60f, 1.00f);
    (void)clear_color;
    SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
    Begin(OBFUSCATE("ZyCheats"));
    ImGuiTabBarFlags tab_bar_flags = ImGuiTabBarFlags_FittingPolicyResizeDown;
    if (BeginTabBar("Menu", tab_bar_flags)) {
        if (BeginTabItem(OBFUSCATE("Account"))) {
            // here menu stuff
            if (Button(OBFUSCATE("Add Currency"))) {
                // code for button action
                addCurrency = true;
            }
            TextUnformatted(OBFUSCATE("Adds 1000 gems"));
            if (Button(OBFUSCATE("Add Skins"))) {
                // code for button action
                addSkins = true;
            }
            Checkbox(OBFUSCATE("Everything unlocked"), &everythingUnlocked);
            Checkbox(OBFUSCATE("Free Items"), &freeItems);
            Checkbox(OBFUSCATE("Show Items"), &showAllItems);
            EndTabItem();
        }
        EndTabBar();
    }
    // The example patches in functions.h are game-specific and were re-applied
    // (re-creating MemoryPatch objects) on EVERY frame. Only apply them when
    // a toggle actually changed, and only for the game they belong to.
    if (g_exampleIl2CppEnabled) {
        static bool s_lastShowAll = false, s_lastFree = false;
        if (s_lastShowAll != showAllItems || s_lastFree != freeItems) {
            s_lastShowAll = showAllItems;
            s_lastFree = freeItems;
            Patches();
        }
    }
    End();
}

// Shared context setup for both renderers. Returns false on failure.
bool SetupCommonImgui()
{
    if (g_commonSetupDone)
        return true;
    IMGUI_CHECKVERSION();
    if (!CreateContext()) {
        LOGE("ImGui CreateContext failed");
        return false;
    }
    ImGuiIO &io = GetIO();
    // Never write imgui.ini into the game sandbox (can be read-only / slow).
    io.IniFilename = nullptr;

    // BUG FIX: the old call was AddFontFromMemoryTTF(Roboto_Regular, 30, 30.0f).
    // Arg 3 is the font *byte size* — 30 bytes of a 168260-byte TTF (which
    // starts with 0x00) made the font atlas fail, so the menu rendered with
    // no/invisible text. Pass the real size.
    ImFont *font = io.Fonts->AddFontFromMemoryTTF(Roboto_Regular, 32.0f,
                                                  (int)sizeof(Roboto_Regular));
    if (!font) {
        LOGE("AddFontFromMemoryTTF failed, falling back to default font");
        io.Fonts->AddFontDefault();
    }
    StyleColorsDark();
    // 7.0 was huge on a 1080x2400 phone; 3.0 keeps touch targets usable.
    GetStyle().ScaleAllSizes(3.0f);
    // Platform backend is only used for HandleInputEvent here; we must NOT
    // call ImGui_ImplAndroid_NewFrame() (it dereferences the ANativeWindow
    // passed to Init, which we don't have — display size/time are set per
    // frame in NewFrameCommon() instead).
    ImGui_ImplAndroid_Init(nullptr);
    g_commonSetupDone = true;
    return true;
}

void TeardownCommonImgui()
{
    if (g_commonSetupDone) {
        ImGui::DestroyContext();
        g_commonSetupDone = false;
    }
    g_imguiReady = 0;
}

// Called right before ImGui::NewFrame() on whichever thread presents.
// Updates display size EVERY frame (rotation/resize) and a sane DeltaTime.
void NewFrameCommon(int width, int height)
{
    if (width <= 0 || height <= 0)
        return;
    ImGuiIO &io = GetIO();
    io.DisplaySize = ImVec2((float)width, (float)height);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    static double s_lastTime = 0.0;
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
    if (s_lastTime > 0.0) {
        float dt = (float)(now - s_lastTime);
        if (dt > 0.0f) {
            if (dt > 0.1f) dt = 0.1f;
            io.DeltaTime = dt;
        }
    }
    s_lastTime = now;
}

// NOTE: hook_eglSwapBuffers() is defined in hook.cpp (after vulkan_menu.h is
// included) so it can yield/tear down the Vulkan backend when needed.

extern EGLBoolean (*old_eglSwapBuffers)(EGLDisplay dpy, EGLSurface surface);
EGLBoolean hook_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

#endif //ZYGISK_MENU_TEMPLATE_MENU_H

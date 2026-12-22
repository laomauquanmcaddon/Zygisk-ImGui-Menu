#include <cstring>
#include <cerrno>
#include <jni.h>
#include <pthread.h>
#include "hook.h"
#include "zygisk.hpp"

using zygisk::Api;
using zygisk::AppSpecializeArgs;
using zygisk::ServerSpecializeArgs;

static void startModuleThreads() {
    pthread_t graphicsTid{}, il2cppTid{};
    if (pthread_create(&graphicsTid, nullptr, hack_thread, nullptr) == 0) {
        pthread_detach(graphicsTid);
    } else {
        LOGE("zyCheats: can't create graphics thread: %s", strerror(errno));
    }
    if (pthread_create(&il2cppTid, nullptr, il2cpp_thread, nullptr) == 0) {
        pthread_detach(il2cppTid);
    } else {
        LOGE("zyCheats: can't create il2cpp thread: %s", strerror(errno));
    }
}

class MyModule : public zygisk::ModuleBase {
public:
    void onLoad(Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
        LOGI("zyCheats: module loaded (Zygisk API v%d)", ZYGISK_API_VERSION);
    }

    void preAppSpecialize(AppSpecializeArgs *args) override {
        enable_hack = 0;
        if (!args || !env_) {
            return;
        }
        // Primary signal: app_data_dir -> package name.
        if (args->app_data_dir) {
            enable_hack = isGame(env_, args->app_data_dir);
        }
        // Fallback: some ROMs/tools leave app_data_dir empty here;
        // nice_name is the process name (usually the package name).
        if (!enable_hack && args->nice_name) {
            const char *niceName = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (niceName) {
                if (isTargetPackage(niceName))
                    enable_hack = 1;
                env_->ReleaseStringUTFChars(args->nice_name, niceName);
            }
        }
        if (enable_hack) {
            LOGI("zyCheats: ► enabling for %s", g_detectedPackage);
        }
    }

    void postAppSpecialize(const AppSpecializeArgs *) override {
        if (enable_hack) {
            // Logging only: thread creation uses errno via LOGE above.
            startModuleThreads();
        }
    }

private:
    Api *api_{};
    JNIEnv *env_{};
};

REGISTER_ZYGISK_MODULE(MyModule)

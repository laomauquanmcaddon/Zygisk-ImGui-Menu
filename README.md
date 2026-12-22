# Zygisk ImGui Menu — bản sửa cho Redmi 12 5G / Android 13

> Sửa lỗi **menu không hiện trên ứng dụng** (đã test về mặt mã nguồn với
> cấu hình Redmi 12 5G, Android 13 / MIUI 14, arm64-v8a). File `.so` phải
> được build lại sau khi sửa — xem mục "Build & cài đặt" bên dưới.
> Không có sẵn file zip build sẵn trong repo này.

## Nguyên nhân menu không hiện (đã sửa)

| # | Lỗi trong bản gốc | Đã sửa |
|---|---|---|
| 1 | `hack_thread` **chờ `libil2cpp.so` load xong mới hook đồ hoạ**. Game UE4 (PUBG `com.vng.pubgmobile`), Mono hay native không có il2cpp → chờ mãi → không bao giờ vẽ menu. | Tách 2 thread: graphics/input hook ngay lập tức; il2cpp là thread riêng có timeout, không chặn menu. |
| 2 | Resolve `eglSwapBuffers` bằng `dlopen("libunity.so")` — symbol này nằm ở **`libEGL.so`**, và không kiểm tra NULL. | Resolve từ `libEGL.so` trước (fallback các đường khác), kiểm tra NULL + log rõ ràng. |
| 3 | Chỉ hardcode 1 package `com.vng.pubgmobile`. Mở bất kỳ app nào khác là module im lặng bỏ qua. | Danh sách `TARGET_PACKAGES` trong `hook.cpp` + file cấu hình trên máy `/data/local/tmp/zycheats_packages.txt` (không cần build lại) + hỗ trợ `*`. |
| 4 | Input hook dùng path 32-bit `/system/lib/libinput.so` — **không tồn tại trên tiến trình 64-bit Android 13** → menu hiện nhưng không bấm được. | Thử `/system/lib64/libinput.so` trước, nhiều symbol mangling, fallback NDK `AInputQueue_getEvent`. |
| 5 | `AddFontFromMemoryTTF(Roboto, 30, 30.0f)` — tham số 3 là **cỡ byte của font**, truyền 30 byte cho font 168260 byte (byte đầu là `0x00`) → font hỏng, chữ vô hình. | Truyền `sizeof(Roboto_Regular)`, có fallback font mặc định. |
| 6 | `DisplaySize` chỉ set 1 lần từ surface đầu tiên (có thể là 0×0 lúc splash) → menu bị kẹp ngoài màn hình vĩnh viễn. Không xử lý đổi EGL context/rotate. | Cập nhật size mỗi frame, bỏ qua surface 0-size, nhận diện đổi EGL context và tạo lại backend. |
| 7 | Chỉ hook OpenGL (`eglSwapBuffers`). Game Android 13 chạy **Vulkan** thì hàm này không bao giờ được gọi. | Thêm đường Vulkan: wrap `vkGetInstanceProcAddr`/`vkGetDeviceProcAddr`, vẽ overlay vào swapchain image trong `vkQueuePresentKHR` (có fallback an toàn về present gốc khi lỗi). |
| 8 | Offset ví dụ trong `functions.h` là của một game cụ thể, hook vào game Il2Cpp khác → crash app (giống hệt triệu chứng "menu không hiện"). | Chỉ áp dụng khi package khớp `kExampleIl2CppPackage`; `Patches()` chỉ chạy khi toggle thay đổi (không còn mỗi frame). |
| 9 | Hook input deref con trỏ trước khi ImGui sẵn sàng / deref `*input_event` khi chính nó NULL. `enable_hack`/`game_data_dir` là `static` trong header → mỗi file `.cpp` một bản copy. | Guard `g_imguiReady`, kiểm tra NULL đúng thứ tự, biến global thật. |

## Build & cài đặt

### Cách 1 — GitHub Actions (không cần máy tính mạnh)
1. Fork/push repo này lên GitHub → tab **Actions** → **Build Zygisk ImGui Menu** → **Run workflow** (hoặc push code).
2. Tải artifact `Zygisk-ImGui-Menu` → trong đó có file `zyCheats-<version>-release.zip`.

### Cách 2 — Android Studio trên máy tính
1. Mở project, đợi Gradle sync.
2. Chạy task **`:module:zipRelease`** (Gradle panel bên phải).
3. File zip nằm ở thư mục `out/`.

### Cài lên điện thoại
1. Cài Magisk (bật **Zygisk**) — với KernelSU/APatch cần thêm module **ZygiskNext** tương thích.
2. Magisk → Modules → Install from storage → chọn file zip vừa build → **Reboot** (bắt buộc với module Zygisk).
3. Kiểm tra module đã **Enabled** trong Magisk.
4. Thêm/kiểm tra package game trong danh sách mục tiêu (mục dưới), rồi **force-stop & mở lại game**.

## Chọn game đích (không cần build lại)

Cách A — sửa trong code rồi build lại: dòng `TARGET_PACKAGES` đầu file
`module/src/main/cpp/hook.cpp` (ngăn cách bằng dấu phẩy), ví dụ:

```cpp
#define TARGET_PACKAGES "com.vng.pubgmobile,com.scopely.stumbleguys,com.your.game"
```

Cách B — file cấu hình trên điện thoại (nhanh, không build lại). Dán qua ADB/root:

```bash
printf 'com.your.game\n' | su -c 'cat > /data/local/tmp/zycheats_packages.txt'
# hoặc nằm trong thư mục dữ liệu của game:
su -c "printf 'com.your.game\n' > /data/data/com.your.game/zycheats_packages.txt"
```

Mỗi dòng một package, dòng bắt đầu bằng `#` bị bỏ qua. Ghi mỗi dấu `*`
để tiêm vào hầu hết app (chỉ dùng để test overlay; module tự bỏ qua
app hệ thống như SystemUI/MIUI launcher).

## Chẩn đoán bằng logcat (quan trọng nhất khi vẫn không thấy menu)

```bash
adb logcat -c
adb shell am force-stop <package.game>
adb shell monkey -p <package.game> -c android.intent.category.LAUNCHER 1
adb logcat -s zyCheats:*      # giữ cửa sổ này và mở game
```

Đọc log theo thứ tự:

- Không thấy dòng `zyCheats: module loaded` → module chưa được nạp: kiểm tra Magisk còn bật Zygisk không, đã reboot chưa, có bật Enforce DenyList / app bị hide (Shamiko) không, KernelSU thì xem ZygiskNext.
- Thấy `skip app: ...` cho game của bạn → package chưa nằm trong danh sách mục tiêu (mục trên). Bật log mức DEBUG: `adb logcat -s zyCheats:D`.
- Thấy `► enabling for <pkg>` nhưng không có `EGL hook` / `Vulkan hooks installed` → xem dòng lỗi resolve ngay phía trên; gửi kèm các dòng đó khi hỏi hỗ trợ.
- Thấy `ImGui (OpenGL ES) ready` hoặc `ImGui (Vulkan) ready` → overlay đã vẽ; nếu vẫn không thấy trên màn hình, thử game chạy OpenGL (tắt Vulkan trong cài đặt đồ hoạ của game nếu có) hoặc đổi renderer của game.
- `Vulkan overlay disabled after init failure` → game dùng Vulkan nhưng init overlay lỗi trên máy đó; log phía trên dòng này cho biết bước nào lỗi.
- `libil2cpp.so not found after 90s` → bình thường với game không phải Il2Cpp, menu vẫn chạy; **không** phải nguyên nhân mất menu nữa.
- Menu hiện nhưng không bấm/chạm được → xem dòng `Input hook:`; gửi dòng đó kèm model game.

## Lưu ý

- Template gốc dùng cho game Unity/Il2Cpp và các offset ví dụ trong
  `functions.h` thuộc về một game cụ thể (`kExampleIl2CppPackage`).
  Muốn làm cheat cho game của bạn: tự tìm offset mới, điền vào
  `functions.h` và đổi `kExampleIl2CppPackage` sang package của bạn.
- Overlay Vulkan còn mới: với game Vulkan, nếu gặp lỗi, logcat sẽ báo
  rõ và game vẫn chạy bình thường (mọi lỗi đều fallback về present gốc).
- Đây là template mod-menu cho mục đích học tập/phòng lab; việc dùng
  trong game trực tuyến có thể bị phát hiện/khóa tài khoản.

---

# FOR THE XPOSED ALTERNATIVE (DOESNT REQUIRE REBOOT TO UPDATE) GO [HERE](https://github.com/fedes1to/XposedImGuiMenu)

# Zygisk Mod Menu Template
Mod Menu template that injects at runtime for unity games. This will bypass most common checks as it doesn't modify the game's APK file.

yeah now this is detected in most games, you might be lucky tho

This repository also uses cURL and ImGui (duh)Remember to change module.gradle before publishing,
Main code lives in hook.cpp

# Build and Installation
Android Studio is required: https://developer.android.com/studio  <br />
Use Android Studio to run the gradle task :module:assembleRelease to compile, the zip package will be generated in the out folder

# Credits
Perfare - https://github.com/Perfare/Zygisk-Il2CppDumper <br />
springmusk026 - https://github.com/springmusk026/ImGui-Unity-With-Layout <br />
jmpews - https://github.com/jmpews/Dobby <br />
Polarmods - https://github.com/Polarmods/PolarImGui <br />
oobbb - https://github.com/oobbb/Zygisk-Inject-ImGui <br />

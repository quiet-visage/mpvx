// Android test binary only: Slint's runtime library (libslint_cpp.so) references the app entry
// slint_main(), which its android_main calls. The test binary is started from `adb shell`, never
// by NativeActivity, so the entry is empty; Catch2 provides main().
extern "C" void slint_main() {}

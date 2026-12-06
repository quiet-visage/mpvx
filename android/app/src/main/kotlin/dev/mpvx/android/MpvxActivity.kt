package dev.mpvx.android

import android.app.NativeActivity
import android.os.Build
import android.os.Bundle
import android.view.WindowManager

/**
 * The Kotlin layer of mpvx (docs/android-port-spec.md §5.1): only what native code cannot do.
 * Phase 1 hands the app directories to native code and keeps the screen on during playback.
 * The UI and playback run in libmpvx.so, started by NativeActivity.
 */
class MpvxActivity : NativeActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        System.loadLibrary("mpvx")
        nativeInit(
            filesDir.absolutePath,
            cacheDir.absolutePath,
            getExternalFilesDir(null)?.absolutePath ?: "",
            Build.VERSION.SDK_INT,
        )
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        super.onCreate(savedInstanceState)
    }

    private external fun nativeInit(filesDir: String, cacheDir: String, externalFilesDir: String, sdkInt: Int)
}

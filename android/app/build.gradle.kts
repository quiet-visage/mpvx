plugins {
    id("com.android.application")
}

fun prop(name: String): String = providers.gradleProperty(name).get()

android {
    namespace = "dev.mpvx.android"
    compileSdk = prop("mpvx.compileSdk").toInt()
    ndkVersion = prop("mpvx.ndkVersion")

    defaultConfig {
        applicationId = prop("mpvx.appId")
        minSdk = prop("mpvx.minSdk").toInt()
        targetSdk = prop("mpvx.compileSdk").toInt()
        versionCode = 1
        versionName = "0.1.0"
        ndk { abiFilters += prop("mpvx.abi") }
    }

    buildTypes {
        debug {
            isDebuggable = true
            isJniDebuggable = true
        }
        release {
            isMinifyEnabled = false
        }
    }

    sourceSets {
        getByName("main") {
            // Filled by `task android:apk` from the CMake build and the mpv-android prefix.
            jniLibs.srcDir(providers.gradleProperty("mpvx.jniLibsDir").getOrElse("../../build/android/jniLibs"))
        }
    }

    packaging {
        jniLibs {
            // Stored uncompressed and page-aligned in the APK, loaded in place (16 KB ready, spec §4.5).
            useLegacyPackaging = false
        }
    }
}

// Gradle only packages prebuilt native libraries (docs/android-port-spec.md §4.4); the native
// build is CMake under the android-* presets. Drive it through `task android:apk`.
pluginManagement {
    val agpVersion = providers.gradleProperty("mpvx.agpVersion").get()
    plugins {
        id("com.android.application") version agpVersion
    }
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
    }
}
rootProject.name = "mpvx"
include(":app")

plugins { id("com.android.application") }
android {
    namespace = "com.rottr.android"
    compileSdk = 35
    defaultConfig {
        applicationId = "com.rottr.android"
        minSdk = 29
        targetSdk = 35
        versionCode = 1
        versionName = "0.1.0"
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild { cmake { arguments += "-DANDROID_STL=c++_static" } }
    }
    buildTypes { release { isMinifyEnabled = false } }
    // DXVK is dlopened at runtime: force legacy packaging so
    // native libs extract to nativeLibraryDir (.../lib/arm64/)
    // instead of staying unextracted inside the APK, where a
    // full-path dlopen fails. The bridge also falls back to
    // soname dlopen, so either layout loads.
    packaging { jniLibs { useLegacyPackaging = true } }
    externalNativeBuild { cmake { path = file("src/main/cpp/CMakeLists.txt") } }
    compileOptions { sourceCompatibility = JavaVersion.VERSION_17; targetCompatibility = JavaVersion.VERSION_17 }
}

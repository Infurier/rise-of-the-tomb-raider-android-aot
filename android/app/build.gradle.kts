plugins { id("com.android.application") }

android {
    namespace = "com.rottr.android"
    compileSdk = 35
    ndkVersion = "27.3.13750724"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "com.rottr.android"
        minSdk = 29
        targetSdk = 35
        // CI sets ROTTR_VERSION_CODE=1000+run_number so every build is a
        // strictly newer versionCode and installs as an in-place update
        // (same stable signing key) without wiping imported game data.
        versionCode = System.getenv("ROTTR_VERSION_CODE")?.toIntOrNull() ?: 19
        versionName = "0.1.0"
        ndk { abiFilters += "arm64-v8a" }
        val isLazy = System.getenv("ROTTR_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
    }
    buildFeatures { buildConfig = true }
    packaging {
        jniLibs {
            useLegacyPackaging = false
            /* Preserve patchelf-patched .dynstr PT_LOAD alignment on prebuilt Turnip;
             * AGP's llvm-strip shifts .dynstr offset and breaks dlopen on Android 15/16. */
            keepDebugSymbols += "**/libvulkan_turnip.so"
        }
    }
    androidResources {
        noCompress += listOf("bin", "wav")
    }
    val ks = System.getenv("ROTTR_KEYSTORE")
    signingConfigs {
        if (ks != null) create("own") {
            storeType = System.getenv("ROTTR_KEYSTORE_TYPE") ?: "PKCS12"
            storeFile = file(ks)
            storePassword = System.getenv("ROTTR_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("ROTTR_KEY_ALIAS")
            keyPassword = System.getenv("ROTTR_KEY_PASSWORD")
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (ks != null) "own" else "debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

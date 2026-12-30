plugins { id("com.android.application"); id("org.jetbrains.kotlin.android") }
android {
    namespace = "org.reader.pdf"
    compileSdk = 34
    System.getenv("ANDROID_NDK_LATEST_HOME")?.let { ndkPath = it; ndkVersion = it.trimEnd('/').substringAfterLast('/') }
    defaultConfig {
        applicationId = "org.reader.pdf"; minSdk = 29; targetSdk = 34; versionCode = 1; versionName = "1.0"
        ndk { abiFilters += "arm64-v8a" }
    }
    externalNativeBuild { cmake { path = file("src/main/cpp/CMakeLists.txt") } }
    packaging { jniLibs { useLegacyPackaging = true } }
    compileOptions { sourceCompatibility = JavaVersion.VERSION_17; targetCompatibility = JavaVersion.VERSION_17 }
    kotlinOptions { jvmTarget = "17" }
}

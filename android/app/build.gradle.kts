plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val gitShaProp = (project.findProperty("xcitedGitSha") as String?) ?: "dev"
val updateRepoProp = (project.findProperty("xcitedUpdateRepo") as String?) ?: "skyking83/XcitedStream"
val versionCodeProp = (project.findProperty("xcitedVersionCode") as String?)?.toIntOrNull() ?: 2

val releaseKeystorePath = System.getenv("XCITED_KEYSTORE_PATH")
    ?: (project.findProperty("xcitedKeystorePath") as String?)
val releaseKeystorePassword = System.getenv("XCITED_KEYSTORE_PASSWORD")
    ?: (project.findProperty("xcitedKeystorePassword") as String?)
val releaseKeyAlias = System.getenv("XCITED_KEY_ALIAS")
    ?: (project.findProperty("xcitedKeyAlias") as String?)
val releaseKeyPassword = System.getenv("XCITED_KEY_PASSWORD")
    ?: (project.findProperty("xcitedKeyPassword") as String?)
val hasReleaseSigning = !releaseKeystorePath.isNullOrBlank() &&
    file(releaseKeystorePath).exists() &&
    !releaseKeystorePassword.isNullOrBlank() &&
    !releaseKeyAlias.isNullOrBlank() &&
    !releaseKeyPassword.isNullOrBlank()

android {
    namespace = "com.skyking83.xcitedstream"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.skyking83.xcitedstream"
        minSdk = 26
        targetSdk = 35
        versionCode = versionCodeProp
        versionName = "1.0.0"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                targets += listOf("xcitedstream")
                cppFlags += listOf("-std=c++20")
                arguments += listOf(
                    "-DANDROID_STL=c++_static",
                    "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
                    "-DXCITED_GIT_SHA=$gitShaProp",
                    "-DXCITED_UPDATE_REPO=$updateRepoProp"
                )
            }
        }
    }

    signingConfigs {
        if (hasReleaseSigning) {
            create("release") {
                storeFile = file(releaseKeystorePath!!)
                storePassword = releaseKeystorePassword
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPassword
                enableV1Signing = false
                enableV2Signing = true
                enableV3Signing = true
            }
        }
    }

    buildTypes {
        release {
            // Use persistent release signing keystore when provided (GitHub Actions secrets),
            // otherwise fall back to debug keystore for local dev builds.
            signingConfig = if (hasReleaseSigning) {
                signingConfigs.getByName("release")
            } else {
                signingConfigs.getByName("debug")
            }
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    externalNativeBuild {
        cmake {
            path = file("../../CMakeLists.txt")
        }
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.8.7")
    implementation("androidx.window:window:1.3.0")
}

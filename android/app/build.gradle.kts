plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val gitShaProp = (project.findProperty("xcitedGitSha") as String?) ?: "dev"
val updateRepoProp = (project.findProperty("xcitedUpdateRepo") as String?) ?: "skyking83/XcitedStream"

android {
    namespace = "com.skyking83.xcitedstream"
    compileSdk = 35
    ndkVersion = "27.2.12479018"

    defaultConfig {
        applicationId = "com.skyking83.xcitedstream"
        minSdk = 26
        targetSdk = 35
        versionCode = 1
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

    buildTypes {
        release {
            // Sign release builds with debug keystore by default so sideloaded CI APKs install cleanly everywhere
            signingConfig = signingConfigs.getByName("debug")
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
}

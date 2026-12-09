package com.skyking83.xcitedstream

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.SurfaceTexture
import android.hardware.input.InputManager
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.Uri
import android.net.wifi.WifiInfo
import android.net.wifi.WifiManager
import android.os.Build
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.provider.Settings
import android.view.InputDevice
import android.view.Surface
import androidx.core.content.FileProvider
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URI
import java.net.URL

class NativeBridge(private val context: Context) {

    private val surfaceLock = Any()
    private var videoSurfaceTexture: SurfaceTexture? = null
    private var videoSurface: Surface? = null
    private var lowLatencyWifiLock: WifiManager.WifiLock? = null

    companion object {
        init {
            System.loadLibrary("xcitedstream")
        }
    }

    external fun nativeInit(
        filesDir: String,
        cacheDir: String,
        deviceSeed: String,
        deviceModel: String,
        refreshHz: Int,
        density: Float
    )

    external fun nativeOnSurfaceCreated(surface: Surface, width: Int, height: Int, density: Float)
    external fun nativeOnSurfaceChanged(width: Int, height: Int, density: Float)
    external fun nativeOnSurfaceDestroyed()
    external fun nativeOnTouch(x: Float, y: Float, down: Boolean)
    external fun nativeOnMultiTouch(ids: IntArray, xs: FloatArray, ys: FloatArray, count: Int)
    external fun nativeOnFoldPostureChanged(
        postureMode: Int,
        hingeLeft: Int,
        hingeTop: Int,
        hingeRight: Int,
        hingeBottom: Int,
        isSeparating: Boolean
    )
    external fun nativeOnKeyEvent(keyCode: Int, down: Boolean)
    external fun nativeOnMotionAxes(
        lx: Float, ly: Float, rx: Float, ry: Float,
        lt: Float, rt: Float, hatX: Float, hatY: Float
    )
    external fun nativeOnControllerPresence(connected: Boolean)
    external fun nativeOnBackPressed(): Boolean
    external fun nativeShutdown()

    private fun extractHost(url: String): String {
        return try {
            URI(url).host?.lowercase() ?: ""
        } catch (_: Exception) {
            ""
        }
    }

    private fun isRedirect(code: Int): Boolean {
        return code == 301 || code == 302 || code == 303 || code == 307 || code == 308
    }

    // Invoked from C++ HttpClient::request via JNI
    fun httpRequest(
        method: String,
        urlStr: String,
        body: ByteArray?,
        headerPairs: Array<String>?,
        timeoutMs: Int,
        followRedirects: Boolean
    ): Array<Any?> {
        var currentUrl = urlStr
        val currentHeaders = LinkedHashMap<String, String>()
        if (headerPairs != null) {
            var i = 0
            while (i + 1 < headerPairs.size) {
                currentHeaders[headerPairs[i]] = headerPairs[i + 1]
                i += 2
            }
        }

        val maxHops = if (followRedirects) 6 else 1
        var lastError = ""

        for (hop in 0 until maxHops) {
            var conn: HttpURLConnection? = null
            try {
                val url = URL(currentUrl)
                conn = (url.openConnection() as HttpURLConnection).apply {
                    requestMethod = method
                    connectTimeout = timeoutMs.coerceAtLeast(1000)
                    readTimeout = timeoutMs.coerceAtLeast(1000)
                    instanceFollowRedirects = false
                    useCaches = false
                    setRequestProperty("User-Agent", "XcitedStream/1.0 (Android; ARM64)")
                    for ((k, v) in currentHeaders) {
                        setRequestProperty(k, v)
                    }
                    if (body != null && body.isNotEmpty() && (method == "POST" || method == "PUT" || method == "PATCH")) {
                        doOutput = true
                        setFixedLengthStreamingMode(body.size)
                        outputStream.use { os -> os.write(body) }
                    } else if (method == "POST" || method == "PUT") {
                        doOutput = true
                        setFixedLengthStreamingMode(0)
                    }
                }

                val status = conn.responseCode
                if (followRedirects && isRedirect(status)) {
                    val loc = conn.getHeaderField("Location")
                    conn.disconnect()
                    if (loc.isNullOrEmpty()) {
                        return arrayOf(status, ByteArray(0), "Redirect missing Location header")
                    }
                    val resolvedUrl = try {
                        URL(URL(currentUrl), loc).toString()
                    } catch (_: Exception) {
                        loc
                    }
                    val prevHost = extractHost(currentUrl)
                    val nextHost = extractHost(resolvedUrl)
                    if (nextHost.isNotEmpty() && nextHost != prevHost) {
                        currentHeaders.keys.removeAll {
                            it.equals("Authorization", ignoreCase = true) ||
                                it.equals("Accept", ignoreCase = true) ||
                                it.equals("X-GitHub-Api-Version", ignoreCase = true)
                        }
                    }
                    currentUrl = resolvedUrl
                    continue
                }

                val stream = if (status in 200..399) conn.inputStream else conn.errorStream
                val outBytes = if (stream != null) {
                    BufferedInputStream(stream).use { input ->
                        val baos = ByteArrayOutputStream()
                        val buf = ByteArray(16384)
                        while (true) {
                            val n = input.read(buf)
                            if (n <= 0) break
                            baos.write(buf, 0, n)
                        }
                        baos.toByteArray()
                    }
                } else {
                    ByteArray(0)
                }
                conn.disconnect()
                return arrayOf(status, outBytes, "")
            } catch (e: Exception) {
                lastError = e.message ?: e.javaClass.simpleName
                conn?.disconnect()
                return arrayOf(0, ByteArray(0), lastError)
            }
        }
        return arrayOf(0, ByteArray(0), if (lastError.isNotEmpty()) lastError else "Too many redirects")
    }

    // Invoked from C++ HttpClient::downloadToFile via JNI
    fun httpDownloadToFile(
        urlStr: String,
        destPath: String,
        headerPairs: Array<String>?,
        timeoutMs: Int
    ): Array<Any?> {
        var currentUrl = urlStr
        val currentHeaders = LinkedHashMap<String, String>()
        if (headerPairs != null) {
            var i = 0
            while (i + 1 < headerPairs.size) {
                currentHeaders[headerPairs[i]] = headerPairs[i + 1]
                i += 2
            }
        }

        for (hop in 0 until 8) {
            var conn: HttpURLConnection? = null
            try {
                conn = (URL(currentUrl).openConnection() as HttpURLConnection).apply {
                    requestMethod = "GET"
                    connectTimeout = timeoutMs.coerceAtLeast(3000)
                    readTimeout = timeoutMs.coerceAtLeast(3000)
                    instanceFollowRedirects = false
                    setRequestProperty("User-Agent", "XcitedStream/1.0 (Android; ARM64)")
                    for ((k, v) in currentHeaders) {
                        setRequestProperty(k, v)
                    }
                }
                val status = conn.responseCode
                if (isRedirect(status)) {
                    val loc = conn.getHeaderField("Location")
                    conn.disconnect()
                    if (loc.isNullOrEmpty()) {
                        return arrayOf(status, 0L, "Redirect missing Location header")
                    }
                    val resolvedUrl = try {
                        URL(URL(currentUrl), loc).toString()
                    } catch (_: Exception) {
                        loc
                    }
                    val prevHost = extractHost(currentUrl)
                    val nextHost = extractHost(resolvedUrl)
                    if (nextHost.isNotEmpty() && nextHost != prevHost) {
                        currentHeaders.keys.removeAll {
                            it.equals("Authorization", ignoreCase = true) ||
                                it.equals("Accept", ignoreCase = true) ||
                                it.equals("X-GitHub-Api-Version", ignoreCase = true)
                        }
                    }
                    currentUrl = resolvedUrl
                    continue
                }
                if (status !in 200..299) {
                    conn.disconnect()
                    return arrayOf(status, 0L, "HTTP status $status")
                }

                val outFile = File(destPath)
                outFile.parentFile?.mkdirs()
                var totalWritten = 0L
                BufferedInputStream(conn.inputStream).use { input ->
                    FileOutputStream(outFile).use { fos ->
                        val buf = ByteArray(65536)
                        while (true) {
                            val n = input.read(buf)
                            if (n <= 0) break
                            fos.write(buf, 0, n)
                            totalWritten += n
                        }
                    }
                }
                conn.disconnect()
                return arrayOf(status, totalWritten, "")
            } catch (e: Exception) {
                conn?.disconnect()
                return arrayOf(0, 0L, e.message ?: e.javaClass.simpleName)
            }
        }
        return arrayOf(0, 0L, "Too many redirects")
    }

    fun openUrl(url: String) {
        try {
            val intent = Intent(Intent.ACTION_VIEW, Uri.parse(url)).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            context.startActivity(intent)
        } catch (_: Exception) {
        }
    }

    fun setClipboardText(text: String) {
        try {
            val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
            cm?.setPrimaryClip(ClipData.newPlainText("XcitedStream", text))
        } catch (_: Exception) {
        }
    }

    // Returns [adapterName: String, isWifi: Boolean, isEthernet: Boolean, linkSpeedMbps: Int, rssiDbm: Int]
    fun probeNetwork(): Array<Any?> {
        var name = "Android Network"
        var isWifi = false
        var isEth = false
        var speedMbps = 0
        var rssiDbm = 0
        try {
            val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            val caps = cm?.getNetworkCapabilities(cm.activeNetwork)
            if (caps != null) {
                isWifi = caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                isEth = caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
                if (isWifi) {
                    name = "Wi-Fi"
                    val wifiInfo = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        caps.transportInfo as? WifiInfo
                    } else {
                        null
                    }
                    if (wifiInfo != null) {
                        speedMbps = wifiInfo.linkSpeed.coerceAtLeast(0)
                        rssiDbm = wifiInfo.rssi
                    } else {
                        @Suppress("DEPRECATION")
                        val wm = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                        @Suppress("DEPRECATION")
                        val info = wm?.connectionInfo
                        if (info != null) {
                            speedMbps = info.linkSpeed.coerceAtLeast(0)
                            rssiDbm = info.rssi
                        }
                    }
                } else if (isEth) {
                    name = "Ethernet"
                    speedMbps = (caps.linkDownstreamBandwidthKbps / 1000).coerceAtLeast(100)
                }
            }
        } catch (_: Exception) {
        }
        return arrayOf(name, isWifi, isEth, speedMbps, rssiDbm)
    }

    fun triggerRumble(leftMotor: Float, rightMotor: Float, leftTrigger: Float, rightTrigger: Float) {
        try {
            val strength = maxOf(leftMotor, rightMotor, leftTrigger * 0.6f, rightTrigger * 0.6f).coerceIn(0f, 1f)
            val im = context.getSystemService(Context.INPUT_SERVICE) as? InputManager ?: return
            for (id in im.inputDeviceIds) {
                val dev = im.getInputDevice(id) ?: continue
                val src = dev.sources
                val isPad = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
                    ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
                if (!isPad) continue

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    val vm = dev.vibratorManager
                    val vibIds = vm.vibratorIds
                    if (vibIds.isNotEmpty()) {
                        if (strength <= 0.02f) {
                            vm.cancel()
                        } else {
                            val amp = (strength * 255f).toInt().coerceIn(1, 255)
                            val effect = VibrationEffect.createOneShot(180L, amp)
                            vm.defaultVibrator.vibrate(effect)
                        }
                        return
                    }
                } else {
                    @Suppress("DEPRECATION")
                    val vib: Vibrator = dev.vibrator
                    if (vib.hasVibrator()) {
                        if (strength <= 0.02f) {
                            vib.cancel()
                        } else {
                            val amp = (strength * 255f).toInt().coerceIn(1, 255)
                            vib.vibrate(VibrationEffect.createOneShot(180L, amp))
                        }
                        return
                    }
                }
            }
        } catch (_: Exception) {
        }
    }

    fun installApk(apkPath: String): Boolean {
        return try {
            val apkFile = File(apkPath)
            if (!apkFile.exists()) return false

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && !context.packageManager.canRequestPackageInstalls()) {
                val settingsIntent = Intent(
                    Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                    Uri.parse("package:${context.packageName}")
                ).apply {
                    addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                }
                context.startActivity(settingsIntent)
                return false
            }

            val apkUri = FileProvider.getUriForFile(
                context,
                "${context.packageName}.fileprovider",
                apkFile
            )
            val installIntent = Intent(Intent.ACTION_VIEW).apply {
                setDataAndType(apkUri, "application/vnd.android.package-archive")
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            context.startActivity(installIntent)
            true
        } catch (_: Exception) {
            false
        }
    }

    fun triggerHapticTick(heavy: Boolean) {
        try {
            val effect = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                VibrationEffect.createPredefined(
                    if (heavy) VibrationEffect.EFFECT_HEAVY_CLICK else VibrationEffect.EFFECT_CLICK
                )
            } else {
                VibrationEffect.createOneShot(if (heavy) 24L else 12L, if (heavy) 160 else 95)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val vm = context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
                vm?.defaultVibrator?.vibrate(effect)
            } else {
                @Suppress("DEPRECATION")
                val vib = context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
                vib?.vibrate(effect)
            }
        } catch (_: Exception) {
        }
    }

    fun setStreamingPerfMode(active: Boolean) {
        try {
            if (active) {
                if (lowLatencyWifiLock == null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    val wm = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                    lowLatencyWifiLock = wm?.createWifiLock(
                        WifiManager.WIFI_MODE_FULL_LOW_LATENCY,
                        "XcitedStream:LowLatency"
                    )?.apply {
                        setReferenceCounted(false)
                    }
                }
                lowLatencyWifiLock?.let { if (!it.isHeld) it.acquire() }
            } else {
                lowLatencyWifiLock?.let { if (it.isHeld) it.release() }
            }
        } catch (_: Exception) {
        }
    }

    fun createVideoSurface(oesTexId: Int): Surface? {
        synchronized(surfaceLock) {
            destroyVideoSurfaceLocked()
            val st = SurfaceTexture(oesTexId)
            val surf = Surface(st)
            videoSurfaceTexture = st
            videoSurface = surf
            return surf
        }
    }

    fun updateVideoTexImage(outMatrix: FloatArray): Boolean {
        synchronized(surfaceLock) {
            val st = videoSurfaceTexture ?: return false
            return try {
                st.updateTexImage()
                st.getTransformMatrix(outMatrix)
                true
            } catch (_: Exception) {
                false
            }
        }
    }

    fun destroyVideoSurface() {
        synchronized(surfaceLock) {
            destroyVideoSurfaceLocked()
        }
    }

    private fun destroyVideoSurfaceLocked() {
        try {
            videoSurface?.release()
        } catch (_: Exception) {
        }
        try {
            videoSurfaceTexture?.release()
        } catch (_: Exception) {
        }
        videoSurface = null
        videoSurfaceTexture = null
    }
}

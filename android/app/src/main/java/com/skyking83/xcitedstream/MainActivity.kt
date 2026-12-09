package com.skyking83.xcitedstream

import android.content.Context
import android.content.res.Configuration
import android.hardware.input.InputManager
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.window.layout.FoldingFeature
import androidx.window.layout.WindowInfoTracker
import androidx.window.layout.WindowLayoutInfo
import kotlinx.coroutines.launch

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback, InputManager.InputDeviceListener {

    private lateinit var bridge: NativeBridge
    private lateinit var surfaceView: SurfaceView
    private var inputManager: InputManager? = null
    private val touchIds = IntArray(10)
    private val touchXs = FloatArray(10)
    private val touchYs = FloatArray(10)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        applyImmersiveMode()
        requestHighRefreshRate()

        bridge = NativeBridge(applicationContext)

        val refreshHz = try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                display?.refreshRate?.toInt() ?: 60
            } else {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay.refreshRate.toInt()
            }
        } catch (_: Exception) {
            60
        }
        val density = resources.displayMetrics.density
        val androidId = Settings.Secure.getString(contentResolver, Settings.Secure.ANDROID_ID) ?: "android"
        val deviceModel = "${Build.MANUFACTURER} ${Build.MODEL}".trim()

        bridge.nativeInit(
            filesDir.absolutePath,
            cacheDir.absolutePath,
            "$androidId:$deviceModel",
            deviceModel,
            refreshHz,
            density
        )

        surfaceView = SurfaceView(this)
        surfaceView.holder.addCallback(this)
        surfaceView.isFocusable = true
        surfaceView.isFocusableInTouchMode = true
        surfaceView.setOnTouchListener { _, event ->
            handleSurfaceTouch(event)
        }
        setContentView(surfaceView)

        inputManager = getSystemService(Context.INPUT_SERVICE) as? InputManager
        inputManager?.registerInputDeviceListener(this, null)
        bridge.nativeOnControllerPresence(hasConnectedGamepad())

        // Live Jetpack WindowManager FoldingFeature observer (Pixel 9 Pro Fold Tabletop / Book / Flat)
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                WindowInfoTracker.getOrCreate(this@MainActivity)
                    .windowLayoutInfo(this@MainActivity)
                    .collect { layoutInfo ->
                        dispatchFoldPosture(layoutInfo)
                    }
            }
        }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (!bridge.nativeOnBackPressed()) {
                    moveTaskToBack(true)
                }
            }
        })
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveMode()
        requestHighRefreshRate()
        bridge.nativeOnControllerPresence(hasConnectedGamepad())
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        applyImmersiveMode()
        requestHighRefreshRate()
        // Seamless fold/unfold resize on Pixel 9 Pro Fold & other foldables without restarting the stream
        val w = surfaceView.width
        val h = surfaceView.height
        if (w > 0 && h > 0) {
            bridge.nativeOnSurfaceChanged(w, h, resources.displayMetrics.density)
        }
    }

    override fun onDestroy() {
        inputManager?.unregisterInputDeviceListener(this)
        if (isFinishing) {
            bridge.nativeShutdown()
        }
        super.onDestroy()
    }

    private fun requestHighRefreshRate() {
        try {
            val disp = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                display
            } else {
                @Suppress("DEPRECATION")
                windowManager.defaultDisplay
            } ?: return
            val curMode = disp.mode
            val bestMode = disp.supportedModes
                .filter { it.physicalWidth == curMode.physicalWidth && it.physicalHeight == curMode.physicalHeight }
                .maxByOrNull { it.refreshRate }
            if (bestMode != null && bestMode.modeId != window.attributes.preferredDisplayModeId) {
                val lp = window.attributes
                lp.preferredDisplayModeId = bestMode.modeId
                window.attributes = lp
            }
        } catch (_: Exception) {
        }
    }

    private fun dispatchFoldPosture(layoutInfo: WindowLayoutInfo) {
        val fold = layoutInfo.displayFeatures.filterIsInstance<FoldingFeature>().firstOrNull()
        if (fold == null) {
            bridge.nativeOnFoldPostureChanged(0, 0, 0, 0, 0, false)
            return
        }
        val postureMode = when {
            fold.state == FoldingFeature.State.HALF_OPENED &&
                fold.orientation == FoldingFeature.Orientation.HORIZONTAL -> 1 // Tabletop
            fold.state == FoldingFeature.State.HALF_OPENED &&
                fold.orientation == FoldingFeature.Orientation.VERTICAL -> 2 // Book
            else -> 0 // Flat
        }
        val loc = IntArray(2)
        surfaceView.getLocationInWindow(loc)
        val b = fold.bounds
        val left = (b.left - loc[0]).coerceAtLeast(0)
        val top = (b.top - loc[1]).coerceAtLeast(0)
        val right = (b.right - loc[0]).coerceAtLeast(left)
        val bottom = (b.bottom - loc[1]).coerceAtLeast(top)
        bridge.nativeOnFoldPostureChanged(postureMode, left, top, right, bottom, fold.isSeparating)
    }

    private fun applyImmersiveMode() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        val controller = WindowInsetsControllerCompat(window, window.decorView)
        controller.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller.hide(WindowInsetsCompat.Type.systemBars())
    }

    private fun hasConnectedGamepad(): Boolean {
        val im = inputManager ?: return false
        for (id in im.inputDeviceIds) {
            val dev = im.getInputDevice(id) ?: continue
            val src = dev.sources
            if ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
                (src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
            ) {
                return true
            }
        }
        return false
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        val frame = holder.surfaceFrame
        val w = if (frame.width() > 0) frame.width() else surfaceView.width.coerceAtLeast(1)
        val h = if (frame.height() > 0) frame.height() else surfaceView.height.coerceAtLeast(1)
        bridge.nativeOnSurfaceCreated(holder.surface, w, h, resources.displayMetrics.density)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        bridge.nativeOnSurfaceChanged(width, height, resources.displayMetrics.density)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        bridge.nativeOnSurfaceDestroyed()
    }

    private fun handleSurfaceTouch(event: MotionEvent): Boolean {
        val action = event.actionMasked
        val actionIndex = event.actionIndex

        // 1. Forward full multi-touch pointer snapshot for virtual Xbox controller
        var activeCount = 0
        if (action != MotionEvent.ACTION_CANCEL) {
            val ptrCount = event.pointerCount.coerceAtMost(touchIds.size)
            for (i in 0 until ptrCount) {
                if ((action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) && i == actionIndex) {
                    continue
                }
                touchIds[activeCount] = event.getPointerId(i)
                touchXs[activeCount] = event.getX(i)
                touchYs[activeCount] = event.getY(i)
                activeCount++
            }
        }
        bridge.nativeOnMultiTouch(touchIds, touchXs, touchYs, activeCount)

        // 2. Forward primary pointer to ImGui menus / drawer / companion deck
        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE -> {
                bridge.nativeOnTouch(event.x, event.y, true)
                return true
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                bridge.nativeOnTouch(event.getX(0), event.getY(0), true)
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val keepIdx = if (actionIndex == 0 && event.pointerCount > 1) 1 else 0
                bridge.nativeOnTouch(event.getX(keepIdx), event.getY(keepIdx), true)
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                bridge.nativeOnTouch(event.x, event.y, false)
                return true
            }
        }
        return false
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (handleSurfaceTouch(event)) return true
        return super.onTouchEvent(event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val src = event.source
        val isGamepadKey = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
            ((src and InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD) ||
            ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)

        if (isGamepadKey && event.repeatCount == 0) {
            val code = event.keyCode
            if (code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN ||
                code == KeyEvent.KEYCODE_VOLUME_MUTE
            ) {
                return super.dispatchKeyEvent(event)
            }
            if (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) {
                bridge.nativeOnKeyEvent(code, event.action == KeyEvent.ACTION_DOWN)
                return true
            }
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        val isJoy = (event.source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
        if (isJoy && event.action == MotionEvent.ACTION_MOVE) {
            val lx = event.getAxisValue(MotionEvent.AXIS_X)
            val ly = event.getAxisValue(MotionEvent.AXIS_Y)
            val rx = event.getAxisValue(MotionEvent.AXIS_Z)
            val ry = event.getAxisValue(MotionEvent.AXIS_RZ)
            val lt = maxOf(
                event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                event.getAxisValue(MotionEvent.AXIS_BRAKE)
            )
            val rt = maxOf(
                event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                event.getAxisValue(MotionEvent.AXIS_GAS)
            )
            val hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X)
            val hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
            bridge.nativeOnMotionAxes(lx, ly, rx, ry, lt, rt, hatX, hatY)
            return true
        }
        return super.dispatchGenericMotionEvent(event)
    }

    override fun onInputDeviceAdded(deviceId: Int) {
        bridge.nativeOnControllerPresence(hasConnectedGamepad())
    }

    override fun onInputDeviceRemoved(deviceId: Int) {
        bridge.nativeOnControllerPresence(hasConnectedGamepad())
    }

    override fun onInputDeviceChanged(deviceId: Int) {
        bridge.nativeOnControllerPresence(hasConnectedGamepad())
    }
}

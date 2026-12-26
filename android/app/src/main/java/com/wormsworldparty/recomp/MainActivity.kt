package com.wormsworldparty.recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.res.AssetManager
import android.graphics.Color
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import com.swordfish.radialgamepad.library.RadialGamePad
import com.swordfish.radialgamepad.library.config.PrimaryDialConfig
import com.swordfish.radialgamepad.library.config.RadialGamePadConfig
import com.swordfish.radialgamepad.library.config.RadialGamePadTheme
import com.swordfish.radialgamepad.library.event.Event
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import java.io.File
import java.net.Inet4Address
import java.net.NetworkInterface
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

class MainActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        private var nativeLoaded = false
        private var nativeLoadError: String? = null

        init {
            try {
                System.loadLibrary("wormsworldparty")
                nativeLoaded = true
            } catch (t: Throwable) {
                nativeLoadError = t.toString()
            }
        }

        private const val PREFS = "wwp_recomp_prefs"
        private const val KEY_RES_W = "res_w"
        private const val KEY_RES_H = "res_h"
        private const val KEY_ASPECT_FILL = "aspect_fill"
        private const val KEY_MUTED = "muted"
        private const val KEY_HUD_ENABLED = "hud_enabled"
        private const val KEY_HIDE_CURSOR = "hide_cursor"

        private const val BTN_LEFT = 0
        private const val BTN_RIGHT = 1

        private const val STATE_IN_MATCH = 1
        private const val STATE_IME_VISIBLE = 2
        private const val STATE_QUIT = 4
        private const val STATE_ON_MAIN_MENU = 8
        private const val STATE_WEAPON_PANEL_OPEN = 16
        private const val STATE_ESC_MENU_OPEN = 32
        private const val STATE_CAN_SWITCH_WORM = 64
        private const val STATE_TARGETING_MODE = 128
    }

    private external fun nativeStartGame(
        assetManager: AssetManager,
        saveDir: String,
        surface: Surface,
        surfW: Int,
        surfH: Int,
        resW: Int,
        resH: Int,
        aspectFill: Boolean,
        linearFilter: Boolean,
        muted: Boolean,
        hideCursor: Boolean
    ): Long
    private external fun nativeSurfaceCreated(sid: Long, surface: Surface, w: Int, h: Int)
    private external fun nativeSurfaceChanged(sid: Long, w: Int, h: Int)
    private external fun nativeSurfaceDestroyed(sid: Long)
    private external fun nativeSetPaused(sid: Long, paused: Boolean)
    private external fun nativeSetDisplayOptions(
        sid: Long,
        aspectFill: Boolean,
        linearFilter: Boolean,
        muted: Boolean,
        hideCursor: Boolean
    )
    private external fun nativeSetResolution(sid: Long, w: Int, h: Int)
    private external fun nativeGetFramebufferSize(sid: Long): Int
    private external fun nativeMapTouch(sid: Long, sx: Float, sy: Float): Int
    private external fun nativeSendMouseMove(sid: Long, gx: Int, gy: Int)
    private external fun nativeSendMouseButton(sid: Long, btn: Int, down: Boolean, gx: Int, gy: Int)
    private external fun nativeSendMouseDblClk(sid: Long, btn: Int, gx: Int, gy: Int)
    private external fun nativePanCamera(sid: Long, dxSurfPx: Float, dySurfPx: Float)
    private external fun nativeRefocusCamera(sid: Long)
    private external fun nativeSendKey(sid: Long, vk: Int, down: Boolean)
    private external fun nativeSendChar(sid: Long, ch: Int)
    private external fun nativeSetXInputState(
        sid: Long,
        connected: Boolean,
        buttons: Int,
        lt: Int,
        rt: Int,
        lx: Int,
        ly: Int,
        rx: Int,
        ry: Int
    )
    private external fun nativeGetUiState(sid: Long): Int
    private external fun nativeGetLogoRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeGetViewportRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeGetWeaponPanelRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeGetEscMenuRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeIsPointInEditField(sid: Long, gx: Int, gy: Int): Boolean
    private external fun nativeGetLastError(sid: Long): String?
    private external fun nativeIsLanActive(sid: Long): Boolean
    private external fun nativeGetLanRttMs(sid: Long): Int
    private external fun nativeRequestQuit(sid: Long)
    private external fun nativeQuitMatchToMenu(sid: Long)
    private external fun nativeShutdown()

    private lateinit var rootFrame: FrameLayout
    private lateinit var surfaceView: GameSurfaceView
    private lateinit var touchHud: TouchHudView
    private lateinit var leftStickPad: RadialGamePad
    private lateinit var quickMenu: WwpQuickMenuOverlay
    private lateinit var saveDir: File
    private val uiHandler = Handler(Looper.getMainLooper())
    private val uiScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)

    private var sessionId = 0L
    private var gameStarted = false
    private var inMatch = false
    private var onMainMenu = false
    private var imeActive = false
    private var pollingActive = false
    private val logoRectBuf = FloatArray(4)
    private val vpRectBuf = FloatArray(4)
    private val wpRectBuf = FloatArray(8)
    private val escRectBuf = FloatArray(5)
    private var escDragging = false
    private var escDragState = 0
    private var backCallback: OnBackInvokedCallback? = null
    private var exitDialog: AlertDialog? = null
    private var multicastLock: WifiManager.MulticastLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var lanActive = false
    private var lanRttMs = -1
    private var lastLanPollMs = 0L
    private var weaponPanelOpen = false
    private var escMenuOpen = false
    private var escConfirmOpenedMs = 0L
    private var canSwitchWorm = false
    private var targetingMode = false
    private var userPannedCamera = false
    private var lastPanX = 0f
    private var lastPanY = 0f

    // Virtual stick / hardware gamepad edge-triggered directional state
    private var stickLeft = false
    private var stickRight = false
    private var stickUp = false
    private var stickDown = false

    // Touch gesture tracking on the battlefield/menu surface
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var touchDownX = 0f
    private var touchDownY = 0f
    private var touchDownMs = 0L
    private var touchIsPanning = false
    private var longPressTriggered = false
    private var longPressRunnable: Runnable? = null
    private var twoFingerGesture = false
    private var twoFingerDownMs = 0L
    private var twoFingerStartX = 0f
    private var twoFingerStartY = 0f
    private var lastTapMs = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f

    // Persisted user preferences (crisp original pixels preserved!)
    private var resW = 800
    private var resH = 600
    private var aspectFill = false
    private var muted = false
    private var hudEnabled = true
    private var hideCursor = true
    private var currentFuse = 3

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).roundToInt()

    // Invoked directly from native on_game_present on the exact frame Fade.fx / dialog state flips
    @Suppress("unused")
    fun onMainMenuVisibilityChanged(visible: Boolean) {
        runOnUiThread {
            if (onMainMenu != visible) {
                onMainMenu = visible
                lastTapMs = 0L
                touchHud.onMainMenu = visible
                if (visible && sessionId != 0L) {
                    if (nativeGetViewportRect(sessionId, vpRectBuf)) {
                        touchHud.updateViewportRect(vpRectBuf[0], vpRectBuf[1], vpRectBuf[2], vpRectBuf[3])
                    }
                    if (nativeGetLogoRect(sessionId, logoRectBuf)) {
                        touchHud.updateLogoRect(logoRectBuf[0], logoRectBuf[1], logoRectBuf[2], logoRectBuf[3])
                    }
                }
            }
        }
    }

    private val pollRunnable = object : Runnable {
        override fun run() {
            if (!pollingActive) return
            if (nativeLoaded && gameStarted && sessionId != 0L) {
                val mask = nativeGetUiState(sessionId)
                if ((mask and STATE_QUIT) != 0) {
                    val err = nativeGetLastError(sessionId)
                    gameStarted = false
                    pollingActive = false
                    if (!err.isNullOrBlank()) {
                        AlertDialog.Builder(this@MainActivity)
                            .setTitle("Worms World Party Error")
                            .setMessage(err)
                            .setPositiveButton("Close") { _, _ -> finish() }
                            .setCancelable(false)
                            .show()
                    } else {
                        finish()
                    }
                    return
                }
                val nowInMatch = (mask and STATE_IN_MATCH) != 0
                if (nowInMatch != inMatch) {
                    inMatch = nowInMatch
                    weaponPanelOpen = false
                    escMenuOpen = false
                    canSwitchWorm = false
                    targetingMode = false
                    userPannedCamera = false
                    touchHud.inMatch = nowInMatch
                    touchHud.weaponPanelOpen = false
                    touchHud.escMenuOpen = false
                    updateMatchControlsVisibility()
                    syncQuickMenuState()
                }
                targetingMode = nowInMatch && ((mask and STATE_TARGETING_MODE) != 0)
                val nowCanSwitch = nowInMatch && ((mask and STATE_CAN_SWITCH_WORM) != 0)
                if (nowCanSwitch != canSwitchWorm) {
                    canSwitchWorm = nowCanSwitch
                    syncQuickMenuState()
                }
                val nowWpOpen = nowInMatch && ((mask and STATE_WEAPON_PANEL_OPEN) != 0)
                if (nowWpOpen != weaponPanelOpen) {
                    weaponPanelOpen = nowWpOpen
                    touchHud.weaponPanelOpen = nowWpOpen
                    updateMatchControlsVisibility()
                }
                val nowEscOpen = nowInMatch && ((mask and STATE_ESC_MENU_OPEN) != 0)
                if (nowEscOpen != escMenuOpen) {
                    escMenuOpen = nowEscOpen
                    touchHud.escMenuOpen = nowEscOpen
                    updateMatchControlsVisibility()
                }
                if (nowWpOpen) {
                    if (nativeGetWeaponPanelRect(sessionId, wpRectBuf)) {
                        touchHud.updateWeaponPanelRect(wpRectBuf[0], wpRectBuf[1], wpRectBuf[2], wpRectBuf[3])
                    }
                }
                val nowOnMainMenu = !nowInMatch && ((mask and STATE_ON_MAIN_MENU) != 0)
                if (nowOnMainMenu != onMainMenu) {
                    onMainMenu = nowOnMainMenu
                    lastTapMs = 0L
                    touchHud.onMainMenu = nowOnMainMenu
                }
                if (nowOnMainMenu) {
                    if (nativeGetViewportRect(sessionId, vpRectBuf)) {
                        touchHud.updateViewportRect(vpRectBuf[0], vpRectBuf[1], vpRectBuf[2], vpRectBuf[3])
                    }
                    if (nativeGetLogoRect(sessionId, logoRectBuf)) {
                        touchHud.updateLogoRect(logoRectBuf[0], logoRectBuf[1], logoRectBuf[2], logoRectBuf[3])
                    }
                }
                val wantIme = (mask and STATE_IME_VISIBLE) != 0
                if (wantIme != imeActive) {
                    imeActive = wantIme
                    if (wantIme) showSoftKeyboard() else hideSoftKeyboard()
                }
                if (quickMenu.isExpanded) {
                    val nowMs = SystemClock.uptimeMillis()
                    if (nowMs - lastLanPollMs >= 500L) {
                        lastLanPollMs = nowMs
                        val nowLan = nativeIsLanActive(sessionId)
                        val nowRtt = if (nowLan) nativeGetLanRttMs(sessionId) else -1
                        if (nowLan != lanActive || nowRtt != lanRttMs) {
                            lanActive = nowLan
                            lanRttMs = nowRtt
                            syncQuickMenuState()
                        }
                    }
                }
            }
            uiHandler.postDelayed(this, 60L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        saveDir = File(filesDir, "wwp_save").apply { mkdirs() }
        loadPrefs()

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }

        rootFrame = FrameLayout(this)

        // 1. Native GLES2 game surface + automatic Android IME connection
        surfaceView = GameSurfaceView(
            this,
            onCommitText = { text ->
                for (ch in text) {
                    if (ch == '\n' || ch == '\r') {
                        tapKey(TouchHudView.VK_RETURN)
                    } else if (ch.code in 32..126) {
                        if (sessionId != 0L) nativeSendChar(sessionId, ch.code)
                    }
                }
            },
            onBackspace = {
                if (sessionId != 0L) {
                    tapKey(TouchHudView.VK_BACK)
                    nativeSendChar(sessionId, 8)
                }
            },
            onEnter = {
                tapKey(TouchHudView.VK_RETURN)
                hideSoftKeyboard()
            }
        )
        surfaceView.holder.addCallback(this)
        surfaceView.setOnTouchListener { _, event -> handleSurfaceTouch(event) }

        // 2. Right-hand 4 sleek icon orbs + Main Menu embedded credits & ANDROID logo stamp
        touchHud = TouchHudView(
            this,
            object : TouchHudView.Callbacks {
                override fun onKeyState(vk: Int, down: Boolean) {
                    if (down && vk == TouchHudView.VK_SPACE && userPannedCamera) {
                        refocusActiveWorm()
                    }
                    if (sessionId != 0L) nativeSendKey(sessionId, vk, down)
                }
                override fun onToggleWeaponPanel() {
                    toggleWeaponPanelInternal()
                }
                override fun onCloseWeaponPanel() {
                    if (weaponPanelOpen) toggleWeaponPanelInternal()
                }
                override fun onCycleFuse(): Int {
                    currentFuse = if (currentFuse >= 5) 1 else currentFuse + 1
                    tapKey('0'.code + currentFuse)
                    syncQuickMenuState()
                    return currentFuse
                }
            }
        ).apply {
            hudEnabled = this@MainActivity.hudEnabled
            currentFuse = this@MainActivity.currentFuse
        }

        // 3. Bottom-Left: Open-source RadialGamePad 2.0.0 virtual analog stick themed for Worms World Party
        val stickTheme = RadialGamePadTheme(
            normalColor = Color.argb(200, 56, 68, 86),
            pressedColor = Color.argb(242, 255, 214, 0),
            textColor = Color.WHITE
        )
        val leftStickCfg = RadialGamePadConfig(
            sockets = 4,
            primaryDial = PrimaryDialConfig.Stick(id = 1),
            secondaryDials = emptyList(),
            theme = stickTheme
        )
        leftStickPad = RadialGamePad(leftStickCfg, 16f, this).apply {
            alpha = 0.94f
            visibility = View.GONE
            addOnLayoutChangeListener { v, left, top, right, bottom, _, _, _, _ ->
                if (right > left && bottom > top) {
                    touchHud.updateJoystickRect(left.toFloat(), top.toFloat(), right.toFloat(), bottom.toFloat())
                }
            }
        }
        uiScope.launch {
            leftStickPad.events().collect { ev ->
                if (ev is Event.Direction) {
                    applyDirectionalAxes(ev.xAxis, ev.yAxis)
                }
            }
        }

        // 4. Right-edge auto-fading Quick Menu (Diner Dash FloatingMenuOverlay pattern)
        quickMenu = WwpQuickMenuOverlay(
            this,
            object : WwpQuickMenuOverlay.Callbacks {
                override fun onToggleAspectFill(aspectFill: Boolean) {
                    this@MainActivity.aspectFill = aspectFill
                    savePrefs()
                    pushDisplayOpts()
                }
                override fun onToggleMuted(muted: Boolean) {
                    this@MainActivity.muted = muted
                    savePrefs()
                    pushDisplayOpts()
                }
                override fun onToggleTouchControls(enabled: Boolean) {
                    hudEnabled = enabled
                    touchHud.hudEnabled = enabled
                    updateMatchControlsVisibility()
                    savePrefs()
                }
                override fun onToggleHideCursor(hidden: Boolean) {
                    hideCursor = hidden
                    savePrefs()
                    pushDisplayOpts()
                }
                override fun onPauseMatch() {
                    tapKey(TouchHudView.VK_ESCAPE)
                }
                override fun onFocusWorm() {
                    refocusActiveWorm()
                }
                override fun onSwitchWorm() {
                    tapKey(TouchHudView.VK_TAB)
                }
                override fun onSelectFuse(seconds: Int) {
                    currentFuse = seconds.coerceIn(1, 5)
                    touchHud.currentFuse = currentFuse
                    tapKey('0'.code + currentFuse)
                }
                override fun onQuitToMenu() {
                    showQuitToMenuConfirmation()
                }
                override fun onRequestExit() {
                    showExitConfirmation()
                }
                override fun onMenuDismissed() {
                    applyImmersiveFullscreen()
                }
            }
        )
        syncQuickMenuState()

        val match = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        )
        rootFrame.addView(surfaceView, match)
        rootFrame.addView(touchHud, match)
        rootFrame.addView(
            leftStickPad,
            FrameLayout.LayoutParams(dp(168), dp(168), Gravity.BOTTOM or Gravity.START).apply {
                marginStart = dp(18)
                bottomMargin = dp(16)
            }
        )
        rootFrame.addView(quickMenu, match)
        setContentView(rootFrame)
        applyImmersiveFullscreen()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback = OnBackInvokedCallback { handleBackAction() }
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                backCallback!!
            )
        }

        if (!nativeLoaded) {
            AlertDialog.Builder(this)
                .setTitle("Native Load Error")
                .setMessage(nativeLoadError ?: "Failed to load libwormsworldparty.so")
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
        }
    }

    private fun updateMatchControlsVisibility() {
        val show = inMatch && hudEnabled && !weaponPanelOpen && !escMenuOpen
        leftStickPad.visibility = if (show) View.VISIBLE else View.GONE
        if (!show) releaseAllStickKeys()
    }

    private fun toggleWeaponPanelInternal() {
        if (sessionId == 0L) return
        touchHud.releaseAllHeldKeys()
        val packed = nativeGetFramebufferSize(sessionId)
        val cx = ((packed ushr 16) and 0xFFFF) / 2
        val cy = (packed and 0xFFFF) / 2
        nativeSendMouseButton(sessionId, BTN_RIGHT, true, cx, cy)
        uiHandler.postDelayed({
            if (sessionId != 0L) nativeSendMouseButton(sessionId, BTN_RIGHT, false, cx, cy)
        }, 45L)
    }

    private fun mapWeaponPanelPoint(sx: Float, sy: Float): Pair<Int, Int>? {
        if (sessionId == 0L) return null
        if (!nativeGetWeaponPanelRect(sessionId, wpRectBuf)) return null
        val dstL = wpRectBuf[0]; val dstT = wpRectBuf[1]
        val dstR = wpRectBuf[2]; val dstB = wpRectBuf[3]
        val srcL = wpRectBuf[4]; val srcT = wpRectBuf[5]
        val srcR = wpRectBuf[6]; val srcB = wpRectBuf[7]
        val dstW = dstR - dstL; val dstH = dstB - dstT
        val srcW = srcR - srcL; val srcH = srcB - srcT
        if (dstW <= 1f || dstH <= 1f || srcW <= 1f || srcH <= 1f) return null
        if (sx < dstL || sx > dstR || sy < dstT || sy > dstB) return null
        val nx = ((sx - dstL) / dstW).coerceIn(0f, 1f)
        val ny = ((sy - dstT) / dstH).coerceIn(0f, 1f)
        val gx = (srcL + nx * (srcW - 1f)).roundToInt()
        val gy = (srcT + ny * (srcH - 1f)).roundToInt()
        return gx to gy
    }

    private fun refocusActiveWorm() {
        if (sessionId == 0L || !inMatch) return
        userPannedCamera = false
        nativeRefocusCamera(sessionId)
        tapKey(TouchHudView.VK_HOME)
    }

    private fun getLocalWifiIp(): String? {
        return runCatching {
            val ifaces = NetworkInterface.getNetworkInterfaces() ?: return null
            var fallback: String? = null
            while (ifaces.hasMoreElements()) {
                val nif = ifaces.nextElement()
                if (!nif.isUp || nif.isLoopback) continue
                val addrs = nif.inetAddresses
                while (addrs.hasMoreElements()) {
                    val addr = addrs.nextElement()
                    if (addr is Inet4Address && !addr.isLoopbackAddress) {
                        val ip = addr.hostAddress ?: continue
                        if (nif.name.startsWith("wlan") || nif.name.startsWith("eth") ||
                            nif.name.startsWith("ap") || nif.name.startsWith("swlan")) {
                            return ip
                        }
                        if (fallback == null) fallback = ip
                    }
                }
            }
            fallback
        }.getOrNull()
    }

    private fun acquireNetworkLocks() {
        runCatching {
            val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            if (multicastLock == null) {
                multicastLock = wm?.createMulticastLock("wwp_wifi_lan")?.apply {
                    setReferenceCounted(false)
                }
            }
            if (multicastLock?.isHeld == false) multicastLock?.acquire()
            if (wifiLock == null) {
                val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                } else {
                    @Suppress("DEPRECATION")
                    WifiManager.WIFI_MODE_FULL_HIGH_PERF
                }
                wifiLock = wm?.createWifiLock(mode, "wwp_wifi_low_latency")?.apply {
                    setReferenceCounted(false)
                }
            }
            if (wifiLock?.isHeld == false) wifiLock?.acquire()
        }
    }

    private fun releaseNetworkLocks() {
        runCatching {
            if (multicastLock?.isHeld == true) multicastLock?.release()
        }
        runCatching {
            if (wifiLock?.isHeld == true) wifiLock?.release()
        }
    }

    private fun syncQuickMenuState() {
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            lanActive = nativeIsLanActive(sessionId)
            lanRttMs = if (lanActive) nativeGetLanRttMs(sessionId) else -1
        } else {
            lanActive = false
            lanRttMs = -1
        }
        quickMenu.updateState(
            WwpQuickMenuOverlay.State(
                inMatch = inMatch,
                canSwitchWorm = canSwitchWorm,
                aspectFill = aspectFill,
                muted = muted,
                touchControls = hudEnabled,
                hideCursor = hideCursor,
                fuseSeconds = currentFuse,
                wifiIp = getLocalWifiIp(),
                lanActive = lanActive,
                lanRttMs = lanRttMs
            )
        )
    }

    /**
     * Converts smooth [-1..1] stick axes into crisp Worms World Party arrow keys:
     * - 0.22 deadzone prevents drift
     * - Widened vertical Aim cone (|y| >= 0.22 && |y| > |x| * 0.72) so aiming crosshair up/down
     *   never accidentally turns or walks the worm!
     * - True diagonal (both horizontal + vertical) when both axes exceed 0.56 (Jetpack / Ninja Rope)
     * - Automatically snaps camera back to the active worm (VK_HOME) if the player panned away
     */
    private fun applyDirectionalAxes(x: Float, y: Float) {
        if (!inMatch || sessionId == 0L) {
            releaseAllStickKeys()
            return
        }
        val dz = 0.22f
        val diagThreshold = 0.56f
        val ax = abs(x)
        val ay = abs(y)

        if ((ax >= dz || ay >= dz) && userPannedCamera && (!targetingMode || ay >= dz)) {
            refocusActiveWorm()
        }

        val wantL: Boolean
        val wantR: Boolean
        val wantU: Boolean
        val wantD: Boolean

        if (ax < dz && ay < dz) {
            wantL = false; wantR = false; wantU = false; wantD = false
        } else if (ax >= diagThreshold && ay >= diagThreshold) {
            wantL = x < 0f; wantR = x > 0f
            wantU = y < 0f; wantD = y > 0f
        } else if (ay >= dz && ay > ax * 0.72f) {
            // Dedicated vertical Aim cone: adjust crosshair elevation cleanly without walking!
            wantL = false; wantR = false
            wantU = y < 0f; wantD = y > 0f
        } else {
            wantL = x <= -dz; wantR = x >= dz
            wantU = false; wantD = false
        }

        if (wantL != stickLeft) { stickLeft = wantL; nativeSendKey(sessionId, TouchHudView.VK_LEFT, wantL) }
        if (wantR != stickRight) { stickRight = wantR; nativeSendKey(sessionId, TouchHudView.VK_RIGHT, wantR) }
        if (wantU != stickUp) { stickUp = wantU; nativeSendKey(sessionId, TouchHudView.VK_UP, wantU) }
        if (wantD != stickDown) { stickDown = wantD; nativeSendKey(sessionId, TouchHudView.VK_DOWN, wantD) }
    }

    private fun releaseAllStickKeys() {
        if (sessionId == 0L) {
            stickLeft = false; stickRight = false; stickUp = false; stickDown = false
            return
        }
        if (stickLeft) { stickLeft = false; nativeSendKey(sessionId, TouchHudView.VK_LEFT, false) }
        if (stickRight) { stickRight = false; nativeSendKey(sessionId, TouchHudView.VK_RIGHT, false) }
        if (stickUp) { stickUp = false; nativeSendKey(sessionId, TouchHudView.VK_UP, false) }
        if (stickDown) { stickDown = false; nativeSendKey(sessionId, TouchHudView.VK_DOWN, false) }
    }

    private fun tapKey(vk: Int) {
        if (sessionId == 0L) return
        nativeSendKey(sessionId, vk, true)
        uiHandler.postDelayed({
            if (sessionId != 0L) nativeSendKey(sessionId, vk, false)
        }, 40L)
    }

    private fun mapPoint(sx: Float, sy: Float): Pair<Int, Int> {
        val packed = nativeMapTouch(sessionId, sx, sy)
        val gx = (packed ushr 16) and 0xFFFF
        val gy = packed and 0xFFFF
        return gx to gy
    }

    private fun cancelLongPress() {
        longPressRunnable?.let { uiHandler.removeCallbacks(it) }
        longPressRunnable = null
    }

    private fun panCameraByDelta(dxSurfPx: Float, dySurfPx: Float) {
        if (sessionId == 0L) return
        userPannedCamera = true
        nativePanCamera(sessionId, dxSurfPx, dySurfPx)
    }

    private fun handleSurfaceTouch(event: MotionEvent): Boolean {
        if (!nativeLoaded || !gameStarted || sessionId == 0L) return false
        quickMenu.notifyUserActivity()
        val action = event.actionMasked
        val density = resources.displayMetrics.density

        // Two-finger gestures: quick 2-finger tap = right-click (weapon panel / context);
        // 2-finger drag = smooth camera pan (always re-centers on release)!
        if (event.pointerCount >= 2) {
            cancelLongPress()
            if (!twoFingerGesture) {
                twoFingerGesture = true
                if (activePointerId != MotionEvent.INVALID_POINTER_ID) {
                    if (!inMatch && !longPressTriggered) {
                        val (gx, gy) = mapPoint(event.getX(0), event.getY(0))
                        nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                    }
                    activePointerId = MotionEvent.INVALID_POINTER_ID
                    touchIsPanning = false
                }
                twoFingerDownMs = SystemClock.uptimeMillis()
                twoFingerStartX = (event.getX(0) + event.getX(1)) * 0.5f
                twoFingerStartY = (event.getY(0) + event.getY(1)) * 0.5f
                lastPanX = twoFingerStartX
                lastPanY = twoFingerStartY
            } else if (action == MotionEvent.ACTION_MOVE) {
                val mx = (event.getX(0) + event.getX(1)) * 0.5f
                val my = (event.getY(0) + event.getY(1)) * 0.5f
                if (inMatch) {
                    panCameraByDelta(mx - lastPanX, my - lastPanY)
                    lastPanX = mx
                    lastPanY = my
                } else {
                    val (gx, gy) = mapPoint(mx, my)
                    nativeSendMouseMove(sessionId, gx, gy)
                }
            } else if (action == MotionEvent.ACTION_POINTER_UP && event.pointerCount == 2) {
                val mx = (event.getX(0) + event.getX(1)) * 0.5f
                val my = (event.getY(0) + event.getY(1)) * 0.5f
                val dt = SystemClock.uptimeMillis() - twoFingerDownMs
                val dist = hypot(mx - twoFingerStartX, my - twoFingerStartY)
                if (dt < 260L && dist < 36f * density) {
                    if (inMatch) {
                        toggleWeaponPanelInternal()
                    } else {
                        val (gx, gy) = mapPoint(mx, my)
                        nativeSendMouseButton(sessionId, BTN_RIGHT, true, gx, gy)
                        uiHandler.postDelayed({
                            if (sessionId != 0L) nativeSendMouseButton(sessionId, BTN_RIGHT, false, gx, gy)
                        }, 45L)
                    }
                }
            }
            return true
        }

        if (twoFingerGesture) {
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                twoFingerGesture = false
            }
            return true
        }

        // ---- LIVE MATCH TOUCH: magnified Weapon Panel selection OR drift-free camera pan + double-tap VK_HOME ----
        if (inMatch) {
            if (weaponPanelOpen) {
                when (action) {
                    MotionEvent.ACTION_DOWN -> {
                        activePointerId = event.getPointerId(0)
                        touchDownX = event.x
                        touchDownY = event.y
                        touchDownMs = SystemClock.uptimeMillis()
                        touchIsPanning = false
                        // Live hover preview: immediately snap WA's red Weapon Panel cursor to the touched slot
                        mapWeaponPanelPoint(event.x, event.y)?.let { (gx, gy) ->
                            nativeSendMouseMove(sessionId, gx, gy)
                        }
                        return true
                    }
                    MotionEvent.ACTION_MOVE -> {
                        val idx = event.findPointerIndex(activePointerId)
                        if (idx >= 0) {
                            mapWeaponPanelPoint(event.getX(idx), event.getY(idx))?.let { (gx, gy) ->
                                nativeSendMouseMove(sessionId, gx, gy)
                            }
                        }
                        return true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        val idx = event.findPointerIndex(activePointerId)
                        if (idx >= 0 && action == MotionEvent.ACTION_UP) {
                            val sx = event.getX(idx)
                            val sy = event.getY(idx)
                            val mapped = mapWeaponPanelPoint(sx, sy)
                            if (mapped != null) {
                                val (gx, gy) = mapped
                                surfaceView.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                                nativeSendMouseMove(sessionId, gx, gy)
                                nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                                uiHandler.postDelayed({
                                    if (sessionId != 0L) {
                                        nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                                    }
                                }, 45L)
                            } else {
                                // Tapping the dimmed battlefield outside the magnified Weapon Panel cleanly dismisses it
                                toggleWeaponPanelInternal()
                            }
                        }
                        activePointerId = MotionEvent.INVALID_POINTER_ID
                        touchIsPanning = false
                        return true
                    }
                }
                return true
            }

            if (escMenuOpen) {
                // Direct 1-tap buttons + live Volume slider dragging on WWP's native Esc Pause / Confirm menu.
                // Confirm Popup (state == 2) uses hover-on-DOWN + clean click-on-UP so tapping
                // "Force Sudden Death" or "Quit The Game" never triggers default "No" during slide-in!
                when (action) {
                    MotionEvent.ACTION_DOWN -> {
                        activePointerId = event.getPointerId(0)
                        val hasRect = nativeGetEscMenuRect(sessionId, escRectBuf)
                        val curSt = if (hasRect) escRectBuf[4].roundToInt() else 0
                        val pad = 10f * density
                        val inside = hasRect &&
                            event.x >= escRectBuf[0] - pad && event.x <= escRectBuf[2] + pad &&
                            event.y >= escRectBuf[1] - pad && event.y <= escRectBuf[3] + pad
                        if (inside) {
                            escDragging = true
                            escDragState = curSt
                            val (gx, gy) = mapPoint(event.x, event.y)
                            surfaceView.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                            nativeSendMouseMove(sessionId, gx, gy)
                            // State 1 (Pause Menu) supports immediate press/drag for the Volume slider;
                            // State 2 (Confirm Popup) only hovers on DOWN and pulses click on UP!
                            if (curSt == 1) {
                                nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                            }
                        } else {
                            escDragging = false
                            escDragState = curSt
                        }
                        return true
                    }
                    MotionEvent.ACTION_MOVE -> {
                        val idx = event.findPointerIndex(activePointerId)
                        if (idx >= 0 && escDragging) {
                            val nowState = if (nativeGetEscMenuRect(sessionId, escRectBuf)) {
                                escRectBuf[4].roundToInt()
                            } else 0
                            val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                            if (nowState == escDragState && nowState != 0) {
                                nativeSendMouseMove(sessionId, gx, gy)
                            } else {
                                // State flipped (e.g., 1 -> 2 Confirm Popup opened!): release drag immediately
                                // and mark transition timestamp so lifting finger never dismisses the popup.
                                if (escDragState == 1) {
                                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                                }
                                if (nowState == 2) {
                                    escConfirmOpenedMs = SystemClock.uptimeMillis()
                                }
                                escDragging = false
                                escDragState = -1
                            }
                        }
                        return true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        val idx = event.findPointerIndex(activePointerId)
                        val sx = if (idx >= 0) event.getX(idx) else event.x
                        val sy = if (idx >= 0) event.getY(idx) else event.y
                        val nowHasRect = nativeGetEscMenuRect(sessionId, escRectBuf)
                        val nowState = if (nowHasRect) escRectBuf[4].roundToInt() else 0
                        if (nowState == 2 && escDragState == 1) {
                            escConfirmOpenedMs = SystemClock.uptimeMillis()
                        }
                        if (escDragging) {
                            val (gx, gy) = mapPoint(sx, sy)
                            if (escDragState == 1) {
                                nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                            } else if (escDragState == 2 && action == MotionEvent.ACTION_UP && nowState == 2) {
                                val pad = 10f * density
                                val stillInside = nowHasRect &&
                                    sx >= escRectBuf[0] - pad && sx <= escRectBuf[2] + pad &&
                                    sy >= escRectBuf[1] - pad && sy <= escRectBuf[3] + pad
                                if (stillInside) {
                                    nativeSendMouseMove(sessionId, gx, gy)
                                    nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                                    uiHandler.postDelayed({
                                        if (sessionId != 0L) {
                                            nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                                        }
                                    }, 45L)
                                }
                            }
                        } else if (action == MotionEvent.ACTION_UP && escDragState != -1) {
                            // Tapping empty space outside Esc panel cleanly resumes / goes back,
                            // EXCEPT during the first 350ms after Confirm Popup opens (prevents accidental dismiss)
                            val sinceConfirm = SystemClock.uptimeMillis() - escConfirmOpenedMs
                            if (nowState != 2 || sinceConfirm > 350L) {
                                tapKey(TouchHudView.VK_ESCAPE)
                            }
                        }
                        escDragging = false
                        escDragState = 0
                        activePointerId = MotionEvent.INVALID_POINTER_ID
                        return true
                    }
                }
                return true
            }

            when (action) {
                MotionEvent.ACTION_DOWN -> {
                    activePointerId = event.getPointerId(0)
                    touchDownX = event.x
                    touchDownY = event.y
                    lastPanX = event.x
                    lastPanY = event.y
                    touchDownMs = SystemClock.uptimeMillis()
                    touchIsPanning = false
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    val idx = event.findPointerIndex(activePointerId)
                    if (idx >= 0) {
                        val cx = event.getX(idx)
                        val cy = event.getY(idx)
                        if (!touchIsPanning) {
                            if (hypot(cx - touchDownX, cy - touchDownY) > 12f * density) {
                                touchIsPanning = true
                                panCameraByDelta(cx - lastPanX, cy - lastPanY)
                                lastPanX = cx
                                lastPanY = cy
                            }
                        } else {
                            panCameraByDelta(cx - lastPanX, cy - lastPanY)
                            lastPanX = cx
                            lastPanY = cy
                        }
                    }
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    val idx = event.findPointerIndex(activePointerId)
                    if (idx >= 0 && action == MotionEvent.ACTION_UP && !touchIsPanning) {
                        val sx = event.getX(idx)
                        val sy = event.getY(idx)
                        val now = SystemClock.uptimeMillis()
                        val dblDist = hypot(sx - lastTapX, sy - lastTapY)
                        val isDoubleTap = !targetingMode && (now - lastTapMs) < 300L && dblDist < 36f * density
                        lastTapMs = now
                        lastTapX = sx
                        lastTapY = sy

                        if (isDoubleTap) {
                            // Double-tap empty battlefield -> snap camera right back to active worm!
                            surfaceView.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                            refocusActiveWorm()
                        } else {
                            val (gx, gy) = mapPoint(sx, sy)
                            if (targetingMode) {
                                surfaceView.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                            }
                            nativeSendMouseMove(sessionId, gx, gy)
                            nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                            uiHandler.postDelayed({
                                if (sessionId != 0L) {
                                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                                }
                            }, 45L)
                        }
                    }
                    activePointerId = MotionEvent.INVALID_POINTER_ID
                    touchIsPanning = false
                    return true
                }
            }
            return false
        }

        // ---- FRONTEND MENU TOUCH: Single-tap Left-Click, Double-tap DblClk, Long-Press (380ms) Right-Click ----
        when (action) {
            MotionEvent.ACTION_DOWN -> {
                val pid = event.getPointerId(0)
                activePointerId = pid
                val sx = event.x
                val sy = event.y
                touchDownX = sx
                touchDownY = sy
                touchDownMs = SystemClock.uptimeMillis()
                longPressTriggered = false
                cancelLongPress()

                val (gx, gy) = mapPoint(sx, sy)

                // Instant Diner Dash-style auto-IME on Win32 EDIT fields
                val onEdit = nativeIsPointInEditField(sessionId, gx, gy)
                if (onEdit) {
                    imeActive = true
                    showSoftKeyboard()
                } else if (imeActive) {
                    imeActive = false
                    hideSoftKeyboard()
                }

                nativeSendMouseMove(sessionId, gx, gy)
                val now = SystemClock.uptimeMillis()
                val dblDist = hypot(sx - lastTapX, sy - lastTapY)
                val isDoubleTap = (now - lastTapMs) < 300L && dblDist < 32f * density
                lastTapMs = now
                lastTapX = sx
                lastTapY = sy
                if (isDoubleTap) {
                    nativeSendMouseDblClk(sessionId, BTN_LEFT, gx, gy)
                } else {
                    nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                    if (!onEdit) {
                        val lpRunnable = Runnable {
                            if (activePointerId == pid && !inMatch && sessionId != 0L) {
                                longPressTriggered = true
                                surfaceView.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                                // Cancel pending left hold cleanly off-button, then send Right-Click!
                                nativeSendMouseButton(sessionId, BTN_LEFT, false, 0, 0)
                                nativeSendMouseMove(sessionId, gx, gy)
                                nativeSendMouseButton(sessionId, BTN_RIGHT, true, gx, gy)
                                uiHandler.postDelayed({
                                    if (sessionId != 0L) nativeSendMouseButton(sessionId, BTN_RIGHT, false, gx, gy)
                                }, 45L)
                            }
                        }
                        longPressRunnable = lpRunnable
                        uiHandler.postDelayed(lpRunnable, 380L)
                    }
                }
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val idx = event.findPointerIndex(activePointerId)
                if (idx >= 0) {
                    val cx = event.getX(idx)
                    val cy = event.getY(idx)
                    if (hypot(cx - touchDownX, cy - touchDownY) > 12f * density) {
                        cancelLongPress()
                    }
                    if (!longPressTriggered) {
                        val (gx, gy) = mapPoint(cx, cy)
                        nativeSendMouseMove(sessionId, gx, gy)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                cancelLongPress()
                val idx = event.findPointerIndex(activePointerId)
                if (idx >= 0 && !longPressTriggered) {
                    val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                }
                activePointerId = MotionEvent.INVALID_POINTER_ID
                longPressTriggered = false
                return true
            }
        }
        return false
    }

    private var xinputButtons = 0

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if ((event.source and InputDevice.SOURCE_JOYSTICK) != 0 &&
            event.action == MotionEvent.ACTION_MOVE
        ) {
            val lx = event.getAxisValue(MotionEvent.AXIS_X)
            val ly = event.getAxisValue(MotionEvent.AXIS_Y)
            val rx = event.getAxisValue(MotionEvent.AXIS_Z)
            val ry = event.getAxisValue(MotionEvent.AXIS_RZ)
            val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
            val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
            val lt = (event.getAxisValue(MotionEvent.AXIS_LTRIGGER).coerceIn(0f, 1f) * 255f).roundToInt()
            val rt = (event.getAxisValue(MotionEvent.AXIS_RTRIGGER).coerceIn(0f, 1f) * 255f).roundToInt()
            val x = if (abs(hx) > abs(lx)) hx else lx
            val y = if (abs(hy) > abs(ly)) hy else ly
            applyDirectionalAxes(x, y)
            if (sessionId != 0L) {
                var btns = xinputButtons
                if (hx < -0.5f) btns = btns or 0x0004
                if (hx > 0.5f) btns = btns or 0x0008
                if (hy < -0.5f) btns = btns or 0x0001
                if (hy > 0.5f) btns = btns or 0x0002
                nativeSetXInputState(
                    sessionId, true, btns, lt, rt,
                    (lx.coerceIn(-1f, 1f) * 32767f).roundToInt(),
                    ((-ly).coerceIn(-1f, 1f) * 32767f).roundToInt(),
                    (rx.coerceIn(-1f, 1f) * 32767f).roundToInt(),
                    ((-ry).coerceIn(-1f, 1f) * 32767f).roundToInt()
                )
            }
            return true
        }
        return super.onGenericMotionEvent(event)
    }

    private fun androidKeyToXInputBit(kc: Int): Int = when (kc) {
        KeyEvent.KEYCODE_DPAD_UP -> 0x0001
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x0002
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x0004
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x0008
        KeyEvent.KEYCODE_BUTTON_START -> 0x0010
        KeyEvent.KEYCODE_BUTTON_SELECT -> 0x0020
        KeyEvent.KEYCODE_BUTTON_L1 -> 0x0100
        KeyEvent.KEYCODE_BUTTON_R1 -> 0x0200
        KeyEvent.KEYCODE_BUTTON_A -> 0x1000
        KeyEvent.KEYCODE_BUTTON_B -> 0x2000
        KeyEvent.KEYCODE_BUTTON_X -> 0x4000
        KeyEvent.KEYCODE_BUTTON_Y -> 0x8000
        else -> 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            handleBackAction()
            return true
        }
        val xbit = androidKeyToXInputBit(keyCode)
        if (xbit != 0 && sessionId != 0L) {
            xinputButtons = xinputButtons or xbit
            nativeSetXInputState(sessionId, true, xinputButtons, 0, 0, 0, 0, 0, 0)
        }
        val vk = androidKeyToVk(keyCode)
        if (vk != 0 && sessionId != 0L) {
            nativeSendKey(sessionId, vk, true)
            if (keyCode == KeyEvent.KEYCODE_DEL) {
                nativeSendChar(sessionId, 8)
            } else {
                val ch = event.unicodeChar
                if (ch in 32..126) nativeSendChar(sessionId, ch)
            }
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) return true
        val xbit = androidKeyToXInputBit(keyCode)
        if (xbit != 0 && sessionId != 0L) {
            xinputButtons = xinputButtons and xbit.inv()
            nativeSetXInputState(sessionId, true, xinputButtons, 0, 0, 0, 0, 0, 0)
        }
        val vk = androidKeyToVk(keyCode)
        if (vk != 0 && sessionId != 0L) {
            nativeSendKey(sessionId, vk, false)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun androidKeyToVk(kc: Int): Int = when (kc) {
        KeyEvent.KEYCODE_DPAD_LEFT -> TouchHudView.VK_LEFT
        KeyEvent.KEYCODE_DPAD_RIGHT -> TouchHudView.VK_RIGHT
        KeyEvent.KEYCODE_DPAD_UP -> TouchHudView.VK_UP
        KeyEvent.KEYCODE_DPAD_DOWN -> TouchHudView.VK_DOWN
        KeyEvent.KEYCODE_SPACE, KeyEvent.KEYCODE_BUTTON_A -> TouchHudView.VK_SPACE
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER, KeyEvent.KEYCODE_BUTTON_B -> TouchHudView.VK_RETURN
        KeyEvent.KEYCODE_DEL, KeyEvent.KEYCODE_BUTTON_X -> TouchHudView.VK_BACK
        KeyEvent.KEYCODE_TAB, KeyEvent.KEYCODE_BUTTON_Y -> TouchHudView.VK_TAB
        KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_BUTTON_START -> TouchHudView.VK_ESCAPE
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> '0'.code + (kc - KeyEvent.KEYCODE_0)
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 'A'.code + (kc - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> 0x70 + (kc - KeyEvent.KEYCODE_F1)
        else -> 0
    }

    @Suppress("DEPRECATION")
    override fun onBackPressed() {
        handleBackAction()
    }

    /**
     * Full Android Back hierarchy matching Diner Dash:
     * 1) Close Quick Menu if expanded
     * 2) Dismiss soft keyboard if visible
     * 3) In-match -> send Esc (opens WA Pause / Surrender / Quit Match dialog)
     * 4) Submenu -> send Esc (cleanly returns toward Main Menu)
     * 5) Main Menu -> clean "Exit Worms World Party?" confirmation dialog
     */
    private fun handleBackAction() {
        if (quickMenu.isExpanded) {
            quickMenu.close()
            return
        }
        if (imeActive) {
            imeActive = false
            hideSoftKeyboard()
            return
        }
        if (weaponPanelOpen) {
            toggleWeaponPanelInternal()
            return
        }
        if (inMatch || !onMainMenu) {
            tapKey(TouchHudView.VK_ESCAPE)
            return
        }
        showExitConfirmation()
    }

    private fun showQuitToMenuConfirmation() {
        if (!inMatch || sessionId == 0L) return
        if (exitDialog?.isShowing == true) return
        exitDialog = AlertDialog.Builder(this, android.R.style.Theme_Material_Dialog_Alert)
            .setTitle("Quit to Main Menu?")
            .setMessage("End the current match and return to the Worms World Party menu?")
            .setPositiveButton("Quit to Menu") { _, _ ->
                if (sessionId != 0L) {
                    touchHud.releaseAllHeldKeys()
                    releaseAllStickKeys()
                    nativeQuitMatchToMenu(sessionId)
                }
                applyImmersiveFullscreen()
            }
            .setNegativeButton("Stay in Match") { _, _ -> applyImmersiveFullscreen() }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun showExitConfirmation() {
        if (exitDialog?.isShowing == true) return
        val builder = AlertDialog.Builder(this, android.R.style.Theme_Material_Dialog_Alert)
            .setTitle("Exit Worms World Party?")
            .setMessage("Your teams, settings, and progress are saved automatically.")
            .setPositiveButton("Exit App") { _, _ ->
                if (sessionId != 0L) nativeRequestQuit(sessionId)
                finish()
            }
            .setNegativeButton("Cancel") { _, _ -> applyImmersiveFullscreen() }
            .setOnDismissListener { applyImmersiveFullscreen() }
        if (inMatch && sessionId != 0L) {
            builder.setNeutralButton("Quit to Menu") { _, _ ->
                if (sessionId != 0L) {
                    touchHud.releaseAllHeldKeys()
                    releaseAllStickKeys()
                    nativeQuitMatchToMenu(sessionId)
                }
                applyImmersiveFullscreen()
            }
        }
        exitDialog = builder.show()
    }

    private fun pushDisplayOpts() {
        if (sessionId != 0L) nativeSetDisplayOptions(sessionId, aspectFill, false, muted, hideCursor)
    }

    private fun showSoftKeyboard() {
        surfaceView.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.showSoftInput(surfaceView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboard() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.hideSoftInputFromWindow(surfaceView.windowToken, 0)
        applyImmersiveFullscreen()
    }

    private fun loadPrefs() {
        // WWP Remastered runs natively in crisp 16:9 HD 1280x720
        resW = 1280
        resH = 720
        val p = getSharedPreferences(PREFS, MODE_PRIVATE)
        aspectFill = p.getBoolean(KEY_ASPECT_FILL, false)
        muted = p.getBoolean(KEY_MUTED, false)
        hudEnabled = p.getBoolean(KEY_HUD_ENABLED, true)
        hideCursor = p.getBoolean(KEY_HIDE_CURSOR, true)
    }

    private fun savePrefs() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putInt(KEY_RES_W, resW)
            .putInt(KEY_RES_H, resH)
            .putBoolean(KEY_ASPECT_FILL, aspectFill)
            .putBoolean(KEY_MUTED, muted)
            .putBoolean(KEY_HUD_ENABLED, hudEnabled)
            .putBoolean(KEY_HIDE_CURSOR, hideCursor)
            .apply()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveFullscreen()
    }

    @Suppress("DEPRECATION")
    private fun applyImmersiveFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { c ->
                c.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                )
        }
    }

    private fun startPolling() {
        if (!pollingActive) {
            pollingActive = true
            uiHandler.postDelayed(pollRunnable, 100L)
        }
    }

    private fun stopPolling() {
        pollingActive = false
        uiHandler.removeCallbacks(pollRunnable)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        val rect = holder.surfaceFrame
        val w = rect.width().coerceAtLeast(1)
        val h = rect.height().coerceAtLeast(1)
        if (!gameStarted) {
            sessionId = nativeStartGame(
                assets, saveDir.absolutePath, holder.surface, w, h,
                resW, resH, aspectFill, false, muted, hideCursor
            )
            gameStarted = sessionId != 0L
            if (gameStarted) startPolling()
        } else if (sessionId != 0L) {
            nativeSurfaceCreated(sessionId, holder.surface, w, h)
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSurfaceChanged(sessionId, width, height)
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSurfaceDestroyed(sessionId)
        }
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveFullscreen()
        WwpLanKeepAliveService.stop(this)
        acquireNetworkLocks()
        syncQuickMenuState()
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSetPaused(sessionId, false)
            startPolling()
        }
    }

    override fun onPause() {
        super.onPause()
        stopPolling()
        cancelLongPress()
        touchHud.releaseAllHeldKeys()
        releaseAllStickKeys()
        if (imeActive) {
            imeActive = false
            hideSoftKeyboard()
        }
        val keepLanAlive = nativeLoaded && gameStarted && sessionId != 0L && nativeIsLanActive(sessionId)
        if (keepLanAlive) {
            // Active Wi-Fi LAN session: keep network locks & quiet Foreground Service so
            // Android doesn't throttle sockets while minimized (auto-cleared on resume/exit).
            WwpLanKeepAliveService.start(this)
        } else {
            WwpLanKeepAliveService.stop(this)
            releaseNetworkLocks()
        }
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSetPaused(sessionId, true)
        }
    }

    override fun onDestroy() {
        stopPolling()
        cancelLongPress()
        WwpLanKeepAliveService.stop(this)
        releaseNetworkLocks()
        uiScope.cancel()
        exitDialog?.dismiss()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && backCallback != null) {
            onBackInvokedDispatcher.unregisterOnBackInvokedCallback(backCallback!!)
        }
        if (isFinishing && nativeLoaded) {
            if (sessionId != 0L) nativeRequestQuit(sessionId)
            nativeShutdown()
            sessionId = 0L
            gameStarted = false
        }
        super.onDestroy()
    }
}

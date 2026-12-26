package com.wormsworldparty.recomp

import android.animation.ObjectAnimator
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.animation.DecelerateInterpolator
import android.view.animation.PathInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.math.roundToInt

/**
 * Auto-fading right-edge quick menu for Worms World Party, modeled on Diner Dash Collection's
 * FloatingMenuOverlay with Worms tactical dark-slate & radiation-yellow accents.
 *
 * - 48x56dp touch hit zone on the peeking right-edge pill handle (fades to 0.28f after 3s idle)
 * - Concentric radii (20dp drawer, 12dp padding, 10dp rows, 8dp pills)
 * - 0.96f press scale over 150ms ease-out; 260ms enter / 150ms exit with reduced-motion fallback
 * - Flattened to essential settings only (no manual keyboard toggle; auto-IME handles all EDIT boxes)
 */
class WwpQuickMenuOverlay(
    context: Context,
    private val callbacks: Callbacks
) : FrameLayout(context) {

    interface Callbacks {
        fun onToggleAspectFill(aspectFill: Boolean)
        fun onToggleMuted(muted: Boolean)
        fun onToggleTouchControls(enabled: Boolean)
        fun onToggleHideCursor(hidden: Boolean)
        fun onPauseMatch()
        fun onFocusWorm()
        fun onSwitchWorm()
        fun onSelectFuse(seconds: Int)
        fun onQuitToMenu()
        fun onRequestExit()
        fun onMenuDismissed()
    }

    data class State(
        val inMatch: Boolean = false,
        val canSwitchWorm: Boolean = false,
        val aspectFill: Boolean = false,
        val muted: Boolean = false,
        val touchControls: Boolean = true,
        val hideCursor: Boolean = true,
        val fuseSeconds: Int = 3,
        val wifiIp: String? = null,
        val lanActive: Boolean = false,
        val lanRttMs: Int = -1
    )

    private object Tokens {
        const val SURFACE_OVERLAY = 0xF2141920.toInt()
        const val SURFACE_ROW = 0xFF1F2630.toInt()
        const val SURFACE_DANGER_ROW = 0xFF341E22.toInt()
        const val SURFACE_HANDLE = 0xE61B222C.toInt()
        const val BORDER_SUBTLE = 0x2EFFFFFF
        const val BORDER_DANGER = 0x55E5484D
        const val TEXT_PRIMARY = 0xFFF4F6F8.toInt()
        const val TEXT_SECONDARY = 0xFFAAB4C0.toInt()
        const val TEXT_ON_ACCENT = 0xFF11151A.toInt()
        const val TEXT_DANGER = 0xFFFFB4B4.toInt()
        const val ACCENT_YELLOW = 0xFFFFD600.toInt()
        const val ACCENT_PILL_OFF = 0xFF303946.toInt()
        const val SCRIM = 0x66000000
    }

    private val density = resources.displayMetrics.density
    private val uiHandler = Handler(Looper.getMainLooper())
    private val enterCurve = PathInterpolator(0.2f, 0f, 0f, 1f)
    private val exitCurve = DecelerateInterpolator()

    private var state = State()
    private var expanded = false
    private var rightInsetPx = 0
    private var topInsetPx = 0
    private var bottomInsetPx = 0

    private val scrimView: View
    private val handleTouchZone: FrameLayout
    private val handlePill: TextView
    private val drawerContainer: FrameLayout
    private val drawerWidthPx = dp(264)

    private val fuseButtons = mutableListOf<Pair<TextView, Int>>()
    private val rowDisplayMode: ToggleRow
    private val rowMuteAudio: ToggleRow
    private val rowTouchControls: ToggleRow
    private val rowHideCursor: ToggleRow
    private val wifiIpRow: LinearLayout
    private val wifiIpValue: TextView
    private val wifiCopyBadge: TextView
    private val lanPingBadge: TextView
    private val lanPingBg: GradientDrawable
    private val matchSection: LinearLayout
    private val switchWormRow: View

    private val idleFadeRunnable = Runnable {
        if (!expanded) {
            animateHandleAlpha(0.28f, 300L)
        }
    }

    val isExpanded: Boolean get() = expanded

    init {
        clipChildren = false
        clipToPadding = false

        scrimView = View(context).apply {
            setBackgroundColor(Tokens.SCRIM)
            visibility = View.GONE
            alpha = 0f
            contentDescription = "Close quick menu"
            setOnClickListener { close() }
        }
        addView(scrimView, LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))

        handlePill = TextView(context).apply {
            text = "‹"
            setTextColor(Tokens.ACCENT_YELLOW)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 18f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(Tokens.SURFACE_HANDLE)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
                val r = dp(12).toFloat()
                cornerRadii = floatArrayOf(r, r, 0f, 0f, 0f, 0f, r, r)
            }
        }
        handleTouchZone = FrameLayout(context).apply {
            contentDescription = "Open Worms World Party quick menu"
            isClickable = true
            isFocusable = true
            addView(
                handlePill,
                LayoutParams(dp(20), dp(48), Gravity.END or Gravity.CENTER_VERTICAL)
            )
            attachPressScale(this)
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                open()
            }
        }
        addView(
            handleTouchZone,
            LayoutParams(dp(48), dp(56), Gravity.END or Gravity.CENTER_VERTICAL)
        )

        drawerContainer = FrameLayout(context).apply {
            visibility = View.GONE
            alpha = 0f
            elevation = dp(10).toFloat()
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(20).toFloat()
                setColor(Tokens.SURFACE_OVERLAY)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
            }
            setPadding(dp(12), dp(12), dp(12), dp(12))
            isClickable = true
        }

        val scroll = ScrollView(context).apply {
            overScrollMode = View.OVER_SCROLL_NEVER
            isVerticalScrollBarEnabled = false
        }
        val list = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
        }

        // Header
        val header = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(4), dp(2), dp(2), dp(10))
        }
        val title = TextView(context).apply {
            text = "Quick menu"
            setTextColor(Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            typeface = Typeface.DEFAULT_BOLD
        }
        lanPingBg = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(8).toFloat()
            setColor(0x2238BDF8)
            setStroke(dp(1), 0x6638BDF8)
        }
        lanPingBadge = TextView(context).apply {
            text = "LAN"
            setTextColor(0xFF7DD3FC.toInt())
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            typeface = Typeface.DEFAULT_BOLD
            fontFeatureSettings = "tnum"
            setPadding(dp(7), dp(3), dp(7), dp(3))
            background = lanPingBg
            visibility = View.GONE
        }
        val closeBtn = TextView(context).apply {
            text = "✕"
            contentDescription = "Close quick menu"
            setTextColor(Tokens.TEXT_SECONDARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            gravity = Gravity.CENTER
            background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setColor(Tokens.SURFACE_ROW)
            }
            attachPressScale(this)
            setOnClickListener { close() }
        }
        header.addView(title, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        header.addView(
            lanPingBadge,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                marginEnd = dp(8)
            }
        )
        header.addView(closeBtn, LinearLayout.LayoutParams(dp(34), dp(34)))
        list.addView(header)

        // Section 1: Display & Audio (flattened to working, instant controls only)
        list.addView(makeSectionLabel("Display & audio", topPadDp = 2))

        rowDisplayMode = ToggleRow("Display mode", onLabel = "FILL", offLabel = "FIT") {
            val next = !state.aspectFill
            state = state.copy(aspectFill = next)
            callbacks.onToggleAspectFill(next)
            renderState()
        }.also { list.addView(it.view, rowLp()) }

        rowMuteAudio = ToggleRow("Mute audio") {
            val next = !state.muted
            state = state.copy(muted = next)
            callbacks.onToggleMuted(next)
            renderState()
        }.also { list.addView(it.view, rowLp()) }

        rowTouchControls = ToggleRow("Touch controls") {
            val next = !state.touchControls
            state = state.copy(touchControls = next)
            callbacks.onToggleTouchControls(next)
            renderState()
        }.also { list.addView(it.view, rowLp()) }

        rowHideCursor = ToggleRow("Hide cursor") {
            val next = !state.hideCursor
            state = state.copy(hideCursor = next)
            callbacks.onToggleHideCursor(next)
            renderState()
        }.also { list.addView(it.view, rowLp()) }

        // Tap-to-copy local Wi-Fi IPv4 badge for Wi-Fi / LAN multiplayer hosting
        wifiIpValue = TextView(context).apply {
            setTextColor(Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f)
            typeface = Typeface.DEFAULT_BOLD
            fontFeatureSettings = "tnum"
        }
        wifiCopyBadge = TextView(context).apply {
            text = "COPY"
            setTextColor(Tokens.TEXT_ON_ACCENT)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            minWidth = dp(44)
            setPadding(dp(8), dp(4), dp(8), dp(4))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(8).toFloat()
                setColor(Tokens.ACCENT_YELLOW)
            }
        }
        val wifiCol = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            addView(TextView(context).apply {
                text = "Wi-Fi LAN IP"
                setTextColor(Tokens.TEXT_SECONDARY)
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f)
                typeface = Typeface.DEFAULT_BOLD
            })
            addView(wifiIpValue)
        }
        wifiIpRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(44)
            setPadding(dp(12), dp(7), dp(10), dp(7))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(10).toFloat()
                setColor(Tokens.SURFACE_ROW)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
            }
            addView(wifiCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            addView(wifiCopyBadge, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            isClickable = true
            isFocusable = true
            visibility = View.GONE
            attachPressScale(this)
            setOnClickListener {
                val ip = state.wifiIp ?: return@setOnClickListener
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                cm?.setPrimaryClip(ClipData.newPlainText("Worms Wi-Fi IP", ip))
                wifiCopyBadge.text = "COPIED"
                uiHandler.postDelayed({ wifiCopyBadge.text = "COPY" }, 1500L)
            }
        }
        list.addView(wifiIpRow, rowLp())

        // Section 2: Match controls (ONLY shown during live match!)
        matchSection = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        matchSection.addView(makeSectionLabel("Match controls", topPadDp = 10))
        matchSection.addView(ActionRow("Focus my worm") {
            close()
            callbacks.onFocusWorm()
        }.view, rowLp())
        matchSection.addView(ActionRow("Pause / Match menu") {
            close()
            callbacks.onPauseMatch()
        }.view, rowLp())
        switchWormRow = ActionRow("Switch worm") {
            close()
            callbacks.onSwitchWorm()
        }.view.also {
            it.visibility = View.GONE
            matchSection.addView(it, rowLp())
        }

        // Grenade fuse 1s-5s compact segmented selector
        val fuseCard = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(10), dp(8), dp(10), dp(8))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(10).toFloat()
                setColor(Tokens.SURFACE_ROW)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
            }
        }
        val fuseHeader = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(2), 0, dp(2), dp(6))
        }
        fuseHeader.addView(TextView(context).apply {
            text = "Grenade fuse"
            setTextColor(Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f)
            typeface = Typeface.DEFAULT_BOLD
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        fuseHeader.addView(TextView(context).apply {
            text = "Timed weapons"
            setTextColor(Tokens.TEXT_SECONDARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f)
        })
        fuseCard.addView(fuseHeader)
        val fuseRow = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
        for (sec in 1..5) {
            val tv = TextView(context).apply {
                text = "${sec}s"
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f)
                typeface = Typeface.DEFAULT_BOLD
                gravity = Gravity.CENTER
                minHeight = dp(32)
                isClickable = true
                isFocusable = true
                attachPressScale(this)
                setOnClickListener {
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                    state = state.copy(fuseSeconds = sec)
                    callbacks.onSelectFuse(sec)
                    renderState()
                    close()
                }
            }
            val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (sec > 1) marginStart = dp(4)
            }
            fuseRow.addView(tv, lp)
            fuseButtons.add(tv to sec)
        }
        fuseCard.addView(fuseRow)
        matchSection.addView(fuseCard, rowLp())
        matchSection.addView(ActionRow("Quit to menu", danger = true) {
            close()
            callbacks.onQuitToMenu()
        }.view, rowLp())
        list.addView(matchSection)

        // Footer: Exit app
        val exitRow = ActionRow("Exit app", danger = true) {
            close()
            callbacks.onRequestExit()
        }
        list.addView(exitRow.view, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(10) })

        scroll.addView(list, LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        drawerContainer.addView(scroll, LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))

        val drawerLp = LayoutParams(drawerWidthPx, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.END or Gravity.CENTER_VERTICAL).apply {
            marginEnd = dp(12)
            topMargin = dp(12)
            bottomMargin = dp(12)
        }
        addView(drawerContainer, drawerLp)

        renderState()
        scheduleIdleFade()
    }

    override fun onApplyWindowInsets(insets: WindowInsets): WindowInsets {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            insets.displayCutout?.let { c ->
                rightInsetPx = c.safeInsetRight
                topInsetPx = c.safeInsetTop
                bottomInsetPx = c.safeInsetBottom
            }
        }
        (handleTouchZone.layoutParams as? LayoutParams)?.let { lp ->
            lp.marginEnd = rightInsetPx
            handleTouchZone.layoutParams = lp
        }
        (drawerContainer.layoutParams as? LayoutParams)?.let { lp ->
            lp.marginEnd = rightInsetPx + dp(12)
            lp.topMargin = topInsetPx + dp(12)
            lp.bottomMargin = bottomInsetPx + dp(12)
            drawerContainer.layoutParams = lp
        }
        return super.onApplyWindowInsets(insets)
    }

    fun updateState(newState: State) {
        if (state == newState) return
        state = newState
        renderState()
    }

    fun notifyUserActivity() {
        if (!expanded) {
            uiHandler.removeCallbacks(idleFadeRunnable)
            uiHandler.postDelayed(idleFadeRunnable, 3000L)
        }
    }

    fun open() {
        if (expanded) return
        expanded = true
        uiHandler.removeCallbacks(idleFadeRunnable)
        handleTouchZone.visibility = View.GONE
        scrimView.visibility = View.VISIBLE
        drawerContainer.visibility = View.VISIBLE

        if (isReducedMotion()) {
            scrimView.alpha = 1f
            drawerContainer.translationX = 0f
            drawerContainer.alpha = 1f
        } else {
            scrimView.alpha = 0f
            scrimView.animate().alpha(1f).setDuration(200L).start()
            drawerContainer.alpha = 0f
            drawerContainer.translationX = dp(24).toFloat()
            drawerContainer.animate()
                .alpha(1f)
                .translationX(0f)
                .setDuration(260L)
                .setInterpolator(enterCurve)
                .start()
        }
    }

    fun close() {
        if (!expanded) return
        expanded = false
        if (isReducedMotion()) {
            scrimView.visibility = View.GONE
            drawerContainer.visibility = View.GONE
            handleTouchZone.visibility = View.VISIBLE
            handleTouchZone.alpha = 0.85f
            scheduleIdleFade()
            callbacks.onMenuDismissed()
        } else {
            scrimView.animate().alpha(0f).setDuration(150L).withEndAction {
                scrimView.visibility = View.GONE
            }.start()
            drawerContainer.animate()
                .alpha(0f)
                .translationX(dp(16).toFloat())
                .setDuration(150L)
                .setInterpolator(exitCurve)
                .withEndAction {
                    drawerContainer.visibility = View.GONE
                    handleTouchZone.visibility = View.VISIBLE
                    handleTouchZone.alpha = 0.85f
                    scheduleIdleFade()
                    callbacks.onMenuDismissed()
                }
                .start()
        }
    }

    private fun scheduleIdleFade() {
        uiHandler.removeCallbacks(idleFadeRunnable)
        uiHandler.postDelayed(idleFadeRunnable, 3000L)
    }

    private fun animateHandleAlpha(target: Float, durMs: Long) {
        if (isReducedMotion()) {
            handleTouchZone.alpha = target
        } else {
            ObjectAnimator.ofFloat(handleTouchZone, View.ALPHA, target).apply {
                duration = durMs
                start()
            }
        }
    }

    private fun isReducedMotion(): Boolean {
        val scale = runCatching {
            Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f)
        }.getOrDefault(1f)
        return scale == 0f
    }

    private fun styleSegmentPill(tv: TextView, active: Boolean) {
        tv.setTextColor(if (active) Tokens.TEXT_ON_ACCENT else Tokens.TEXT_PRIMARY)
        tv.background = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(8).toFloat()
            setColor(if (active) Tokens.ACCENT_YELLOW else Tokens.ACCENT_PILL_OFF)
        }
    }

    private fun renderState() {
        rowDisplayMode.setChecked(state.aspectFill)
        rowMuteAudio.setChecked(state.muted)
        rowTouchControls.setChecked(state.touchControls)
        rowHideCursor.setChecked(state.hideCursor)

        val ip = state.wifiIp
        if (!ip.isNullOrBlank()) {
            wifiIpRow.visibility = View.VISIBLE
            wifiIpValue.text = ip
            wifiIpRow.contentDescription = "Copy Wi-Fi LAN IP $ip"
        } else {
            wifiIpRow.visibility = View.GONE
        }

        if (state.lanActive) {
            lanPingBadge.visibility = View.VISIBLE
            val rtt = state.lanRttMs
            if (rtt >= 0) {
                lanPingBadge.text = "LAN · ${rtt} ms"
                when {
                    rtt <= 20 -> {
                        lanPingBadge.setTextColor(0xFF4ADE80.toInt())
                        lanPingBg.setColor(0x2222C55E)
                        lanPingBg.setStroke(dp(1), 0x6622C55E)
                    }
                    rtt <= 60 -> {
                        lanPingBadge.setTextColor(0xFFFFD600.toInt())
                        lanPingBg.setColor(0x22FFD600)
                        lanPingBg.setStroke(dp(1), 0x66FFD600)
                    }
                    else -> {
                        lanPingBadge.setTextColor(0xFFFCA5A5.toInt())
                        lanPingBg.setColor(0x28EF4444)
                        lanPingBg.setStroke(dp(1), 0x77EF4444)
                    }
                }
            } else {
                lanPingBadge.text = "LAN · LIVE"
                lanPingBadge.setTextColor(0xFF7DD3FC.toInt())
                lanPingBg.setColor(0x2238BDF8)
                lanPingBg.setStroke(dp(1), 0x6638BDF8)
            }
        } else {
            lanPingBadge.visibility = View.GONE
        }

        matchSection.visibility = if (state.inMatch) View.VISIBLE else View.GONE
        switchWormRow.visibility = if (state.inMatch && state.canSwitchWorm) View.VISIBLE else View.GONE
        for ((tv, sec) in fuseButtons) {
            styleSegmentPill(tv, state.fuseSeconds == sec)
        }
    }

    private fun makeSectionLabel(text: String, topPadDp: Int): TextView {
        return TextView(context).apply {
            this.text = text.uppercase()
            setTextColor(Tokens.TEXT_SECONDARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f)
            typeface = Typeface.DEFAULT_BOLD
            letterSpacing = 0.06f
            setPadding(dp(4), dp(topPadDp), dp(4), dp(6))
        }
    }

    private fun rowLp(): LinearLayout.LayoutParams {
        return LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
            bottomMargin = dp(6)
        }
    }

    private fun attachPressScale(v: View) {
        v.setOnTouchListener { view, ev ->
            if (!view.isEnabled) return@setOnTouchListener false
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    if (!isReducedMotion()) {
                        view.animate().scaleX(0.96f).scaleY(0.96f).setDuration(150L).setInterpolator(exitCurve).start()
                    }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    if (!isReducedMotion()) {
                        view.animate().scaleX(1f).scaleY(1f).setDuration(150L).setInterpolator(exitCurve).start()
                    }
                }
            }
            false
        }
    }

    private inner class ActionRow(
        label: String,
        danger: Boolean = false,
        onClick: () -> Unit
    ) {
        private val bg = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(10).toFloat()
            setColor(if (danger) Tokens.SURFACE_DANGER_ROW else Tokens.SURFACE_ROW)
            setStroke(dp(1), if (danger) Tokens.BORDER_DANGER else Tokens.BORDER_SUBTLE)
        }
        val view: View = TextView(context).apply {
            text = label
            setTextColor(if (danger) Tokens.TEXT_DANGER else Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER_VERTICAL
            minHeight = dp(40)
            setPadding(dp(12), dp(8), dp(12), dp(8))
            background = bg
            isClickable = true
            isFocusable = true
            attachPressScale(this)
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                onClick()
            }
        }
    }

    private inner class ToggleRow(
        label: String,
        private val onLabel: String = "ON",
        private val offLabel: String = "OFF",
        onClick: () -> Unit
    ) {
        private val pillBg = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(8).toFloat()
            setColor(Tokens.ACCENT_PILL_OFF)
        }
        private val pillText = TextView(context).apply {
            text = offLabel
            setTextColor(Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            minWidth = dp(44)
            setPadding(dp(8), dp(4), dp(8), dp(4))
            background = pillBg
        }
        private val labelText = TextView(context).apply {
            text = label
            setTextColor(Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.DEFAULT_BOLD
        }
        val view: LinearLayout = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(40)
            setPadding(dp(12), dp(7), dp(10), dp(7))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(10).toFloat()
                setColor(Tokens.SURFACE_ROW)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
            }
            addView(labelText, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            addView(pillText, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            isClickable = true
            isFocusable = true
            attachPressScale(this)
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                onClick()
            }
        }

        fun setChecked(checked: Boolean) {
            pillText.text = if (checked) onLabel else offLabel
            pillText.setTextColor(if (checked) Tokens.TEXT_ON_ACCENT else Tokens.TEXT_PRIMARY)
            pillBg.setColor(if (checked) Tokens.ACCENT_YELLOW else Tokens.ACCENT_PILL_OFF)
            view.contentDescription = "${labelText.text}: ${pillText.text}"
        }
    }

    private fun dp(v: Int): Int = (v * density).roundToInt()
}

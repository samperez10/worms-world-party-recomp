package com.wormsworldparty.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.graphics.drawable.Drawable
import android.os.SystemClock
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Clean, modern Worms World Party HUD & Main Menu branding overlay:
 * - Main Menu ONLY:
 *     1) Borderless drop-shadowed "v1.0.0 · xnote12" (recomp version) embedded directly inside the top-right
 *        corner of the actual 640x480 Main Menu viewport (matching Diner Dash 1 recomp).
 *     2) Tilted -5 deg #3DDC84 military stencil ANDROID badge + Bugdroid head beside the logo.
 * - Live Match ONLY (when hudEnabled == true):
 *     4 sleek translucent icon-first gunmetal orbs in the bottom-right ergonomic thumb arc:
 *       - FIRE (crosshair + live sweeping yellow-to-orange charge ring while held!)
 *       - WEAPONS (military weapon crate icon -> right-click weapon panel)
 *       - JUMP (upward jump arc icon -> Enter)
 *       - BACKFLIP (curved loop icon -> Backspace)
 *     ZERO boxy top HUD pills; left-hand movement uses RadialGamePad; settings live in the
 *     auto-fading right-edge WwpQuickMenuOverlay drawer.
 * - Passes through all untouched screen areas directly to the game surface.
 */
class TouchHudView(
    context: Context,
    private val cb: Callbacks
) : View(context) {

    interface Callbacks {
        fun onKeyState(vk: Int, down: Boolean)
        fun onToggleWeaponPanel()
        fun onCloseWeaponPanel()
        fun onCycleFuse(): Int
    }

    companion object {
        const val VK_BACK = 0x08
        const val VK_TAB = 0x09
        const val VK_RETURN = 0x0D
        const val VK_ESCAPE = 0x1B
        const val VK_SPACE = 0x20
        const val VK_HOME = 0x24
        const val VK_LEFT = 0x25
        const val VK_UP = 0x26
        const val VK_RIGHT = 0x27
        const val VK_DOWN = 0x28

        private const val CHARGE_FULL_MS = 1600f
    }

    var inMatch: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (!value) {
                    weaponPanelOpen = false
                    releaseAllHeldKeys()
                }
                invalidate()
            }
        }

    var weaponPanelOpen: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (value) releaseAllHeldKeys()
                invalidate()
            }
        }

    var escMenuOpen: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (value) releaseAllHeldKeys()
                invalidate()
            }
        }

    var onMainMenu: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                invalidate()
            }
        }

    var hudEnabled: Boolean = true
        set(value) {
            if (field != value) {
                field = value
                if (!value) releaseAllHeldKeys()
                invalidate()
            }
        }

    private val logoRect = RectF()
    private val vpRect = RectF()
    private val joyRect = RectF()
    private val wpRect = RectF()
    private val stampRect = RectF()
    private val arcRect = RectF()

    fun updateWeaponPanelRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(wpRect.left - left) > 0.5f || abs(wpRect.top - top) > 0.5f ||
            abs(wpRect.right - right) > 0.5f || abs(wpRect.bottom - bottom) > 0.5f
        ) {
            wpRect.set(left, top, right, bottom)
            updateCloseOrbPosition()
            invalidate()
        }
    }

    fun updateJoystickRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(joyRect.left - left) > 0.5f || abs(joyRect.top - top) > 0.5f ||
            abs(joyRect.right - right) > 0.5f || abs(joyRect.bottom - bottom) > 0.5f
        ) {
            joyRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    fun updateLogoRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(logoRect.left - left) > 0.5f || abs(logoRect.top - top) > 0.5f ||
            abs(logoRect.right - right) > 0.5f || abs(logoRect.bottom - bottom) > 0.5f
        ) {
            logoRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    fun updateViewportRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(vpRect.left - left) > 0.5f || abs(vpRect.top - top) > 0.5f ||
            abs(vpRect.right - right) > 0.5f || abs(vpRect.bottom - bottom) > 0.5f
        ) {
            vpRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    private val density = resources.displayMetrics.density
    private fun dp(v: Float): Float = v * density

    var currentFuse: Int = 3
        set(value) {
            val v = value.coerceIn(1, 5)
            if (field != v) {
                field = v
                invalidate()
            }
        }

    private enum class OrbKind { FIRE, WEAPONS, JUMP, BACKFLIP, FUSE }

    private data class ActionOrb(
        val kind: OrbKind,
        val vk: Int,
        val isHold: Boolean,
        var cx: Float = 0f,
        var cy: Float = 0f,
        var r: Float = 0f,
        var pointerId: Int = MotionEvent.INVALID_POINTER_ID,
        var pressStartMs: Long = 0L
    )

    private val btnFire = ActionOrb(OrbKind.FIRE, VK_SPACE, isHold = true)
    private val btnWeapons = ActionOrb(OrbKind.WEAPONS, 0, isHold = false)
    private val btnJump = ActionOrb(OrbKind.JUMP, VK_RETURN, isHold = true)
    private val btnFlip = ActionOrb(OrbKind.BACKFLIP, VK_BACK, isHold = true)
    private val btnFuse = ActionOrb(OrbKind.FUSE, 0, isHold = false)
    private val orbs = listOf(btnFire, btnWeapons, btnJump, btnFlip, btnFuse)

    // Crisp 24x24 VectorDrawable HUD icons tinted per state (better-ui)
    private val icFire: Drawable? = context.getDrawable(R.drawable.ic_hud_fire)?.mutate()
    private val icWeapons: Drawable? = context.getDrawable(R.drawable.ic_hud_weapons)?.mutate()
    private val icJump: Drawable? = context.getDrawable(R.drawable.ic_hud_jump)?.mutate()
    private val icBackflip: Drawable? = context.getDrawable(R.drawable.ic_hud_backflip)?.mutate()
    private val icClose: Drawable? = context.getDrawable(R.drawable.ic_hud_close)?.mutate()

    // Compact close button shown ONLY when weaponPanelOpen == true (positioned cleanly outside magnified panel!)
    private var closeWeaponCx = 0f
    private var closeWeaponCy = 0f
    private var closeWeaponR = 0f
    private var closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val iconPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
    }
    private val iconPath = Path()

    private fun layoutControls(w: Int, h: Int) {
        if (w <= 0 || h <= 0) return
        val wf = w.toFloat()
        val hf = h.toFloat()
        val safeRight = dp(26f)
        val safeBottom = dp(20f)

        val fireR = min(dp(38f), hf * 0.105f)
        val secR = fireR * 0.78f
        val smallR = fireR * 0.70f

        btnFire.r = fireR
        btnFire.cx = wf - safeRight - fireR
        btnFire.cy = hf - safeBottom - fireR

        btnWeapons.r = secR
        btnWeapons.cx = btnFire.cx - fireR - secR - dp(12f)
        btnWeapons.cy = btnFire.cy + dp(6f)

        btnJump.r = secR
        btnJump.cx = btnFire.cx - dp(6f)
        btnJump.cy = btnFire.cy - fireR - secR - dp(14f)

        btnFlip.r = smallR
        btnFlip.cx = btnWeapons.cx - dp(2f)
        btnFlip.cy = btnJump.cy + dp(14f)

        btnFuse.r = fireR * 0.56f
        btnFuse.cx = btnWeapons.cx - secR - btnFuse.r - dp(10f)
        btnFuse.cy = btnWeapons.cy + dp(4f)

        closeWeaponR = dp(24f)
        updateCloseOrbPosition()
    }

    private fun updateCloseOrbPosition() {
        val wf = width.toFloat()
        val hf = height.toFloat()
        if (wf <= 0f || hf <= 0f) return
        if (!wpRect.isEmpty && wpRect.width() > 32f) {
            // Dock cleanly to the top-left of the magnified Weapon Panel so it NEVER covers a weapon slot
            closeWeaponCx = (wpRect.left - closeWeaponR - dp(12f)).coerceIn(closeWeaponR + dp(12f), wf - closeWeaponR - dp(12f))
            closeWeaponCy = (wpRect.top + closeWeaponR).coerceIn(closeWeaponR + dp(12f), hf - closeWeaponR - dp(12f))
        } else {
            closeWeaponCx = wf - dp(38f)
            closeWeaponCy = dp(38f)
        }
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        layoutControls(w, h)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)

        if (!inMatch && onMainMenu) {
            drawEmbeddedMainMenuCredit(canvas)
            if (!logoRect.isEmpty) {
                drawAndroidLogoStamp(canvas)
            }
        }

        if (!inMatch || !hudEnabled || escMenuOpen) return

        // Crisp metallic bezel + Aim/Walk compass pips framing the bottom-left RadialGamePad
        if (!joyRect.isEmpty) {
            drawJoystickBezel(canvas)
        }

        // While the bottom-right weapon panel is open, auto-hide ALL 4 right orbs so every weapon
        // slot is 100% unobstructed, and show one clean close orb at the top-right corner!
        if (weaponPanelOpen) {
            drawCloseWeaponOrb(canvas)
            return
        }

        var animateFireCharge = false
        for (orb in orbs) {
            drawOrb(canvas, orb)
            if (orb.kind == OrbKind.FIRE && orb.pointerId != MotionEvent.INVALID_POINTER_ID) {
                animateFireCharge = true
            }
        }
        if (animateFireCharge) {
            postInvalidateOnAnimation()
        }
    }

    private fun drawJoystickBezel(canvas: Canvas) {
        val cx = joyRect.centerX()
        val cy = joyRect.centerY()
        val r = min(joyRect.width(), joyRect.height()) * 0.44f

        // Subtle outer gunmetal ring for crisp daytime/dark-map separation
        fillPaint.shader = null
        fillPaint.color = Color.argb(62, 12, 18, 26)
        canvas.drawCircle(cx, cy, r + dp(4f), fillPaint)

        strokePaint.strokeWidth = dp(1.5f)
        strokePaint.color = Color.argb(145, 210, 224, 245)
        canvas.drawCircle(cx, cy, r + dp(3f), strokePaint)

        // Compass pips: yellow ▲ ▼ (Aim crosshair) and pale-blue ◀ ▶ (Walk)
        val pipR = r + dp(10.5f)
        val pipSz = dp(3.8f)

        // Up / Down Aim pips (Worms radiation yellow)
        fillPaint.color = Color.argb(215, 255, 214, 0)
        iconPath.reset()
        iconPath.moveTo(cx, cy - pipR - pipSz)
        iconPath.lineTo(cx - pipSz, cy - pipR + pipSz * 0.6f)
        iconPath.lineTo(cx + pipSz, cy - pipR + pipSz * 0.6f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        iconPath.reset()
        iconPath.moveTo(cx, cy + pipR + pipSz)
        iconPath.lineTo(cx - pipSz, cy + pipR - pipSz * 0.6f)
        iconPath.lineTo(cx + pipSz, cy + pipR - pipSz * 0.6f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        // Left / Right Walk pips (crisp ice-white)
        fillPaint.color = Color.argb(185, 226, 236, 248)
        iconPath.reset()
        iconPath.moveTo(cx - pipR - pipSz, cy)
        iconPath.lineTo(cx - pipR + pipSz * 0.6f, cy - pipSz)
        iconPath.lineTo(cx - pipR + pipSz * 0.6f, cy + pipSz)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        iconPath.reset()
        iconPath.moveTo(cx + pipR + pipSz, cy)
        iconPath.lineTo(cx + pipR - pipSz * 0.6f, cy - pipSz)
        iconPath.lineTo(cx + pipR - pipSz * 0.6f, cy + pipSz)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)
    }

    private fun drawCloseWeaponOrb(canvas: Canvas) {
        val pressed = closeWeaponPointerId != MotionEvent.INVALID_POINTER_ID
        canvas.save()
        if (pressed) canvas.scale(0.96f, 0.96f, closeWeaponCx, closeWeaponCy)

        fillPaint.shader = null
        fillPaint.color = Color.argb(135, 0, 0, 0)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy + dp(2f), closeWeaponR, fillPaint)

        fillPaint.color = if (pressed) Color.argb(240, 255, 214, 0) else Color.argb(225, 24, 31, 42)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy, closeWeaponR, fillPaint)

        // Subtle inner top bevel sheen
        strokePaint.strokeWidth = dp(1f)
        strokePaint.color = Color.argb(if (pressed) 45 else 34, 255, 255, 255)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy, closeWeaponR - dp(2.0f), strokePaint)

        strokePaint.strokeWidth = dp(1.6f)
        strokePaint.color = if (pressed) Color.rgb(255, 245, 160) else Color.argb(220, 255, 214, 0)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy, closeWeaponR - dp(0.8f), strokePaint)

        val fg = if (pressed) Color.rgb(17, 21, 26) else Color.argb(248, 248, 250, 252)
        drawVectorIcon(canvas, icClose, closeWeaponCx, closeWeaponCy, closeWeaponR * 0.92f, fg)

        canvas.restore()
    }

    private val recompVersionLabel: String by lazy {
        val ver = try {
            @Suppress("DEPRECATION")
            context.packageManager.getPackageInfo(context.packageName, 0).versionName
        } catch (_: Throwable) {
            null
        }?.takeIf { it.isNotBlank() } ?: "1.0.0"
        if (ver.startsWith("v", ignoreCase = true)) ver else "v$ver"
    }

    /**
     * Borderless, crisp drop-shadowed "v1.0.0 · xnote12" (recomp version) embedded directly
     * inside the top-right corner of the actual 640x480 Main Menu game screen viewport.
     */
    private fun drawEmbeddedMainMenuCredit(canvas: Canvas) {
        val rightEdge = if (!vpRect.isEmpty) vpRect.right else width.toFloat()
        val topEdge = if (!vpRect.isEmpty) vpRect.top else 0f
        if (rightEdge <= 0f) return

        val verText = recompVersionLabel
        val dotText = " · "
        val authorText = "xnote12"

        textPaint.textSize = dp(12f)
        textPaint.letterSpacing = 0.02f
        textPaint.fontFeatureSettings = "tnum"
        textPaint.textAlign = Paint.Align.LEFT

        val verW = textPaint.measureText(verText)
        val dotW = textPaint.measureText(dotText)
        val authW = textPaint.measureText(authorText)
        val totalW = verW + dotW + authW

        val x0 = rightEdge - dp(12f) - totalW
        val baseline = topEdge + dp(10f) - textPaint.ascent()

        // Crisp 1dp drop shadow for effortless legibility over the Worms menu backdrop
        val shDx = dp(1.2f)
        val shDy = dp(1.4f)
        textPaint.color = Color.argb(215, 0, 0, 0)
        canvas.drawText(verText + dotText + authorText, x0 + shDx, baseline + shDy, textPaint)

        var x = x0
        textPaint.color = Color.argb(242, 240, 244, 248)
        canvas.drawText(verText, x, baseline, textPaint)
        x += verW

        textPaint.color = Color.argb(235, 61, 220, 132) // #3DDC84 Android green dot
        canvas.drawText(dotText, x, baseline, textPaint)
        x += dotW

        textPaint.color = Color.argb(242, 255, 214, 0) // #FFD600 Worms radiation yellow
        canvas.drawText(authorText, x, baseline, textPaint)

        textPaint.letterSpacing = 0f
        textPaint.fontFeatureSettings = null
    }

    /**
     * Tilted -5 degree military stencil ANDROID badge + vector Bugdroid head on the Main Menu logo.
     * Nudged slightly right so it cleanly clears the "S" in WORMS.
     */
    private fun drawAndroidLogoStamp(canvas: Canvas) {
        val lh = logoRect.height().coerceAtLeast(dp(44f))
        val badgeH = (lh * 0.25f).coerceIn(dp(18f), dp(29f))
        val padX = badgeH * 0.34f
        val bugSize = badgeH * 0.56f
        val iconGap = badgeH * 0.20f

        textPaint.textSize = badgeH * 0.54f
        textPaint.letterSpacing = 0.08f
        textPaint.textAlign = Paint.Align.LEFT
        val textW = textPaint.measureText("ANDROID")
        val badgeW = padX + bugSize + iconGap + textW + padX

        // Nudged cleanly right past the red WORMS bar so it never clips the "S"
        var cx = logoRect.right - badgeW * 0.14f
        val maxRight = (if (!vpRect.isEmpty) vpRect.right else width.toFloat()) - dp(8f)
        if (cx + badgeW * 0.5f > maxRight) {
            cx = maxRight - badgeW * 0.5f
        }
        val cy = logoRect.top + lh * 0.27f

        canvas.save()
        canvas.rotate(-5.0f, cx, cy)

        stampRect.set(cx - badgeW * 0.5f, cy - badgeH * 0.5f, cx + badgeW * 0.5f, cy + badgeH * 0.5f)
        val r = badgeH * 0.20f

        // Drop shadow
        fillPaint.shader = null
        fillPaint.color = Color.argb(185, 0, 0, 0)
        canvas.drawRoundRect(
            stampRect.left + dp(1.5f), stampRect.top + dp(2f),
            stampRect.right + dp(1.5f), stampRect.bottom + dp(2f),
            r, r, fillPaint
        )

        // Outer jet-black stencil outline + #3DDC84 Android green plate
        fillPaint.color = Color.rgb(10, 14, 18)
        canvas.drawRoundRect(
            stampRect.left - dp(1.8f), stampRect.top - dp(1.8f),
            stampRect.right + dp(1.8f), stampRect.bottom + dp(1.8f),
            r + dp(1.2f), r + dp(1.2f), fillPaint
        )
        fillPaint.color = Color.rgb(61, 220, 132)
        canvas.drawRoundRect(stampRect, r, r, fillPaint)

        val inset = dp(1.8f)
        strokePaint.strokeWidth = dp(1.0f)
        strokePaint.color = Color.argb(190, 10, 18, 14)
        canvas.drawRoundRect(
            stampRect.left + inset, stampRect.top + inset,
            stampRect.right - inset, stampRect.bottom - inset,
            (r - inset * 0.5f).coerceAtLeast(dp(1f)),
            (r - inset * 0.5f).coerceAtLeast(dp(1f)),
            strokePaint
        )

        // Vector Android Bugdroid head
        val bx = stampRect.left + padX + bugSize * 0.5f
        val by = stampRect.centerY() + bugSize * 0.24f
        val br = bugSize * 0.44f

        strokePaint.color = Color.rgb(11, 16, 14)
        strokePaint.strokeWidth = (bugSize * 0.11f).coerceAtLeast(dp(1.0f))
        canvas.drawLine(bx - br * 0.46f, by - br * 0.78f, bx - br * 0.78f, by - br * 1.26f, strokePaint)
        canvas.drawLine(bx + br * 0.46f, by - br * 0.78f, bx + br * 0.78f, by - br * 1.26f, strokePaint)

        fillPaint.color = Color.rgb(11, 16, 14)
        canvas.drawArc(bx - br, by - br, bx + br, by + br, 180f, 180f, true, fillPaint)

        fillPaint.color = Color.rgb(61, 220, 132)
        val eyeR = (br * 0.14f).coerceAtLeast(dp(0.9f))
        canvas.drawCircle(bx - br * 0.38f, by - br * 0.34f, eyeR, fillPaint)
        canvas.drawCircle(bx + br * 0.38f, by - br * 0.34f, eyeR, fillPaint)

        textPaint.color = Color.rgb(11, 16, 14)
        val tx = stampRect.left + padX + bugSize + iconGap
        val ty = stampRect.centerY() - (textPaint.descent() + textPaint.ascent()) * 0.5f
        canvas.drawText("ANDROID", tx, ty, textPaint)

        textPaint.letterSpacing = 0f
        canvas.restore()
    }

    private fun drawOrb(canvas: Canvas, orb: ActionOrb) {
        val pressed = orb.pointerId != MotionEvent.INVALID_POINTER_ID
        val isFire = orb.kind == OrbKind.FIRE

        canvas.save()
        if (pressed) {
            canvas.scale(0.96f, 0.96f, orb.cx, orb.cy)
        }

        // Layered soft drop shadow
        fillPaint.shader = null
        fillPaint.color = Color.argb(130, 0, 0, 0)
        canvas.drawCircle(orb.cx, orb.cy + dp(2.5f), orb.r, fillPaint)

        // Tactile radial gunmetal-to-accent surface
        val innerColor = when {
            isFire && pressed -> Color.argb(240, 255, 132, 0)
            isFire -> Color.argb(212, 206, 46, 36)
            pressed -> Color.argb(232, 255, 214, 0)
            else -> Color.argb(198, 36, 44, 58)
        }
        val outerColor = when {
            isFire && pressed -> Color.argb(240, 218, 38, 22)
            isFire -> Color.argb(202, 118, 20, 18)
            pressed -> Color.argb(222, 214, 154, 0)
            else -> Color.argb(184, 17, 22, 30)
        }
        fillPaint.shader = RadialGradient(
            orb.cx - orb.r * 0.25f, orb.cy - orb.r * 0.3f, orb.r * 1.25f,
            innerColor, outerColor, Shader.TileMode.CLAMP
        )
        canvas.drawCircle(orb.cx, orb.cy, orb.r, fillPaint)
        fillPaint.shader = null

        // Subtle inner bevel ring for crisp tactile depth
        strokePaint.strokeWidth = dp(1.0f)
        strokePaint.color = Color.argb(if (pressed) 48 else 32, 255, 255, 255)
        canvas.drawCircle(orb.cx, orb.cy, orb.r - dp(2.2f), strokePaint)

        // Outer metallic rim
        strokePaint.strokeWidth = dp(if (isFire) 2.0f else 1.5f)
        strokePaint.color = when {
            pressed -> Color.argb(248, 255, 238, 128)
            isFire -> Color.argb(225, 255, 176, 98)
            else -> Color.argb(165, 230, 240, 255)
        }
        canvas.drawCircle(orb.cx, orb.cy, orb.r - dp(0.8f), strokePaint)

        // Live radial power charge ring around FIRE while charging a shot!
        if (isFire && pressed) {
            val elapsed = (SystemClock.uptimeMillis() - orb.pressStartMs).coerceAtLeast(0L)
            val frac = (elapsed / CHARGE_FULL_MS).coerceIn(0.05f, 1.0f)
            val ringR = orb.r + dp(3.5f)
            arcRect.set(orb.cx - ringR, orb.cy - ringR, orb.cx + ringR, orb.cy + ringR)
            strokePaint.strokeWidth = dp(3.5f)
            strokePaint.color = Color.argb(245, 255, (235 - 145 * frac).toInt().coerceIn(60, 235), 24)
            canvas.drawArc(arcRect, -90f, 360f * frac, false, strokePaint)
        }

        // Crisp optically-centered 24x24 VectorDrawable icon tinted per state
        val fg = if (pressed && !isFire) Color.rgb(17, 21, 26) else Color.argb(248, 248, 250, 252)
        when (orb.kind) {
            OrbKind.FIRE -> drawVectorIcon(canvas, icFire, orb.cx, orb.cy, orb.r * 1.14f, fg)
            OrbKind.WEAPONS -> drawVectorIcon(canvas, icWeapons, orb.cx, orb.cy, orb.r * 1.12f, fg)
            OrbKind.JUMP -> drawVectorIcon(canvas, icJump, orb.cx, orb.cy, orb.r * 1.12f, fg)
            OrbKind.BACKFLIP -> drawVectorIcon(canvas, icBackflip, orb.cx, orb.cy, orb.r * 1.10f, fg)
            OrbKind.FUSE -> {
                textPaint.textAlign = Paint.Align.CENTER
                textPaint.color = fg
                textPaint.textSize = orb.r * 0.86f
                textPaint.fontFeatureSettings = "tnum"
                val ty = orb.cy - (textPaint.descent() + textPaint.ascent()) * 0.5f
                canvas.drawText("${currentFuse}s", orb.cx, ty, textPaint)
                textPaint.fontFeatureSettings = null
            }
        }

        canvas.restore()
    }

    private fun drawVectorIcon(canvas: Canvas, d: Drawable?, cx: Float, cy: Float, size: Float, tint: Int) {
        if (d == null) return
        val half = (size * 0.5f).roundToInt()
        val icx = cx.roundToInt()
        val icy = cy.roundToInt()
        d.setTint(tint)
        d.setBounds(icx - half, icy - half, icx + half, icy + half)
        d.draw(canvas)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!inMatch || !hudEnabled || escMenuOpen) return false
        val action = event.actionMasked
        val idx = event.actionIndex
        val pid = event.getPointerId(idx)

        if (weaponPanelOpen) {
            when (action) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    val x = event.getX(idx)
                    val y = event.getY(idx)
                    if (closeWeaponPointerId == MotionEvent.INVALID_POINTER_ID &&
                        hypot(x - closeWeaponCx, y - closeWeaponCy) <= closeWeaponR * 1.25f
                    ) {
                        closeWeaponPointerId = pid
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        invalidate()
                        return true
                    }
                    return false
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                    if (closeWeaponPointerId == pid) {
                        closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID
                        cb.onCloseWeaponPanel()
                        invalidate()
                        return true
                    }
                    return false
                }
                MotionEvent.ACTION_CANCEL -> {
                    closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_MOVE -> return closeWeaponPointerId != MotionEvent.INVALID_POINTER_ID
            }
            return false
        }

        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val x = event.getX(idx)
                val y = event.getY(idx)
                for (orb in orbs) {
                    if (orb.pointerId == MotionEvent.INVALID_POINTER_ID &&
                        hypot(x - orb.cx, y - orb.cy) <= orb.r * 1.18f
                    ) {
                        orb.pointerId = pid
                        orb.pressStartMs = SystemClock.uptimeMillis()
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        if (orb.kind == OrbKind.WEAPONS) {
                            cb.onToggleWeaponPanel()
                        } else if (orb.kind == OrbKind.FUSE) {
                            currentFuse = cb.onCycleFuse()
                        } else if (orb.isHold && orb.vk != 0) {
                            cb.onKeyState(orb.vk, true)
                        }
                        invalidate()
                        return true
                    }
                }
                return false
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                for (orb in orbs) {
                    if (orb.pointerId == pid) {
                        orb.pointerId = MotionEvent.INVALID_POINTER_ID
                        if (orb.isHold && orb.vk != 0) {
                            cb.onKeyState(orb.vk, false)
                        }
                        invalidate()
                        return true
                    }
                }
                return false
            }

            MotionEvent.ACTION_CANCEL -> {
                releaseAllHeldKeys()
                invalidate()
                return true
            }

            MotionEvent.ACTION_MOVE -> {
                return orbs.any { it.pointerId != MotionEvent.INVALID_POINTER_ID }
            }
        }
        return false
    }

    fun releaseAllHeldKeys() {
        for (orb in orbs) {
            if (orb.pointerId != MotionEvent.INVALID_POINTER_ID) {
                orb.pointerId = MotionEvent.INVALID_POINTER_ID
                if (orb.isHold && orb.vk != 0) cb.onKeyState(orb.vk, false)
            }
        }
    }
}

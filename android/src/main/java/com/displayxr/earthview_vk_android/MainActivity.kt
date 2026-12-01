// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Thin NativeActivity wrapper for the EarthView Android leg (M3 bring-up).
// Adapted from displayxr-demo-modelviewer's MainActivity. Three jobs:
//   1. Push the authoritative 4-way display rotation to native on launch + on
//      every rotation (incl. 180° flips, via a DisplayListener) — the renderer
//      can't derive true rotation from its own surface.
//   2. Forward touch from the runtime's MonadoView overlay (which covers our
//      window and is the only view that receives touch) to native via
//      dispatchTouchEvent (runtime#499) — a NativeActivity's native input queue
//      is NOT fed by dispatchTouchEvent.
//   3. Wake the DisplayXR runtime out of Android's "stopped" state before
//      xrCreateInstance and, if it can't be reached, prompt the user.
//
// Vendor-neutral + out-of-process (ADR-025): no CNSDK, no CAMERA — the OOP
// runtime service owns eye tracking + weave. Beyond the bring-up jobs above it
// also owns: (4) the first-run Map Tiles API-key dialog (persisted in
// SharedPreferences, handed to native) and (5) the Google attribution overlay
// (logo + the data-provider credits native reports — required by the Map Tiles
// ToS). See docs/m3-android-plan.md / docs/api-key.md.

package com.displayxr.earthview_vk_android

import android.app.AlertDialog
import android.app.NativeActivity
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.content.res.Configuration
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.drawable.GradientDrawable
import android.hardware.display.DisplayManager
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.Gravity
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.EditText
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast

class MainActivity : NativeActivity() {

    companion object {
        init {
            System.loadLibrary("earthview_vk_android")
        }

        // Runtime flavors, in discovery preference order. ADR-025: the
        // out-of-process runtime is production; in_process is dev-only.
        private val RUNTIME_PACKAGES = arrayOf(
            "org.freedesktop.monado.openxr_runtime.out_of_process",
            "org.freedesktop.monado.openxr_runtime.in_process",
        )

        private const val PREFS = "earthview"
        private const val PREF_API_KEY = "api_key"
        private const val KEY_HELP_URL =
            "https://developers.google.com/maps/documentation/tile/get-api-key"
    }

    // Implemented in main.cpp. rotation = Surface.ROTATION_0/90/180/270 → 0/1/2/3.
    private external fun nativeSetRotation(rotation: Int)

    // True once xrCreateInstance failed with RUNTIME_UNAVAILABLE.
    private external fun nativeRuntimeUnavailable(): Boolean

    // True once the OpenXR instance is up (runtime reached).
    private external fun nativeXrReady(): Boolean

    // Touch bridge: single-finger drag / two-finger pinch (handled native-side).
    // The MonadoView overlay forwards events here.
    private external fun nativeOnTouch(
        action: Int, count: Int, x0: Float, y0: Float, x1: Float, y1: Float,
    )

    // Double-tap a landmark → focus/orbit it; double-tap the sky → release to
    // fly. (x,y) are view pixels; (viewW,viewH) the touch-surface dims native
    // needs to build the pick NDC (canvasRectPx is portrait-native on a rotated
    // panel and would transpose the NDC). Native unprojects via a depth pick.
    private external fun nativeOnDoubleTap(x: Float, y: Float, viewW: Float, viewH: Float)

    // The user's Map Tiles API key (re-creates the tileset native-side).
    private external fun nativeSetApiKey(key: String)

    // Validate a key against Google before saving it. "" = OK, else the reason.
    // BLOCKING network call — never call on the main thread (#46).
    private external fun nativeProbeApiKey(key: String): String

    // True once the tileset is streaming (false ⇒ keyless ⇒ show the dialog).
    private external fun nativeTilesActive(): Boolean

    // Joined data-provider credits for the attribution overlay (logo is local).
    private external fun nativeGetAttribution(): String

    // Keyless Paris sample: where it was unpacked (before bring-up), and what
    // to show — 0 = not on the sample, 1 = sample chip, 2 = chip + edge hint.
    private external fun nativeSetSampleDir(dir: String)
    private external fun nativeSampleState(): Int
    private external fun nativeDismissSampleHint()

    private val prefs: SharedPreferences by lazy { getSharedPreferences(PREFS, Context.MODE_PRIVATE) }

    private val installedRuntime: String? by lazy {
        RUNTIME_PACKAGES.firstOrNull {
            try {
                packageManager.getLaunchIntentForPackage(it) != null ||
                    packageManager.getPackageInfo(it, 0) != null
            } catch (_: Throwable) {
                false
            }
        }
    }

    private val gestureDetector by lazy {
        GestureDetector(
            this,
            object : GestureDetector.SimpleOnGestureListener() {
                override fun onDoubleTap(e: MotionEvent): Boolean {
                    // The touch surface (decorView) is in the rotated/landscape
                    // basis the rendered tile uses; pass its dims so native can
                    // build a coherent pick NDC (NOT the portrait-native canvas).
                    val vw = window.decorView.width.toFloat()
                    val vh = window.decorView.height.toFloat()
                    try { nativeOnDoubleTap(e.x, e.y, vw, vh) } catch (_: Throwable) {}
                    return true
                }

                override fun onLongPress(e: MotionEvent) {
                    showKeyDialog(prefs.getString(PREF_API_KEY, null))  // change key
                }
            },
        )
    }

    override fun dispatchTouchEvent(event: MotionEvent): Boolean {
        gestureDetector.onTouchEvent(event)
        val n = event.pointerCount
        val x1 = if (n > 1) event.getX(1) else 0f
        val y1 = if (n > 1) event.getY(1) else 0f
        try {
            nativeOnTouch(event.actionMasked, n, event.getX(0), event.getY(0), x1, y1)
        } catch (_: Throwable) {
            // Native lib not bound yet — ignore until it is.
        }
        return super.dispatchTouchEvent(event)
    }

    private fun watchForRuntimeUnavailable() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                var tries = 0
                override fun run() {
                    if (isFinishing) return
                    val unavailable = try { nativeRuntimeUnavailable() } catch (_: Throwable) { false }
                    if (unavailable) { showRuntimeMissingDialog(); return }
                    val ready = try { nativeXrReady() } catch (_: Throwable) { false }
                    if (ready) return
                    if (tries++ < 15) handler.postDelayed(this, 1000)
                }
            },
            2000,
        )
    }

    private fun showRuntimeMissingDialog() {
        try {
            AlertDialog.Builder(this)
                .setTitle("DisplayXR not running")
                .setMessage(
                    "Couldn't reach the DisplayXR runtime.\n\n" +
                        "Open the DisplayXR app once (it shows the logo), then reopen this app.",
                )
                .setCancelable(false)
                .setPositiveButton("Open DisplayXR") { _, _ ->
                    installedRuntime?.let { pkg ->
                        packageManager.getLaunchIntentForPackage(pkg)?.let { startActivity(it) }
                    }
                    finish()
                }
                .setNegativeButton("Close") { _, _ -> finish() }
                .show()
        } catch (_: Throwable) {}
    }

    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayChanged(displayId: Int) = pushRotation()
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
    }

    private fun pushRotation() {
        @Suppress("DEPRECATION")
        val rotation = windowManager.defaultDisplay.rotation
        try { nativeSetRotation(rotation) } catch (_: Throwable) {}
    }

    // The runtime wake used to live here, as a private wakeRuntime() using
    // startService with a silent catch. It never worked: startService is refused
    // from a background context by Android 8+ limits, and on OEM builds that block
    // "related start" of another package's components no service API works at all --
    // but the swallowed exception made it look like it did. All five demos shipped
    // that same code, which is why it stayed invisible for so long.
    //
    // It is now the displayxr_client library, which ships with the runtime and starts
    // the runtime's no-display WakeActivity -- the one gesture those OEM policies
    // permit. The library registers itself through androidx.startup, so there is
    // deliberately NOTHING to call from here: adding a call site back is how the five
    // copies happened. See runtime#1453 / #1454.


    // The APK's assets/paris_sample → filesDir (cesium reads plain files), redone
    // only when the APK changes. Synchronous: it must exist before native
    // bring-up looks for it, and it is a one-time copy per install/update.
    private fun prepareSample() {
        try {
            val names = assets.list("paris_sample") ?: return
            if (names.isEmpty()) return
            val dest = java.io.File(filesDir, "paris_sample")
            val stamp = java.io.File(dest, ".apk_stamp")
            val apkStamp = packageManager.getPackageInfo(packageName, 0).lastUpdateTime.toString()
            if (!(stamp.exists() && stamp.readText() == apkStamp)) {
                dest.deleteRecursively()
                copyAssetDir("paris_sample", dest)
                stamp.writeText(apkStamp)
            }
            nativeSetSampleDir(dest.absolutePath)
        } catch (_: Throwable) {}
    }

    private fun copyAssetDir(path: String, dest: java.io.File) {
        val children = assets.list(path) ?: emptyArray()
        if (children.isEmpty()) {
            dest.parentFile?.mkdirs()
            assets.open(path).use { i -> dest.outputStream().use { o -> i.copyTo(o) } }
            return
        }
        dest.mkdirs()
        for (c in children) copyAssetDir("$path/$c", java.io.File(dest, c))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        prepareSample()
        // Hand any saved key to native BEFORE bring-up so tiles_init finds it.
        prefs.getString(PREF_API_KEY, null)?.takeIf { it.isNotEmpty() }?.let {
            try { nativeSetApiKey(it) } catch (_: Throwable) {}
        }
        super.onCreate(savedInstanceState)
        pushRotation()
        (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
            .registerDisplayListener(displayListener, null)
        watchForRuntimeUnavailable()
        watchForKeyAndAttribution()
        showControlsHint()
    }

    // ── Map Tiles API key ───────────────────────────────────────────────────
    // After bring-up, if nothing is streaming (no key AND no bundled sample)
    // prompt for one. Keyless with the sample there is no prompt: the sample
    // chip offers the key instead. Also kicks the attribution overlay once
    // tiles are live.
    private fun watchForKeyAndAttribution() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                var tries = 0
                var prompted = false
                override fun run() {
                    if (isFinishing) return
                    val active = try { nativeTilesActive() } catch (_: Throwable) { false }
                    if (active) {
                        ensureAttributionOverlay()
                        return  // streaming — done
                    }
                    val haveKey = !prefs.getString(PREF_API_KEY, null).isNullOrEmpty()
                    val ready = try { nativeXrReady() } catch (_: Throwable) { false }
                    if (ready && !haveKey && !prompted) {
                        prompted = true
                        showKeyDialog(null)
                    }
                    if (tries++ < 60) handler.postDelayed(this, 1000)
                }
            },
            3000,
        )
    }

    private fun showKeyDialog(current: String?) {
        try {
            val density = resources.displayMetrics.density
            val pad = (20 * density).toInt()
            val field = EditText(this).apply {
                hint = "AIza…  (paste your Map Tiles API key)"
                inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                // NO_EXTRACT_UI: in landscape the IME otherwise opens a FULLSCREEN
                // extract view that covers this dialog — including the Save button —
                // and puts its own candidate strip where Save used to be. Tapping
                // there commits a suggestion and appends a character, producing a
                // 40-char key that fails exactly like a missing one (#46, observed).
                imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_ACTION_DONE
                setSingleLine()
                setText(current ?: "")
            }
            val container = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(pad, pad / 2, pad, 0)
                addView(field)
            }
            AlertDialog.Builder(this)
                .setTitle("Google Map Tiles API key")
                .setMessage(
                    "Your own Google Map Tiles API key unlocks the whole globe. Paste " +
                        "it below, or get one in the Google Cloud Console: enable the " +
                        "“Map Tiles API”, then create a key. Google requires a Cloud " +
                        "project with billing turned on.",
                )
                .setView(container)
                .setCancelable(current != null)
                .setPositiveButton("Save") { _, _ ->
                    // Strip ALL whitespace, not just the ends: a pasted key can carry
                    // a stray space from the clipboard or an IME candidate (#46).
                    val key = field.text.toString().filterNot { it.isWhitespace() }
                    if (key.isNotEmpty()) saveKeyValidated(key)
                }
                .setNeutralButton("Get a key") { _, _ ->
                    try { startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(KEY_HELP_URL))) } catch (_: Throwable) {}
                    // Re-prompt after they return.
                    Handler(Looper.getMainLooper()).postDelayed({ if (!isFinishing) showKeyDialog(current) }, 500)
                }
                .apply { if (current != null) setNegativeButton("Cancel", null) }
                .show()
        } catch (_: Throwable) {}
    }

    // Validate against Google BEFORE persisting, like the macOS card and the Win32
    // dialog do (#45/#46): Android used to save whatever was typed, so a wrong key
    // produced an empty blue sphere with no error anywhere. The probe is a network
    // call, so it runs off the main thread; on failure the dialog comes back with
    // the text intact so the user can fix it rather than retype it.
    private fun persistKey(key: String) {
        prefs.edit().putString(PREF_API_KEY, key).apply()
        try { nativeSetApiKey(key) } catch (_: Throwable) {}
    }

    private fun saveKeyValidated(key: String) {
        Toast.makeText(this, "Checking key…", Toast.LENGTH_SHORT).show()
        Thread {
            val err = try {
                nativeProbeApiKey(key)
            } catch (_: Throwable) {
                ""   // native not bound (or probe unavailable) — don't block the user
            }
            Handler(Looper.getMainLooper()).post {
                if (isFinishing) return@post
                when {
                    // Validated, or the probe was unavailable — accept.
                    err.isEmpty() -> {
                        persistKey(key)
                        Toast.makeText(this, "API key saved", Toast.LENGTH_SHORT).show()
                    }
                    // Couldn't REACH Google: keep the key. Blocking here would make
                    // a correct key unenterable offline — worse than not validating.
                    err.startsWith("NET:") -> {
                        persistKey(key)
                        Toast.makeText(
                            this,
                            "Saved, but not verified — " + err.removePrefix("NET:"),
                            Toast.LENGTH_LONG,
                        ).show()
                    }
                    // Google actively rejected it: don't persist a key that cannot work.
                    else -> {
                        Toast.makeText(this, err.removePrefix("BAD:"), Toast.LENGTH_LONG).show()
                        showKeyDialog(key)
                    }
                }
            }
        }.start()
    }

    // ── Google attribution overlay (required by the Map Tiles ToS) ──────────
    // A bottom strip ABOVE the runtime's MonadoView weave surface: the Google
    // logo + the data-provider credits native reports (~2 Hz). Added as its own
    // WindowManager window (like the modelviewer bar) so it stacks over the
    // weave window.
    private var attrBar: LinearLayout? = null
    private var attrText: TextView? = null
    private var attrLogo: ImageView? = null
    private val attrHandler = Handler(Looper.getMainLooper())

    private fun ensureAttributionOverlay() {
        if (attrBar != null) return
        try {
            val density = resources.displayMetrics.density
            val bar = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding((12 * density).toInt(), (6 * density).toInt(),
                    (12 * density).toInt(), (6 * density).toInt())
                background = GradientDrawable().apply { setColor(0x66000000) }  // subtle scrim
            }
            val logo = ImageView(this).apply {
                setImageResource(R.drawable.google_logo)
                val h = (16 * density).toInt()
                layoutParams = LinearLayout.LayoutParams((h * 66 / 26), h).apply {
                    marginEnd = (10 * density).toInt()
                }
            }
            attrText = TextView(this).apply {
                setTextColor(Color.WHITE)
                textSize = 11f
                text = "Google"
                maxLines = 2
            }
            attrLogo = logo
            bar.addView(logo)
            bar.addView(attrText)
            val wlp = WindowManager.LayoutParams().apply {
                width = WindowManager.LayoutParams.MATCH_PARENT
                height = WindowManager.LayoutParams.WRAP_CONTENT
                gravity = Gravity.BOTTOM
                type = WindowManager.LayoutParams.TYPE_APPLICATION
                flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                format = PixelFormat.TRANSLUCENT
            }
            windowManager.addView(bar, wlp)
            attrBar = bar
            refreshAttribution()
        } catch (_: Throwable) {}
    }

    private val refreshRunnable = object : Runnable {
        override fun run() {
            refreshAttribution()
            attrHandler.postDelayed(this, 2000)
        }
    }

    private fun refreshAttribution() {
        try {
            val credits = nativeGetAttribution()
            val sample = try { nativeSampleState() } catch (_: Throwable) { 0 }
            if (sample > 0) {
                // The bundled sample is IGN data, not Google's: no Google logo.
                attrLogo?.visibility = View.GONE
                attrText?.text = "Paris sample  ·  $credits"
            } else {
                attrLogo?.visibility = View.VISIBLE
                attrText?.text = if (credits.isNullOrEmpty()) "Google" else "Google  ·  $credits"
            }
            updateSampleChrome(sample)
            attrHandler.removeCallbacks(refreshRunnable)
            attrHandler.postDelayed(refreshRunnable, 1000)
        } catch (_: Throwable) {}
    }

    // ── Keyless sample chrome ───────────────────────────────────────────────
    // A small chip at the top ("Sample: Paris…" + Add key), and the gentle edge
    // hint above the attribution strip. Both are their own touchable windows
    // (the attribution strip is not touchable); neither is modal, and native
    // decides when the hint shows (once per edge episode).
    private var sampleChip: View? = null
    private var edgeHint: View? = null

    private fun makeNotice(text: String, gravity: Int, yDp: Int, onAdd: () -> Unit): View? {
        return try {
            val density = resources.displayMetrics.density
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                this.gravity = Gravity.CENTER_VERTICAL
                setPadding((12 * density).toInt(), (6 * density).toInt(),
                    (8 * density).toInt(), (6 * density).toInt())
                background = GradientDrawable().apply {
                    setColor(0x99000000.toInt())
                    cornerRadius = 10 * density
                }
            }
            row.addView(TextView(this).apply {
                setTextColor(Color.WHITE)
                textSize = 12f
                this.text = text
                maxLines = 2
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            })
            row.addView(Button(this).apply {
                this.text = "Add key"
                isAllCaps = false
                setOnClickListener { onAdd() }
            })
            val wlp = WindowManager.LayoutParams().apply {
                width = (resources.displayMetrics.widthPixels * 0.6f).toInt()
                height = WindowManager.LayoutParams.WRAP_CONTENT
                this.gravity = gravity
                y = (yDp * density).toInt()
                type = WindowManager.LayoutParams.TYPE_APPLICATION
                flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                format = PixelFormat.TRANSLUCENT
            }
            row.visibility = View.GONE
            windowManager.addView(row, wlp)
            row
        } catch (_: Throwable) { null }
    }

    private fun openKeyFromSample() {
        try { nativeDismissSampleHint() } catch (_: Throwable) {}
        showKeyDialog(prefs.getString(PREF_API_KEY, null) ?: "")
    }

    private fun updateSampleChrome(state: Int) {
        if (state > 0 && sampleChip == null) {
            sampleChip = makeNotice(
                "Sample: Paris. Add a Google key to explore the whole globe",
                Gravity.TOP or Gravity.CENTER_HORIZONTAL, 12) { openKeyFromSample() }
            edgeHint = makeNotice(
                "You've reached the edge of the sample. Add a Google Maps key to load " +
                    "the rest of the world",
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL, 44) { openKeyFromSample() }
        }
        sampleChip?.visibility = if (state > 0) View.VISIBLE else View.GONE
        edgeHint?.visibility = if (state == 2) View.VISIBLE else View.GONE
    }

    private fun showControlsHint() {
        Handler(Looper.getMainLooper()).postDelayed({
            if (!isFinishing) {
                Toast.makeText(
                    this,
                    "Drag: look · Pinch: zoom · 2-finger drag: pan (exits inspect) · " +
                        "Double-tap: inspect a place · 2-finger double-tap: reset view",
                    Toast.LENGTH_LONG,
                ).show()
            }
        }, 2500)
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        pushRotation()
    }

    override fun onResume() {
        super.onResume()
        pushRotation()
    }

    override fun onDestroy() {
        try {
            (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
                .unregisterDisplayListener(displayListener)
        } catch (_: Throwable) {}
        attrHandler.removeCallbacks(refreshRunnable)
        attrBar?.let { try { windowManager.removeViewImmediate(it) } catch (_: Throwable) {} }
        attrBar = null
        for (v in listOf(sampleChip, edgeHint)) {
            v?.let { try { windowManager.removeViewImmediate(it) } catch (_: Throwable) {} }
        }
        sampleChip = null
        edgeHint = null
        super.onDestroy()
    }
}

// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// Thin NativeActivity wrapper. Its jobs:
//   1. Surface the runtime CAMERA permission dialog at first launch (the
//      runtime's face tracker needs the front camera).
//   2. Push the authoritative 4-way display rotation to the native code on
//      launch and on every rotation (including 180° flips, via a
//      DisplayListener). The renderer can't derive the true rotation from its
//      own surface, and Configuration.orientation only distinguishes
//      portrait/landscape (not ROTATION_0 vs ROTATION_180), so we feed it
//      Surface.rotation here. Orientation is NOT locked — the runtime adapts
//      per orientation.
//   3. Route touch: the viewer chrome first (its bars, or anywhere while one of
//      its sheets is open), then the Library page while it shows, then the
//      scene gestures (drag = orbit, pinch = zoom, double-tap = focus,
//      long-press = reset). Back closes a chrome sheet, then the Library.
//   4. The system document picker for the chrome's Open and the Library's
//      "Other files...", and the folder picker for its "Add folder..." (native
//      code can't start an Intent). The Library's folders, Recent and the copies
//      the loaders read live in SceneLibrary; a scene is copied into the app's
//      cache and handed to native by path.
//   5. The system bars' / cutout insets and the reduced-motion setting, for the
//      chrome's layout and its setting chip.

package com.displayxr.gausssplat_vk_android

import android.Manifest
import android.app.AlertDialog
import android.app.NativeActivity
import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.hardware.display.DisplayManager
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.WindowInsets
import android.view.WindowManager

class MainActivity : NativeActivity() {

    companion object {
        private const val REQUEST_CAMERA = 1
        private const val REQUEST_PICK_SCENE = 1001
        private const val REQUEST_ADD_FOLDER = 1002

        // Load the native lib into the JVM so the external JNI function below
        // resolves (NativeActivity also dlopens it for android_main; this load
        // is what binds the Java_… symbol).
        init {
            System.loadLibrary("gausssplat_vk_android")
        }
    }

    // Implemented in main.cpp. rotation = Surface.ROTATION_0/90/180/270 → 0/1/2/3.
    private external fun nativeSetRotation(rotation: Int)

    // Tablet gestures: forward multitouch to native. The runtime's display overlay
    // covers this NativeActivity, so its native InputQueue gets no touchable frame
    // (runtime#499); dispatchTouchEvent is what actually delivers the gesture.
    // Touches on the viewer chrome or the Library page never get here (routeTouchToHud).
    //   nativeOnTouch   — 1-finger orbit, 2-finger pinch-zoom (count>=2 → x1,y1)
    //   nativeFocusAt   — double-tap → raycast focus (tap as +Y-up NDC)
    //   nativeResetView — long-press → reset orbit/zoom/pan
    private external fun nativeOnTouch(action: Int, count: Int, x0: Float, y0: Float, x1: Float, y1: Float)
    private external fun nativeFocusAt(ndcX: Float, ndcY: Float)
    private external fun nativeResetView()

    // Polled: true once when the chrome's Open (or the Library's "Other files...")
    // was tapped -> launch the system document picker.
    private external fun nativeConsumeOpenRequest(): Boolean

    // Hand a picked scene (already copied into app-private storage) to native, with the
    // document it came from (its URI, size in bytes and last-modified time in ms; -1 / 0
    // when unknown): the key of the Library's picture of it.
    private external fun nativeOpenScenePath(path: String, uri: String, size: Long, mtime: Long)
    // A pick that could not be opened before any load (`name`: what the Library called it):
    // the Library comes back with a short message instead of closing on nothing.
    private external fun nativeOpenFailed(name: String)
    // The Library's "Add folder..." was tapped (polled, like the open request).
    private external fun nativeConsumeAddFolderRequest(): Boolean
    // A document the Library picked (Recent, or an added folder): copy it and open it. "" = none.
    private external fun nativeConsumeOpenUri(): String
    // The places changed: list again if the Library shows; a folder index >= 0 shows that folder.
    private external fun nativeLibraryChanged(folderIndex: Int)
    // One implementation for both sides (library_cache.h).
    private external fun nativeLibraryLimits(): IntArray
    private external fun nativeCopyLimits(): LongArray
    private external fun nativeSanitizeName(name: String): String
    private external fun nativeThumbnailKey(uri: String, size: Long, mtime: Long): String
    private external fun nativePlanCopyEviction(
        paths: Array<String>, bytes: LongArray, lastUsed: LongArray, incoming: Long, free: Long,
        maxTotal: Long, minFree: Long, keep: String,
    ): IntArray

    // The Library's user places and copies (thread-safe; first used from any thread).
    private val library by lazy {
        SceneLibrary(
            this, nativeLibraryLimits(), nativeCopyLimits(),
            { name -> nativeSanitizeName(name) },
            { p, b, u, inc, free, max, min, keep -> nativePlanCopyEviction(p, b, u, inc, free, max, min, keep) },
        )
    }

    // Called by native (android_places.cpp) on the Library's catalog thread each time it
    // lists: Recent and the folders' scenes (SceneLibrary.listing()).
    @Suppress("unused")
    fun libraryListing(): String = try {
        library.listing()
    } catch (t: Throwable) {
        android.util.Log.e("gausssplat_vk_android", "library listing failed", t)
        ""
    }

    // Called by native (the render thread) when a document's scene failed to load: it does
    // not stay in Recent.
    @Suppress("unused")
    fun libraryLoadFailed(uri: String) {
        Thread {
            try {
                library.dropRecent(uri)
                nativeLibraryChanged(-1)
            } catch (t: Throwable) {
                android.util.Log.e("gausssplat_vk_android", "dropping $uri from Recent failed", t)
            }
        }.start()
    }

    // Called by native (the render thread) when a folder's remove button is tapped.
    @Suppress("unused")
    fun libraryRemoveFolder(index: Int) {
        try { library.removeFolder(index) } catch (t: Throwable) {
            android.util.Log.e("gausssplat_vk_android", "remove folder failed", t)
        }
    }

    // ── The Library and the viewer chrome (native, 3dgs_common/browser/browser_hud.h) ──
    // True while the Library page shows: every touch is its own, none reaches the scene.
    private external fun nativeBrowserShowing(): Boolean

    // One touch for the HUD (the Library page or the chrome), in window fractions.
    private external fun nativeBrowserTouch(action: Int, fx: Float, fy: Float)

    // Back: true if it closed a chrome sheet or the Library.
    private external fun nativeBrowserBack(): Boolean

    // Does a press at window fraction (fx, fy) land on the chrome? Then the whole
    // gesture goes to nativeBrowserTouch, not to the scene gestures.
    private external fun nativeChromeHit(fx: Float, fy: Float): Boolean

    // The system bars' and the cutout's insets, as window fractions (l, t, r, b).
    private external fun nativeSetInsets(l: Float, t: Float, r: Float, b: Float)

    // The platform's reduced-motion setting (animator duration scale 0).
    private external fun nativeSetReducedMotion(reduced: Boolean)

    private val gestureDetector by lazy {
        GestureDetector(this, object : GestureDetector.SimpleOnGestureListener() {
            override fun onDoubleTap(e: MotionEvent): Boolean {
                val v = window.decorView
                val w = v.width.coerceAtLeast(1).toFloat()
                val h = v.height.coerceAtLeast(1).toFloat()
                // Android touch y=0 at top; NDC +Y up → flip Y.
                val ndcX = 2f * e.x / w - 1f
                val ndcY = 1f - 2f * e.y / h
                try { nativeFocusAt(ndcX, ndcY) } catch (_: Throwable) {}
                return true
            }
            override fun onLongPress(e: MotionEvent) {
                try { nativeResetView() } catch (_: Throwable) {}
            }
        })
    }

    override fun dispatchTouchEvent(event: MotionEvent): Boolean {
        if (routeTouchToHud(event)) return true
        gestureDetector.onTouchEvent(event) // double-tap → focus, long-press → reset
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

    // While the Library shows, every touch is its own (one finger, the first): no
    // scene gesture. Otherwise a press that starts on the viewer chrome (its bars,
    // or anywhere while a sheet is open) is the chrome's, to its release.
    // Coordinates are fractions of the WINDOW (decorView), so they map 1:1 onto the
    // full-window HUD layer.
    private var hudTouchActive = false

    private fun routeTouchToHud(event: MotionEvent): Boolean {
        val showing = try { nativeBrowserShowing() } catch (_: Throwable) { false }
        val decor = window?.decorView
        val w = (decor?.width ?: 0).takeIf { it > 0 } ?: resources.displayMetrics.widthPixels
        val h = (decor?.height ?: 0).takeIf { it > 0 } ?: resources.displayMetrics.heightPixels
        val action = when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> 0
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> 1
            MotionEvent.ACTION_MOVE -> 2
            else -> -1 // a second finger: ignored
        }
        // A press that began on the HUD is finished on it, even if it closed meanwhile.
        if (action == 0) {
            val fx = event.getX(0) / w.toFloat()
            val fy = event.getY(0) / h.toFloat()
            val onChrome = !showing && try { nativeChromeHit(fx, fy) } catch (_: Throwable) { false }
            if (!showing && !onChrome) return false
            hudTouchActive = true
        }
        if (!hudTouchActive) return showing && action != 0
        if (action < 0) return true
        if (action == 1) hudTouchActive = false
        try {
            nativeBrowserTouch(action, event.getX(0) / w.toFloat(), event.getY(0) / h.toFloat())
        } catch (_: Throwable) {
        }
        return true
    }

    // Back closes an open chrome sheet, then the Library; otherwise the default behaviour.
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        val handled = try { nativeBrowserBack() } catch (_: Throwable) { false }
        @Suppress("DEPRECATION")
        if (!handled) super.onBackPressed()
    }

    // True once xrCreateInstance failed with RUNTIME_UNAVAILABLE.
    private external fun nativeRuntimeUnavailable(): Boolean

    // True once the OpenXR instance is up (runtime reached).
    private external fun nativeXrReady(): Boolean

    private val runtimePackage = "org.freedesktop.monado.openxr_runtime.out_of_process"

    // Watch the native bring-up just until it resolves: if the runtime can't be
    // reached, prompt the user to launch DisplayXR first; if it comes up, stop
    // (so the dialog can't re-fire once it's working). Bounded, not an endless
    // poll.
    private fun watchForRuntimeUnavailable() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                var tries = 0
                override fun run() {
                    if (isFinishing) return
                    val unavailable = try { nativeRuntimeUnavailable() } catch (_: Throwable) { false }
                    if (unavailable) {
                        showRuntimeMissingDialog()
                        return // resolved (failed)
                    }
                    val ready = try { nativeXrReady() } catch (_: Throwable) { false }
                    if (ready) return // resolved (working) — stop watching
                    if (tries++ < 15) handler.postDelayed(this, 1000)
                }
            },
            2000, // let the native side finish its retry first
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
                    val intent = packageManager.getLaunchIntentForPackage(runtimePackage)
                    if (intent != null) startActivity(intent)
                    finish()
                }
                .setNegativeButton("Close") { _, _ -> finish() }
                .show()
        } catch (_: Throwable) {
        }
    }

    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayChanged(displayId: Int) = pushRotation()
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
    }

    private fun pushRotation() {
        @Suppress("DEPRECATION")
        val rotation = windowManager.defaultDisplay.rotation  // Surface.ROTATION_*
        try {
            nativeSetRotation(rotation)
        } catch (_: Throwable) {
            // Native lib not bound yet — a later display/config change retries.
        }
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


    override fun onCreate(savedInstanceState: Bundle?) {
        // Do NOT lock orientation — let all four orientations through.
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
        super.onCreate(savedInstanceState)
        // Watching a scene is not input: without this the display dims and sleeps
        // mid-session. A flag on the activity's own window, so it holds only while the
        // activity is visible and needs no release. NativeActivity.onCreate only takes
        // over the window's surface and format; it leaves this flag alone.
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        pushRotation()
        (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
            .registerDisplayListener(displayListener, null)
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.CAMERA), REQUEST_CAMERA)
        }
        watchForRuntimeUnavailable()
        watchForOpenRequest()
        watchInsets()
    }

    // The system bars and the display cutout: the chrome keeps its controls inside
    // them (window fractions, so they map onto the HUD at any size).
    private fun watchInsets() {
        val decor = window?.decorView ?: return
        decor.setOnApplyWindowInsetsListener { v, insets ->
            val w = v.width.toFloat()
            val h = v.height.toFloat()
            if (w > 0f && h > 0f) {
                val l: Int; val t: Int; val r: Int; val b: Int
                if (android.os.Build.VERSION.SDK_INT >= 30) {
                    val i = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                    l = i.left; t = i.top; r = i.right; b = i.bottom
                } else {
                    @Suppress("DEPRECATION")
                    run {
                        l = insets.systemWindowInsetLeft; t = insets.systemWindowInsetTop
                        r = insets.systemWindowInsetRight; b = insets.systemWindowInsetBottom
                    }
                }
                try { nativeSetInsets(l / w, t / h, r / w, b / h) } catch (_: Throwable) {}
            }
            v.onApplyWindowInsets(insets)
        }
        decor.requestApplyInsets()
    }

    private fun pushReducedMotion() {
        val scale = try {
            Settings.Global.getFloat(contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f)
        } catch (_: Throwable) {
            1f
        }
        try { nativeSetReducedMotion(scale == 0f) } catch (_: Throwable) {}
    }

    // ── Open-scene flow (the chrome's Open → the system picker → native load) ──
    // Native can't start an Intent, so a light poll consumes its open request
    // (same polling pattern as watchForRuntimeUnavailable).
    private fun watchForOpenRequest() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                override fun run() {
                    if (isFinishing) return
                    val requested = try { nativeConsumeOpenRequest() } catch (_: Throwable) { false }
                    if (requested) launchScenePicker()
                    val addFolder = try { nativeConsumeAddFolderRequest() } catch (_: Throwable) { false }
                    if (addFolder) launchFolderPicker()
                    val uri = try { nativeConsumeOpenUri() } catch (_: Throwable) { "" }
                    if (uri.isNotEmpty()) Thread { openDocument(Uri.parse(uri), persisted = false) }.start()
                    handler.postDelayed(this, 250)
                }
            },
            2000,
        )
    }

    private fun launchScenePicker() {
        try {
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                // .spz / .ply / .sog have no registered MIME type: let everything
                // through and let the native loader reject what it cannot read.
                type = "*/*"
                // Persistable, so Recent can copy it again after its copy was removed.
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            }
            startActivityForResult(intent, REQUEST_PICK_SCENE)
        } catch (t: Throwable) {
            android.util.Log.e("gausssplat_vk_android", "scene picker launch failed", t)
        }
    }

    // The Library's "Add folder...": the system folder picker (a document tree).
    private fun launchFolderPicker() {
        try {
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            }
            startActivityForResult(intent, REQUEST_ADD_FOLDER)
        } catch (t: Throwable) {
            android.util.Log.e("gausssplat_vk_android", "folder picker launch failed", t)
        }
    }

    // Copy a document into the cache (or reuse its copy) and open it. Off the UI thread.
    private fun openDocument(uri: Uri, persisted: Boolean) {
        // What the Library called it, for a message if it cannot be opened.
        val name = library.recentName(uri.toString()) ?: (uri.lastPathSegment?.substringAfterLast('/') ?: "")
        try {
            val info = library.info(uri)
            if (info == null) {
                // It cannot be read now; its copy may still be here.
                val kept = library.recentCopy(uri.toString())
                if (kept != null) {
                    library.openCopy = kept.copy
                    library.toTop(kept.uri)  // opened again: the top of Recent, as any open
                    nativeLibraryChanged(-1)
                    nativeOpenScenePath(kept.copy, kept.uri, kept.size, kept.mtime)
                    return
                }
                // Gone, or the permission was lost: it leaves Recent, and the Library says so.
                android.util.Log.w("gausssplat_vk_android", "cannot read $uri; dropped from Recent")
                library.dropRecent(uri.toString())
                nativeLibraryChanged(-1)
                nativeOpenFailed(name)
                return
            }
            val key = nativeThumbnailKey(uri.toString(), info.size, info.mtime)
            val fromFolder = library.inFolder(uri.toString())
            val copy = library.copyFor(uri, info, key, persisted || library.isPersisted(uri.toString()), fromFolder)
            if (copy == null) {
                nativeOpenFailed(info.name)
                return
            }
            library.openCopy = copy.absolutePath
            android.util.Log.i("gausssplat_vk_android", "scene staged to ${copy.absolutePath}")
            nativeOpenScenePath(copy.absolutePath, uri.toString(), info.size, info.mtime)
        } catch (t: Throwable) {
            android.util.Log.e("gausssplat_vk_android", "opening $uri failed", t)
            try { nativeOpenFailed(name) } catch (_: Throwable) {}
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK) return
        val uri = data?.data ?: return
        when (requestCode) {
            REQUEST_PICK_SCENE -> {
                // Keep the read permission when the provider allows it: Recent can then copy
                // it again later.
                val persisted = try {
                    contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    true
                } catch (_: Throwable) {
                    false
                }
                // The copy can be large: off the UI thread.
                Thread { openDocument(uri, persisted) }.start()
            }
            REQUEST_ADD_FOLDER -> Thread {
                val index = try { library.addFolder(uri) } catch (_: Throwable) { -1 }
                try { nativeLibraryChanged(index) } catch (_: Throwable) {}
            }.start()
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        pushRotation()
    }

    override fun onResume() {
        super.onResume()
        pushRotation()
        pushReducedMotion()
        // Back from the background with the Library up: its folders may have changed while
        // the app was away, so it lists again (a no-op when the page is not showing).
        try { nativeLibraryChanged(-1) } catch (_: Throwable) {}
    }

    override fun onDestroy() {
        try {
            (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
                .unregisterDisplayListener(displayListener)
        } catch (_: Throwable) {
        }
        super.onDestroy()
    }
}

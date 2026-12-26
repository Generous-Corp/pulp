package com.pulp.render

import android.app.Activity
import android.content.ClipData
import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import android.util.Log
import android.view.DragEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.core.content.FileProvider
import java.io.File
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import com.pulp.PulpApplication
import com.pulp.accessibility.PulpAccessibilityDelegate

/**
 * The surface that the native screen draws to.
 *
 * Everything here runs on the main thread, and so does the native drawing,
 * which Choreographer drives. That is why surfaceDestroyed needs no other thread
 * to stop: once nativeOnSurfaceDestroyed returns, nothing uses the surface.
 */
class PulpSurfaceView(context: Context) : SurfaceView(context), SurfaceHolder.Callback {

    init {
        holder.addCallback(this)
        // TalkBack: route accessibility queries into the C++ view
        // hierarchy via PulpAccessibilityDelegate's JNI bridge (#87).
        isFocusable = true
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_YES
        accessibilityDelegate = PulpAccessibilityDelegate()

        // The space that the system bars and camera cut-outs take, for the padding in C++
        ViewCompat.setOnApplyWindowInsetsListener(this) { _, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            val density = resources.displayMetrics.density
            if (PulpApplication.nativeLoaded) {
                // The C++ view system works in dp.
                nativeSetSafeAreaInsets(
                    bars.top / density, bars.bottom / density,
                    bars.left / density, bars.right / density
                )
                Log.i(TAG, "Safe area insets (dp): top=${bars.top/density} bottom=${bars.bottom/density} left=${bars.left/density} right=${bars.right/density}")
            }
            insets
        }

        // Native file drag-and-drop (inbound): accept dropped files and route
        // their resolved paths into the C++ view tree's dispatch_drop core —
        // the same core the mac/win/linux/iOS hosts use.
        setOnDragListener { _, event -> handleDragEvent(event) }
    }

    // ── Surface Lifecycle ─────────────────────────────────────────────────

    private var adapterQueried = false

    override fun surfaceCreated(holder: SurfaceHolder) {
        Log.i(TAG, "surfaceCreated")
        if (PulpApplication.nativeLoaded) nativeOnSurfaceCreated(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        Log.i(TAG, "surfaceChanged: ${width}x${height} format=$format")
        if (!PulpApplication.nativeLoaded) return
        // The density can change with the display, so it goes along with the size.
        nativeSetDisplayDensity(resources.displayMetrics.density)
        nativeOnSurfaceResized(width, height)
        if (!adapterQueried) recordGpuAdapterIdentity()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        Log.i(TAG, "surfaceDestroyed")
        if (PulpApplication.nativeLoaded) nativeOnSurfaceDestroyed()
    }

    // ── Touch Input ───────────────────────────────────────────────────────

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!PulpApplication.nativeLoaded) return super.onTouchEvent(event)
        return nativeOnTouchEvent(event)
    }

    // ── Drag-and-Drop (inbound) ───────────────────────────────────────────

    private fun handleDragEvent(event: DragEvent): Boolean {
        return when (event.action) {
            // Accept drags that carry at least one item; URIs are resolved at
            // drop time (we can't read them until we hold drop permission).
            DragEvent.ACTION_DRAG_STARTED ->
                (event.clipDescription?.mimeTypeCount ?: 0) > 0
            DragEvent.ACTION_DROP -> onDrop(event)
            DragEvent.ACTION_DRAG_ENTERED,
            DragEvent.ACTION_DRAG_EXITED,
            DragEvent.ACTION_DRAG_LOCATION,
            DragEvent.ACTION_DRAG_ENDED -> true
            else -> false
        }
    }

    private fun onDrop(event: DragEvent): Boolean {
        if (!PulpApplication.nativeLoaded) return false
        val clip = event.clipData ?: return false
        // Reading another app's content:// URIs requires drop permission (API 24+).
        val perms = (context as? Activity)?.requestDragAndDropPermissions(event)
        try {
            val paths = ArrayList<String>(clip.itemCount)
            for (i in 0 until clip.itemCount) {
                val uri = clip.getItemAt(i).uri ?: continue
                resolveUriToCacheFile(uri)?.let { paths.add(it) }
            }
            if (paths.isEmpty()) return false
            nativeOnDrop(paths.toTypedArray(), event.x, event.y)
            return true
        } finally {
            perms?.release()
        }
    }

    // Copy a dropped content URI into the app cache and return its absolute
    // path: the C++ side consumes filesystem paths, and content:// URIs are not
    // openable by path. Best-effort — returns null on any failure.
    private fun resolveUriToCacheFile(uri: Uri): String? {
        return try {
            // The display name comes from an EXTERNAL (source-app) content URI, so
            // it is attacker-controlled: a name like "../databases/x" would escape
            // cacheDir/dropped and let a malicious drag overwrite our private files.
            // File(raw).name strips every path segment (and "..") to a bare leaf.
            val raw = queryDisplayName(uri) ?: "drop_${System.nanoTime()}"
            val name = File(raw).name.ifBlank { "drop_${System.nanoTime()}" }
            val droppedDir = File(context.cacheDir, "dropped").apply { mkdirs() }
            val out = File(droppedDir, name)
            // Defence in depth: refuse anything that still resolves outside the dir.
            if (!out.canonicalPath.startsWith(droppedDir.canonicalPath + File.separator)) {
                Log.w(TAG, "Refusing dropped file outside cache: $raw")
                return null
            }
            context.contentResolver.openInputStream(uri)?.use { input ->
                out.outputStream().use { input.copyTo(it) }
            } ?: return null
            out.absolutePath
        } catch (e: Exception) {
            Log.w(TAG, "Failed to resolve dropped URI $uri: ${e.message}")
            null
        }
    }

    private fun queryDisplayName(uri: Uri): String? {
        if (uri.scheme == "file") return uri.path?.let { File(it).name }
        return try {
            context.contentResolver.query(
                uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null
            )?.use { c ->
                if (c.moveToFirst()) {
                    val idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (idx >= 0) c.getString(idx) else null
                } else null
            }
        } catch (e: Exception) {
            null
        }
    }

    // ── Drag-and-Drop (outbound) ──────────────────────────────────────────

    // Called from C++, on the main thread, when a drag of files starts in the
    // view tree. Runs startDragAndDrop with FileProvider content URIs and returns
    // whether the drag started.
    @Suppress("unused")  // called via JNI
    fun startFileDrag(paths: Array<String>): Boolean {
        val clip = buildDragClip(paths) ?: return false
        val flags = DRAG_FLAG_GLOBAL or DRAG_FLAG_GLOBAL_URI_READ
        return startDragAndDrop(clip, DragShadowBuilder(this), null, flags)
    }

    private fun buildDragClip(paths: Array<String>): ClipData? {
        val authority = "${context.packageName}.fileprovider"
        var clip: ClipData? = null
        for (p in paths) {
            val file = File(p)
            if (!file.exists()) continue
            val uri: Uri = try {
                FileProvider.getUriForFile(context, authority, file)
            } catch (e: IllegalArgumentException) {
                // File lives outside the FileProvider's configured roots.
                Log.w(TAG, "Not shareable via FileProvider: $p (${e.message})")
                continue
            }
            val item = ClipData.Item(uri)
            if (clip == null) {
                clip = ClipData(file.name, arrayOf("application/octet-stream"), item)
            } else {
                clip.addItem(item)
            }
        }
        return clip
    }

    /**
     * Hand the adapter Dawn just initialized to the driver policy, so the next
     * launch can check it against the Vulkan blocklist. The policy decision is
     * made before any adapter exists, so a persisted identity is the only thing
     * it can consult.
     */
    private fun recordGpuAdapterIdentity() {
        adapterQueried = true
        val info = nativeGetGpuAdapterInfo()
        if (info == null || info.size < 3) {
            Log.w(TAG, "No GPU adapter identity reported; blocklist stays unevaluated")
            return
        }
        val identity = GpuDriverPolicy.GpuAdapterIdentity(info[0], info[1], info[2])
        Log.i(TAG, "GPU adapter: ${identity.name} / ${identity.vendor} / ${identity.driver}")
        GpuDriverPolicy.rememberAdapter(context, identity)
    }

    // ── Native Methods ────────────────────────────────────────────────────

    // Display density — before every nativeOnSurfaceResized
    private external fun nativeSetDisplayDensity(density: Float)
    // Safe area insets (dp) — status bar, nav bar, notch
    private external fun nativeSetSafeAreaInsets(top: Float, bottom: Float, left: Float, right: Float)

    // Surface lifecycle
    private external fun nativeOnSurfaceCreated(surface: Surface)
    private external fun nativeOnSurfaceResized(width: Int, height: Int)
    private external fun nativeOnSurfaceDestroyed()

    // Adapter identity — valid only after nativeOnSurfaceResized has initialized
    // Dawn; null before that and after the surface is destroyed
    private external fun nativeGetGpuAdapterInfo(): Array<String>?

    private external fun nativeOnTouchEvent(event: MotionEvent): Boolean

    // File drop — absolute cache-file paths resolved from the drag's ClipData
    private external fun nativeOnDrop(paths: Array<String>, x: Float, y: Float)

    companion object {
        private const val TAG = PulpApplication.LOG_TAG
    }
}

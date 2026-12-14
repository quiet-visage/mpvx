package dev.mpvx.android

import android.Manifest
import android.app.Activity
import android.app.NativeActivity
import android.app.PendingIntent
import android.app.PictureInPictureParams
import android.app.RemoteAction
import android.content.ActivityNotFoundException
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.drawable.Icon
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.DocumentsContract
import android.util.Log
import android.util.Rational
import android.view.WindowManager

/**
 * The Kotlin layer of mpvx (docs/android-port-spec.md §5.1): only what native code cannot do.
 * The UI and playback run in libmpvx.so, started by NativeActivity; Slint's own Java helper
 * handles insets, the soft keyboard and Back.
 *
 * Native -> Kotlin: the public methods below, called over JNI from any native thread. Anything
 * that touches the window or starts an activity is posted to the UI thread.
 * Kotlin -> native: the external functions, called on the UI thread; native code posts them to
 * the Slint event loop.
 */
class MpvxActivity : NativeActivity() {
    private val audioManager by lazy { getSystemService(Context.AUDIO_SERVICE) as AudioManager }
    private var focusRequest: AudioFocusRequest? = null
    private var noisyRegistered = false
    private var pipReceiverRegistered = false

    // UI thread only.
    private var playing = false
    private var inPlayer = false
    private var videoAspect = 0.0
    private var mediaTitle = ""
    // Background audio (§5.4): the playback.background_audio setting, and the headphones button
    // (one time, until the app is back in front).
    private var backgroundAudio = false
    private var backgroundRequested = false

    override fun onCreate(savedInstanceState: Bundle?) {
        instance = this
        System.loadLibrary("mpvx")
        val movies = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES)
        nativeInit(
            filesDir.absolutePath,
            cacheDir.absolutePath,
            getExternalFilesDir(null)?.absolutePath ?: "",
            movies.absolutePath,
            hasMediaPermission(),
            Build.VERSION.SDK_INT,
            // A recreated activity (process death, spec §5.2) gets its launch intent again: opening
            // it would replay a file the user may have left long ago. The library's Continue
            // Watching has what was playing.
            if (savedInstanceState == null) targetOf(intent) ?: "" else "",
        )
        super.onCreate(savedInstanceState)
        if (savedInstanceState == null && !hasMediaPermission()) {
            requestPermissions(arrayOf(mediaPermission()), REQ_MEDIA_PERMISSION)
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        targetOf(intent)?.let { nativeOpen(it) }
    }

    override fun onStart() {
        super.onStart()
        // Back in front: the video takes over from background audio again.
        backgroundRequested = false
        PlaybackService.stop(this)
        updatePip()
    }

    override fun onPause() {
        // Before NativeActivity's own onPause, which waits for the native thread.
        nativeOnEvent(EVENT_PAUSE, isInPictureInPictureMode || keepAudio())
        super.onPause()
    }

    override fun onStop() {
        // Screen locked, Home, another app, or the PiP window closed. Hidden, the video track is
        // released with the surface; with background audio the sound plays on (§5.4).
        val keep = !isChangingConfigurations && keepAudio()
        if (keep) PlaybackService.start(this, mediaTitle, playing)
        nativeOnEvent(EVENT_STOP, keep)
        super.onStop()
    }

    /** The headphones button, or the setting while something plays. */
    private fun keepAudio(): Boolean = backgroundRequested || (backgroundAudio && playing)

    override fun onDestroy() {
        if (instance === this) instance = null
        PlaybackService.stop(this)
        abandonAudio()
        if (pipReceiverRegistered) {
            unregisterReceiver(pipReceiver)
            pipReceiverRegistered = false
        }
        super.onDestroy()
    }

    @Deprecated("Deprecated in Java")
    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        @Suppress("DEPRECATION")
        if (level >= TRIM_MEMORY_RUNNING_LOW) nativeOnEvent(EVENT_TRIM_MEMORY, false)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_MEDIA_PERMISSION) nativeOnEvent(EVENT_MEDIA_PERMISSION, hasMediaPermission())
    }

    // ------------------------------------------------------------------ intents (§6.2)

    /** The file, URL or content URI a VIEW/SEND intent asks to play, or null. */
    private fun targetOf(intent: Intent?): String? {
        intent ?: return null
        return when (intent.action) {
            Intent.ACTION_VIEW -> intent.data?.let { uriTarget(it) }
            Intent.ACTION_SEND -> {
                val text = intent.getStringExtra(Intent.EXTRA_TEXT)?.trim()
                if (!text.isNullOrEmpty()) {
                    text
                } else {
                    @Suppress("DEPRECATION")
                    (intent.getParcelableExtra(Intent.EXTRA_STREAM) as? Uri)?.let { uriTarget(it) }
                }
            }
            else -> null
        }
    }

    private fun uriTarget(uri: Uri): String = if (uri.scheme == "file") uri.path ?: uri.toString() else uri.toString()

    // ------------------------------------------------------------------ SAF picker (§6.3)

    /** ACTION_OPEN_DOCUMENT(_TREE). The result goes to nativeOnPickerResult(id, uri-or-null). */
    @Suppress("unused") // JNI
    fun openDocument(id: Int, directory: Boolean, mimeTypes: Array<String>, title: String) {
        runOnUiThread {
            val intent = if (directory) {
                Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
            } else {
                Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = if (mimeTypes.size == 1) mimeTypes[0] else "*/*"
                    if (mimeTypes.size > 1) putExtra(Intent.EXTRA_MIME_TYPES, mimeTypes)
                }
            }
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            if (title.isNotEmpty()) intent.putExtra(Intent.EXTRA_TITLE, title)
            try {
                @Suppress("DEPRECATION")
                startActivityForResult(intent, REQ_PICKER_BASE + id)
            } catch (e: ActivityNotFoundException) {
                Log.w(TAG, "no document picker", e)
                nativeOnPickerResult(id, null)
            }
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode < REQ_PICKER_BASE) return
        val id = requestCode - REQ_PICKER_BASE
        val uri = if (resultCode == Activity.RESULT_OK) data?.data else null
        if (uri != null) {
            // Library roots and history entries must stay openable after a restart.
            try {
                contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            } catch (e: SecurityException) {
                Log.w(TAG, "no persistable grant for $uri", e)
            }
        }
        nativeOnPickerResult(id, uri?.toString())
    }

    // ------------------------------------------------------------------ content access (§6.2)

    /** A detached, readable fd for a content URI, or -1. Any thread. */
    @Suppress("unused") // JNI
    fun openFd(uri: String): Int = try {
        contentResolver.openFileDescriptor(Uri.parse(uri), "r")?.detachFd() ?: -1
    } catch (e: Exception) {
        Log.w(TAG, "openFd $uri: $e")
        -1
    }

    @Suppress("unused") // JNI
    fun treeAvailable(tree: String): Boolean = try {
        val treeUri = Uri.parse(tree)
        val granted = contentResolver.persistedUriPermissions.any { it.uri == treeUri && it.isReadPermission }
        granted && documentRow(treeUri, rootDocumentUri(treeUri)) != null
    } catch (e: Exception) {
        false
    }

    @Suppress("unused") // JNI
    fun documentName(uri: String): String? = try {
        val u = Uri.parse(uri)
        val doc = if (DocumentsContract.isTreeUri(u) && !DocumentsContract.isDocumentUri(this, u)) rootDocumentUri(u) else u
        contentResolver.query(doc, arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }
    } catch (e: Exception) {
        null
    }

    /** Rows (see row()) for the children of `folder`, a document URI under `tree` or the tree itself. */
    @Suppress("unused") // JNI
    fun listChildren(tree: String, folder: String): Array<String> {
        val treeUri = Uri.parse(tree)
        val parentId = folderDocumentId(treeUri, folder) ?: return emptyArray()
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentId)
        val out = ArrayList<String>()
        try {
            contentResolver.query(children, COLUMNS, null, null, null)?.use { c ->
                while (c.moveToNext()) {
                    val id = c.getString(0) ?: continue
                    out += row(DocumentsContract.buildDocumentUriUsingTree(treeUri, id), c.getString(1), c.getString(2),
                        if (c.isNull(3)) 0 else c.getLong(3), if (c.isNull(4)) 0 else c.getLong(4), id)
                }
            }
        } catch (e: Exception) {
            Log.w(TAG, "listChildren $folder: $e")
        }
        return out.toTypedArray()
    }

    /** One row for a document under `tree`, or none if it is gone. */
    @Suppress("unused") // JNI
    fun documentInfo(tree: String, uri: String): Array<String> {
        val row = documentRow(Uri.parse(tree), Uri.parse(uri)) ?: return emptyArray()
        return arrayOf(row)
    }

    /** Rows from the tree's root down to `uri` (DocumentsContract.findDocumentPath), names included. */
    @Suppress("unused") // JNI
    fun documentPath(tree: String, uri: String): Array<String> = try {
        val treeUri = Uri.parse(tree)
        val path = DocumentsContract.findDocumentPath(contentResolver, Uri.parse(uri))
        path?.path.orEmpty().mapNotNull { id ->
            documentRow(treeUri, DocumentsContract.buildDocumentUriUsingTree(treeUri, id))
        }.toTypedArray()
    } catch (e: Exception) {
        emptyArray()
    }

    private fun rootDocumentUri(treeUri: Uri): Uri =
        DocumentsContract.buildDocumentUriUsingTree(treeUri, DocumentsContract.getTreeDocumentId(treeUri))

    private fun folderDocumentId(treeUri: Uri, folder: String): String? = try {
        val f = Uri.parse(folder)
        if (DocumentsContract.isDocumentUri(this, f)) DocumentsContract.getDocumentId(f) else DocumentsContract.getTreeDocumentId(treeUri)
    } catch (e: Exception) {
        null
    }

    private fun documentRow(treeUri: Uri, doc: Uri): String? = try {
        contentResolver.query(doc, COLUMNS, null, null, null)?.use { c ->
            if (!c.moveToFirst()) return@use null
            val id = c.getString(0) ?: return@use null
            row(DocumentsContract.buildDocumentUriUsingTree(treeUri, id), c.getString(1), c.getString(2),
                if (c.isNull(3)) 0 else c.getLong(3), if (c.isNull(4)) 0 else c.getLong(4), id)
        }
    } catch (e: Exception) {
        null
    }

    /** uri, name, mime, size, mtime (ms), document id; separated by U+001F (saf_tree_source.cpp). */
    private fun row(uri: Uri, name: String?, mime: String?, size: Long, mtime: Long, id: String): String =
        listOf(uri.toString(), name.orEmpty(), mime.orEmpty(), size.toString(), mtime.toString(), id).joinToString(SEP)

    // ------------------------------------------------------------------ URLs (§3.3)

    @Suppress("unused") // JNI
    fun openUrl(url: String): Boolean {
        val uri = Uri.parse(url)
        if (uri.scheme != "http" && uri.scheme != "https") return false
        runOnUiThread {
            try {
                startActivity(Intent(Intent.ACTION_VIEW, uri).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            } catch (e: ActivityNotFoundException) {
                Log.w(TAG, "no handler for $url")
            }
        }
        return true
    }

    // ------------------------------------------------------------------ playback state (§5.4, §8.6, §9)

    @Suppress("unused") // JNI
    fun onPlayingChanged(isPlaying: Boolean) {
        runOnUiThread {
            playing = isPlaying
            PlaybackService.update(playing = isPlaying)
            // Keep the screen on only while actually playing (§9).
            if (isPlaying) {
                window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                requestAudio()
            } else {
                window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            }
            updatePip()
        }
    }

    @Suppress("unused") // JNI
    fun onVideoAspectChanged(aspect: Double) {
        runOnUiThread {
            videoAspect = aspect
            updatePip()
        }
    }

    @Suppress("unused") // JNI
    fun onPlayerViewChanged(player: Boolean) {
        runOnUiThread {
            inPlayer = player
            updatePip()
        }
    }

    @Suppress("unused") // JNI
    fun onMediaTitle(title: String) {
        runOnUiThread {
            mediaTitle = title
            PlaybackService.update(title = title)
        }
    }

    @Suppress("unused") // JNI
    fun onBackgroundAudioChanged(enabled: Boolean) {
        runOnUiThread { backgroundAudio = enabled }
    }

    /**
     * The headphones button (§5.4): leave the app with only the sound playing. Native code has
     * already resumed playback if it was paused. PiP is held off so the task really goes away.
     */
    @Suppress("unused") // JNI
    fun playAudioInBackground() {
        runOnUiThread {
            backgroundRequested = true
            updatePip()
            moveTaskToBack(true)
        }
    }

    /** Media session / notification play and pause (PlaybackService). */
    private fun setPlaying(want: Boolean) {
        if (want != playing) nativeOnEvent(EVENT_TOGGLE_PAUSE, false)
    }

    /** Brightness gesture (§8.3): the window's brightness only, never the system setting. */
    @Suppress("unused") // JNI
    fun adjustBrightness(delta: Float) {
        runOnUiThread {
            val attrs = window.attributes
            val current = if (attrs.screenBrightness >= 0f) {
                attrs.screenBrightness
            } else {
                android.provider.Settings.System.getInt(contentResolver, android.provider.Settings.System.SCREEN_BRIGHTNESS, 128) / 255f
            }
            attrs.screenBrightness = (current + delta).coerceIn(0.01f, 1f)
            window.attributes = attrs
        }
    }

    private fun requestAudio() {
        if (focusRequest == null) {
            focusRequest = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                        .build(),
                )
                .setOnAudioFocusChangeListener { change ->
                    // Calls and other players: pause. Ducking is left to the system.
                    if (change == AudioManager.AUDIOFOCUS_LOSS || change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT) {
                        nativeOnEvent(EVENT_AUDIO_INTERRUPTED, false)
                    }
                }
                .build()
        }
        focusRequest?.let { audioManager.requestAudioFocus(it) }
        if (!noisyRegistered) {
            registerReceiver(noisyReceiver, IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY))
            noisyRegistered = true
        }
    }

    private fun abandonAudio() {
        focusRequest?.let { audioManager.abandonAudioFocusRequest(it) }
        if (noisyRegistered) {
            unregisterReceiver(noisyReceiver)
            noisyRegistered = false
        }
    }

    private val noisyReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) nativeOnEvent(EVENT_AUDIO_INTERRUPTED, false)
        }
    }

    // ------------------------------------------------------------------ picture-in-picture (§8.6)

    private fun pipAllowed(): Boolean = inPlayer && videoAspect > 0.0 && !backgroundRequested &&
        packageManager.hasSystemFeature(PackageManager.FEATURE_PICTURE_IN_PICTURE)

    private fun pipParams(): PictureInPictureParams {
        // PiP accepts aspect ratios between 1:2.39 and 2.39:1, checked after rounding to a
        // Rational: keep a margin.
        val clamped = videoAspect.coerceIn(0.42, 2.38)
        val builder = PictureInPictureParams.Builder()
            .setAspectRatio(Rational((clamped * 10000).toInt(), 10000))
            .setActions(listOf(playPauseAction()))
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            builder.setAutoEnterEnabled(playing && pipAllowed())
            builder.setSeamlessResizeEnabled(true)
        }
        return builder.build()
    }

    private fun updatePip() {
        if (!packageManager.hasSystemFeature(PackageManager.FEATURE_PICTURE_IN_PICTURE)) return
        if (videoAspect <= 0.0) return // nothing to show yet
        try {
            setPictureInPictureParams(pipParams())
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "PiP params: $e")
        }
    }

    // Home while playing in the player: picture-in-picture. API 31+ uses auto-enter instead.
    override fun onUserLeaveHint() {
        super.onUserLeaveHint()
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S && playing && pipAllowed()) {
            try {
                enterPictureInPictureMode(pipParams())
            } catch (e: IllegalStateException) {
                Log.w(TAG, "enterPictureInPictureMode: $e")
            }
        }
    }

    override fun onPictureInPictureModeChanged(isInPictureInPictureMode: Boolean, newConfig: Configuration) {
        super.onPictureInPictureModeChanged(isInPictureInPictureMode, newConfig)
        if (isInPictureInPictureMode && !pipReceiverRegistered) {
            val filter = IntentFilter(ACTION_PIP_PLAY_PAUSE)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                registerReceiver(pipReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
            } else {
                registerReceiver(pipReceiver, filter)
            }
            pipReceiverRegistered = true
        } else if (!isInPictureInPictureMode && pipReceiverRegistered) {
            unregisterReceiver(pipReceiver)
            pipReceiverRegistered = false
        }
        nativeOnEvent(EVENT_PIP_CHANGED, isInPictureInPictureMode)
    }

    private fun playPauseAction(): RemoteAction {
        val intent = Intent(ACTION_PIP_PLAY_PAUSE).setPackage(packageName)
        val pending = PendingIntent.getBroadcast(this, 0, intent, PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val icon = Icon.createWithResource(this, if (playing) android.R.drawable.ic_media_pause else android.R.drawable.ic_media_play)
        val label = if (playing) "Pause" else "Play"
        return RemoteAction(icon, label, label, pending)
    }

    private val pipReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == ACTION_PIP_PLAY_PAUSE) nativeOnEvent(EVENT_TOGGLE_PAUSE, false)
        }
    }

    // ------------------------------------------------------------------ permissions (§6.2)

    private fun mediaPermission(): String = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
        Manifest.permission.READ_MEDIA_VIDEO
    } else {
        Manifest.permission.READ_EXTERNAL_STORAGE
    }

    private fun hasMediaPermission(): Boolean = checkSelfPermission(mediaPermission()) == PackageManager.PERMISSION_GRANTED

    // ------------------------------------------------------------------ native

    private external fun nativeInit(
        filesDir: String,
        cacheDir: String,
        externalFilesDir: String,
        moviesDir: String,
        mediaGranted: Boolean,
        sdkInt: Int,
        target: String,
    )
    private external fun nativeOpen(target: String)
    private external fun nativeOnPickerResult(id: Int, uri: String?)
    private external fun nativeOnEvent(event: Int, arg: Boolean)

    companion object {
        // The running activity, for PlaybackService's controls. Main thread only.
        private var instance: MpvxActivity? = null

        /** Play or pause from the media notification or the lock screen. Main thread. */
        fun setPlayingFromRemote(want: Boolean) {
            instance?.setPlaying(want)
        }

        private const val TAG = "mpvx"
        private const val SEP = "\u001f"
        private const val REQ_MEDIA_PERMISSION = 1
        private const val REQ_PICKER_BASE = 0x1000
        private const val ACTION_PIP_PLAY_PAUSE = "dev.mpvx.android.PIP_PLAY_PAUSE"

        // Must match NativeEvent in src/platform/android/entry.cpp.
        private const val EVENT_PAUSE = 0
        private const val EVENT_STOP = 1
        private const val EVENT_TRIM_MEMORY = 2
        private const val EVENT_PIP_CHANGED = 3
        private const val EVENT_MEDIA_PERMISSION = 4
        private const val EVENT_AUDIO_INTERRUPTED = 5
        private const val EVENT_TOGGLE_PAUSE = 6

        private val COLUMNS = arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_SIZE,
            DocumentsContract.Document.COLUMN_LAST_MODIFIED,
        )
    }
}

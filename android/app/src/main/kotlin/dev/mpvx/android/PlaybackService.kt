package dev.mpvx.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.drawable.Icon
import android.media.MediaMetadata
import android.media.session.MediaSession
import android.media.session.PlaybackState
import android.os.Build
import android.os.IBinder
import android.util.Log

/**
 * Background audio (docs/android-port-spec.md §5.4): while mpvx is hidden and keeps playing
 * sound, this foreground service keeps the process from being frozen, and its media session
 * gives the notification and the lock screen play/pause controls.
 *
 * MpvxActivity starts it in onStop and stops it in onStart. Playback itself stays in the
 * native player; the controls go back through MpvxActivity.
 *
 * Title and play state live in the companion, written by the activity whether or not the
 * service is up yet, so a change made while it starts isn't lost. Stopping before the service
 * reached startForeground() is deferred to onStartCommand: Android ends the app when a service
 * started with startForegroundService() goes away before that.
 */
class PlaybackService : Service() {
    private var session: MediaSession? = null
    private var foreground = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL, "Background audio", NotificationManager.IMPORTANCE_LOW).apply {
                description = "Shown while mpvx plays sound in the background"
                setShowBadge(false)
            },
        )
        session = MediaSession(this, "mpvx").apply {
            setCallback(object : MediaSession.Callback() {
                override fun onPlay() = MpvxActivity.setPlayingFromRemote(true)
                override fun onPause() = MpvxActivity.setPlayingFromRemote(false)
                override fun onStop() = MpvxActivity.setPlayingFromRemote(false)
            })
            setSessionActivity(openAppIntent())
            isActive = true
        }
        current = this
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            // Notification buttons below API 33 (the media session drives them from 33 on).
            ACTION_PLAY -> MpvxActivity.setPlayingFromRemote(true)
            ACTION_PAUSE -> MpvxActivity.setPlayingFromRemote(false)
        }
        val notification = refresh()
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
            } else {
                startForeground(NOTIFICATION_ID, notification)
            }
            foreground = true
        } catch (e: Exception) {
            // ForegroundServiceStartNotAllowedException and the like: audio still plays until
            // the system freezes the process.
            Log.w(TAG, "background audio service: $e")
            stopSelf()
            return START_NOT_STICKY
        }
        // The app came back (or the button belongs to an old notification) before this ran.
        if (!wanted) stopNow()
        return START_NOT_STICKY
    }

    // Swiped away from Recents: nothing is left to bring the player back, so playback stops.
    override fun onTaskRemoved(rootIntent: Intent?) {
        MpvxActivity.setPlayingFromRemote(false)
        wanted = false
        stopNow()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        if (current === this) current = null
        foreground = false
        session?.release()
        session = null
        super.onDestroy()
    }

    private fun stopNow() {
        stopForeground(STOP_FOREGROUND_REMOVE)
        foreground = false
        stopSelf()
    }

    private fun showState() {
        if (foreground) getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, refresh())
    }

    /** Updates the media session and returns the matching notification. */
    private fun refresh(): Notification {
        val shown = title.ifEmpty { "mpvx" }
        session?.setMetadata(MediaMetadata.Builder().putString(MediaMetadata.METADATA_KEY_TITLE, shown).build())
        session?.setPlaybackState(
            PlaybackState.Builder()
                .setActions(PlaybackState.ACTION_PLAY or PlaybackState.ACTION_PAUSE or PlaybackState.ACTION_PLAY_PAUSE or PlaybackState.ACTION_STOP)
                .setState(if (playing) PlaybackState.STATE_PLAYING else PlaybackState.STATE_PAUSED, PlaybackState.PLAYBACK_POSITION_UNKNOWN, 1f)
                .build(),
        )
        // Pause while playing, Play while paused: each its own intent, never a toggle.
        val button = PendingIntent.getService(
            this, if (playing) 1 else 0,
            Intent(this, PlaybackService::class.java).setAction(if (playing) ACTION_PAUSE else ACTION_PLAY),
            PendingIntent.FLAG_IMMUTABLE,
        )
        val label = if (playing) "Pause" else "Play"
        val icon = Icon.createWithResource(this, if (playing) android.R.drawable.ic_media_pause else android.R.drawable.ic_media_play)
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_playback)
            .setContentTitle(shown)
            .setContentText("Playing audio in the background")
            .setContentIntent(openAppIntent())
            .setOngoing(playing)
            .setVisibility(Notification.VISIBILITY_PUBLIC)
            .addAction(Notification.Action.Builder(icon, label, button).build())
            .setStyle(Notification.MediaStyle().setMediaSession(session?.sessionToken).setShowActionsInCompactView(0))
            .build()
    }

    private fun openAppIntent(): PendingIntent = PendingIntent.getActivity(
        this, 0, Intent(this, MpvxActivity::class.java), PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
    )

    companion object {
        private const val TAG = "mpvx"
        private const val CHANNEL = "background_audio"
        private const val NOTIFICATION_ID = 1
        private const val ACTION_PLAY = "dev.mpvx.android.PLAY"
        private const val ACTION_PAUSE = "dev.mpvx.android.PAUSE"

        // Main thread only.
        private var current: PlaybackService? = null
        private var title = ""
        private var playing = true
        private var wanted = false  // between start() and stop()

        fun start(context: Context, title: String, playing: Boolean) {
            this.title = title
            this.playing = playing
            wanted = true
            try {
                context.startForegroundService(Intent(context, PlaybackService::class.java))
            } catch (e: Exception) {
                wanted = false
                Log.w(TAG, "background audio service: $e")
            }
        }

        /** Safe at any time; a service still starting stops once it is in the foreground. */
        fun stop(@Suppress("UNUSED_PARAMETER") context: Context) {
            wanted = false
            current?.let { if (it.foreground) it.stopNow() }
        }

        /** Keeps the notification and lock screen controls in step, also before the service is up. */
        fun update(title: String? = null, playing: Boolean? = null) {
            title?.let { this.title = it }
            playing?.let { this.playing = it }
            current?.showState()
        }
    }
}

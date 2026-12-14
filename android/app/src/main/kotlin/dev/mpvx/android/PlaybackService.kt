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
 */
class PlaybackService : Service() {
    private var session: MediaSession? = null
    private var title = ""
    private var playing = true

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
            // Notification button below API 33 (the media session drives it from 33 on).
            ACTION_TOGGLE -> MpvxActivity.setPlayingFromRemote(!playing)
            else -> {
                title = intent?.getStringExtra(EXTRA_TITLE).orEmpty()
                playing = intent?.getBooleanExtra(EXTRA_PLAYING, true) ?: true
            }
        }
        val notification = refresh()
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
            } else {
                startForeground(NOTIFICATION_ID, notification)
            }
        } catch (e: Exception) {
            // ForegroundServiceStartNotAllowedException and the like: audio still plays until
            // the system freezes the process.
            Log.w(TAG, "background audio service: $e")
            stopSelf()
        }
        return START_NOT_STICKY
    }

    // Swiped away from Recents: nothing is left to bring the player back, so playback stops.
    override fun onTaskRemoved(rootIntent: Intent?) {
        MpvxActivity.setPlayingFromRemote(false)
        stopSelf()
        super.onTaskRemoved(rootIntent)
    }

    override fun onDestroy() {
        current = null
        session?.release()
        session = null
        super.onDestroy()
    }

    private fun update(newTitle: String?, newPlaying: Boolean?) {
        newTitle?.let { title = it }
        newPlaying?.let { playing = it }
        getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, refresh())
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
        val toggle = PendingIntent.getService(
            this, 0, Intent(this, PlaybackService::class.java).setAction(ACTION_TOGGLE),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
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
            .addAction(Notification.Action.Builder(icon, label, toggle).build())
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
        private const val ACTION_TOGGLE = "dev.mpvx.android.TOGGLE"
        private const val EXTRA_TITLE = "title"
        private const val EXTRA_PLAYING = "playing"

        // Main thread only.
        private var current: PlaybackService? = null

        fun start(context: Context, title: String, playing: Boolean) {
            val intent = Intent(context, PlaybackService::class.java)
                .putExtra(EXTRA_TITLE, title)
                .putExtra(EXTRA_PLAYING, playing)
            try {
                context.startForegroundService(intent)
            } catch (e: Exception) {
                Log.w(TAG, "background audio service: $e")
            }
        }

        fun stop(context: Context) {
            if (current != null) context.stopService(Intent(context, PlaybackService::class.java))
        }

        /** Keeps the notification and lock screen controls in step; no-op when not running. */
        fun update(title: String? = null, playing: Boolean? = null) {
            current?.update(title, playing)
        }
    }
}

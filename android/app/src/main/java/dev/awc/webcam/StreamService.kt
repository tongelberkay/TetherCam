package dev.awc.webcam

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import androidx.core.app.NotificationCompat
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Foreground service owning the TCP server and the camera pipeline. */
class StreamService : Service(), StreamServer.Listener, CameraStreamer.Sink {
    private lateinit var server: StreamServer
    private lateinit var streamer: CameraStreamer
    private var wakeLock: PowerManager.WakeLock? = null
    private var reqWidth = 1920
    private var reqHeight = 1080
    private var reqFps = 30
    private var streamOn = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        startForegroundCompat()
        wakeLock = (getSystemService(Context.POWER_SERVICE) as PowerManager)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "awc:stream").apply { acquire() }
        streamer = CameraStreamer(this, this)
        current = streamer
        server = StreamServer(Protocol.DEFAULT_PORT, this).apply { start() }
        running = true
        status = "Waiting for PC on port ${Protocol.DEFAULT_PORT}"
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_SWITCH_CAMERA) streamer.switchCamera()
        return START_STICKY
    }

    override fun onDestroy() {
        running = false
        status = "Stopped"
        server.stop()
        streamer.release()
        wakeLock?.release()
        super.onDestroy()
    }

    private fun startForegroundCompat() {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (Build.VERSION.SDK_INT >= 26) {
            nm.createNotificationChannel(NotificationChannel(CHANNEL, getString(R.string.notif_channel), NotificationManager.IMPORTANCE_LOW))
        }
        val pi = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_UPDATE_CURRENT or (if (Build.VERSION.SDK_INT >= 23) PendingIntent.FLAG_IMMUTABLE else 0)
        )
        val n: Notification = NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.ic_menu_camera)
            .setContentTitle(getString(R.string.app_name))
            .setContentText(getString(R.string.notif_text, Protocol.DEFAULT_PORT))
            .setContentIntent(pi)
            .setOngoing(true)
            .build()
        if (Build.VERSION.SDK_INT >= 29) startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA)
        else startForeground(1, n)
    }

    // StreamServer.Listener
    override fun onClientConnected(address: String) {
        status = "PC connected ($address)"
    }

    override fun onClientDisconnected() {
        status = "Waiting for PC on port ${Protocol.DEFAULT_PORT}"
        streamOn = false
        streamer.stop()
    }

    override fun onCommand(cmd: Int, args: ByteBuffer) {
        when (cmd) {
            Protocol.CMD_SET_CONTROL -> if (args.remaining() >= 12) {
                val id = args.int; val value = args.int; val f = args.int
                streamer.setControl(id, value, f and Protocol.CTL_FLAG_AUTO != 0)
            }
            Protocol.CMD_KEYFRAME -> streamer.requestKeyframe()
            Protocol.CMD_CONFIGURE -> if (args.remaining() >= 12) {
                reqWidth = args.int; reqHeight = args.int; reqFps = args.int
                if (streamOn) streamer.start(reqWidth, reqHeight, reqFps)
            }
            Protocol.CMD_STREAM_ON -> if (!streamOn) {
                streamOn = true
                streamer.start(reqWidth, reqHeight, reqFps)
            }
            Protocol.CMD_STREAM_OFF -> {
                streamOn = false
                streamer.stop()
                status = "PC connected (idle)"
            }
            Protocol.CMD_SWITCH_CAMERA -> streamer.switchCamera()
            Protocol.CMD_TORCH -> if (args.remaining() >= 4) streamer.setTorch(args.int != 0)
            Protocol.CMD_CENTER_STAGE -> if (args.remaining() >= 4) streamer.setCenterStage(args.int != 0)
        }
    }

    override fun onFramesDropped() = streamer.requestKeyframe()

    // CameraStreamer.Sink
    override fun onStarted(width: Int, height: Int, fps: Int, caps: List<Protocol.ControlCap>) {
        status = "Streaming ${width}x$height @ $fps"
        server.send(Protocol.MSG_HELLO, 0, Protocol.hello(width, height, fps, "${Build.MANUFACTURER} ${Build.MODEL}"))
        server.send(Protocol.MSG_CAPS, 0, Protocol.caps(caps))
    }

    override fun onConfig(data: ByteArray) {
        server.send(Protocol.MSG_CONFIG, 0, ByteBuffer.wrap(data))
    }

    override fun onFrame(data: ByteArray, ptsUs: Long, keyframe: Boolean) {
        val pts = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(ptsUs).apply { flip() }
        server.send(Protocol.MSG_FRAME, if (keyframe) Protocol.FLAG_KEYFRAME else 0, pts, ByteBuffer.wrap(data))
    }

    override fun onError(message: String) {
        status = "Error: $message"
    }

    companion object {
        const val CHANNEL = "stream"
        const val ACTION_SWITCH_CAMERA = "dev.awc.webcam.SWITCH_CAMERA"
        @Volatile var running = false
        @Volatile var status = "Stopped"
        @Volatile var current: CameraStreamer? = null
    }
}

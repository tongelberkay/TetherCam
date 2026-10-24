package dev.awc.webcam

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import java.net.Inet4Address
import java.net.NetworkInterface

class MainActivity : AppCompatActivity() {
    private lateinit var statusView: TextView
    private lateinit var addressView: TextView
    private lateinit var toggle: Button
    private val ui = Handler(Looper.getMainLooper())
    private val refresh = object : Runnable {
        override fun run() { updateUi(); ui.postDelayed(this, 500) }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        statusView = findViewById(R.id.status)
        addressView = findViewById(R.id.addresses)
        toggle = findViewById(R.id.toggle)
        toggle.setOnClickListener { if (StreamService.running) stopService() else ensurePermissionsAndStart() }
        findViewById<Button>(R.id.switchCamera).setOnClickListener {
            if (StreamService.running)
                startService(Intent(this, StreamService::class.java).setAction(StreamService.ACTION_SWITCH_CAMERA))
        }
    }

    override fun onResume() { super.onResume(); ui.post(refresh) }
    override fun onPause() { super.onPause(); ui.removeCallbacks(refresh) }

    private fun ensurePermissionsAndStart() {
        val needed = mutableListOf(Manifest.permission.CAMERA)
        if (Build.VERSION.SDK_INT >= 33) needed += Manifest.permission.POST_NOTIFICATIONS
        val missing = needed.filter { ContextCompat.checkSelfPermission(this, it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty()) startStreamService()
        else ActivityCompat.requestPermissions(this, missing.toTypedArray(), 1)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED)
            startStreamService()
        else statusView.text = "Camera permission is required"
    }

    private fun startStreamService() {
        ContextCompat.startForegroundService(this, Intent(this, StreamService::class.java))
        ui.postDelayed({ updateUi() }, 200)
    }

    private fun stopService() {
        stopService(Intent(this, StreamService::class.java))
        ui.postDelayed({ updateUi() }, 200)
    }

    private fun updateUi() {
        val s = StreamService.current
        statusView.text = if (StreamService.running && s != null)
            "${StreamService.status}\ncamera frames: ${s.cameraFrames}  encoded: ${s.encodedFrames}"
        else StreamService.status
        toggle.setText(if (StreamService.running) R.string.stop else R.string.start)
        val ips = try {
            NetworkInterface.getNetworkInterfaces().toList()
                .filter { it.isUp && !it.isLoopback }
                .flatMap { it.inetAddresses.toList() }
                .filterIsInstance<Inet4Address>()
                .map { it.hostAddress }
        } catch (_: Exception) { emptyList() }
        addressView.text = buildString {
            appendLine("USB:   host.exe --usb")
            for (ip in ips) appendLine("Wi-Fi: host.exe --wifi $ip")
        }
    }
}

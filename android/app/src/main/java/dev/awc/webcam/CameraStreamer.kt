package dev.awc.webcam

import android.annotation.SuppressLint
import android.content.Context
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.params.Face
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface
import kotlin.math.abs

/** Camera2 -> MediaCodec (H.264, surface input) pipeline. */
class CameraStreamer(context: Context, private val sink: Sink) {
    private var rotation = 0
    interface Sink {
        fun onStarted(width: Int, height: Int, fps: Int, caps: List<Protocol.ControlCap>)
        fun onConfig(data: ByteArray)
        fun onFrame(data: ByteArray, ptsUs: Long, keyframe: Boolean)
        fun onError(message: String)
    }

    private val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
    private val thread = HandlerThread("camera").apply { start() }
    private val handler = Handler(thread.looper)

    // Physical orientation (works while the app is in the background), snapped to 90° steps.
    @Volatile private var deviceOrientation = 0
    private val orientationListener = object : android.view.OrientationEventListener(context) {
        override fun onOrientationChanged(deg: Int) {
            if (deg == ORIENTATION_UNKNOWN) return
            // Hysteresis: only switch once clearly past the 45° boundary.
            val diff = Math.abs(((deg - deviceOrientation + 540) % 360) - 180)
            if (diff < 60) return
            val snapped = ((deg + 45) / 90 * 90) % 360
            if (snapped == deviceOrientation) return
            deviceOrientation = snapped
            handler.post {
                if (!running) return@post
                val id = pickCamera() ?: return@post
                if ((computeRotation(manager.getCameraCharacteristics(id)) + roll) % 360 != rotation) {
                    stopInternal(); startInternal(lastReq[0], lastReq[1], lastReq[2])
                }
            }
        }
    }

    init { if (orientationListener.canDetectOrientation()) orientationListener.enable() }

    /**
     * Rotation the GL step must add. The SurfaceTexture transform already turns the sensor
     * image to the device's natural orientation (and mirrors the front camera), so only
     * the way the phone is held remains.
     */
    private fun textureRotation(chars: CameraCharacteristics): Int {
        val front = chars.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_FRONT
        return if (front) (360 - deviceOrientation) % 360 else deviceOrientation
    }

    /** Clockwise rotation that makes the sensor image upright for the current device orientation. */
    private fun computeRotation(chars: CameraCharacteristics): Int {
        val sensor = chars.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0
        val device = deviceOrientation
        val front = chars.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_FRONT
        return if (front) (sensor - device + 360) % 360 else (sensor + device) % 360
    }

    private var device: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var encoder: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var bridge: GlBridge? = null
    private var drainThread: Thread? = null
    private var request: CaptureRequest.Builder? = null
    var controls: CameraControls? = null
        private set

    @Volatile private var running = false
    @Volatile var cameraFrames = 0; private set
    @Volatile var encodedFrames = 0; private set
    private val captureCounter = object : CameraCaptureSession.CaptureCallback() {
        override fun onCaptureCompleted(s: CameraCaptureSession, r: CaptureRequest, result: android.hardware.camera2.TotalCaptureResult) {
            cameraFrames++
            if (centerStage) frame(result.get(CaptureResult.STATISTICS_FACES))
        }
        override fun onCaptureFailed(s: CameraCaptureSession, r: CaptureRequest, f: android.hardware.camera2.CaptureFailure) { Log.w(TAG, "capture failed reason=${f.reason}") }
    }
    private var generation = 0
    private var facingBack = true
    /** Camera currently streaming, for the UI. */
    @Volatile var activeId: String? = null
        private set
    var width = 1920; private set
    var height = 1080; private set
    var fps = 30; private set

    fun start(reqWidth: Int, reqHeight: Int, reqFps: Int) = handler.post {
        // Requests that resolve to the current configuration must not restart the camera.
        if (running && reqWidth == lastReq[0] && reqHeight == lastReq[1] && reqFps == lastReq[2]) return@post
        lastReq = intArrayOf(reqWidth, reqHeight, reqFps)
        startInternal(reqWidth, reqHeight, reqFps)
    }
    private var lastReq = intArrayOf(0, 0, 0)
    fun stop() = handler.post { stopInternal() }
    fun switchCamera() = handler.post {
        facingBack = !facingBack
        if (running) { stopInternal(); startInternal(width, height, fps) }
    }

    fun requestKeyframe() {
        if (Build.VERSION.SDK_INT >= 19) encoder?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
    }

    // Last values from the PC, re-applied whenever the camera restarts.
    private val saved = HashMap<Int, Pair<Int, Boolean>>()
    private val roll get() = (saved[Protocol.CTL_ROLL]?.first ?: 0) * 90

    @Volatile private var torch = false
    @Volatile private var centerStage = false
    private var framer: CenterStage? = null

    fun setTorch(on: Boolean) = handler.post {
        torch = on
        val b = request ?: return@post
        applyExtras(b)
        try { session?.setRepeatingRequest(b.build(), captureCounter, handler) } catch (e: Exception) { Log.w(TAG, "setTorch", e) }
    }

    fun setCenterStage(on: Boolean) = handler.post {
        centerStage = on
        framer?.reset()
        controls?.autoCrop = null
        val c = controls ?: return@post
        val b = request ?: return@post
        c.apply(b)
        applyExtras(b)
        try { session?.setRepeatingRequest(b.build(), captureCounter, handler) } catch (e: Exception) { Log.w(TAG, "setCenterStage", e) }
    }

    /** Center Stage: follow the faces of one frame with the crop. Runs on the camera thread. */
    private fun frame(faces: Array<Face>?) {
        val crop = framer?.update(faces) ?: return
        val c = controls ?: return
        val b = request ?: return
        c.autoCrop = crop
        b.set(CaptureRequest.SCALER_CROP_REGION, crop)
        try { session?.setRepeatingRequest(b.build(), captureCounter, handler) } catch (e: Exception) { Log.w(TAG, "centerStage", e) }
    }

    /** Request settings owned by the streamer rather than CameraControls. */
    private fun applyExtras(b: CaptureRequest.Builder) {
        if (controls?.hasFlash == true)
            b.set(CaptureRequest.FLASH_MODE, if (torch) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
        val faceMode = framer?.faceMode
        if (centerStage && faceMode == null) Log.w(TAG, "center stage: this camera has no face detection")
        b.set(CaptureRequest.STATISTICS_FACE_DETECT_MODE,
            if (centerStage && faceMode != null) faceMode else CaptureRequest.STATISTICS_FACE_DETECT_MODE_OFF)
    }

    fun setControl(id: Int, value: Int, auto: Boolean) = handler.post {
        val prev = saved.put(id, value to auto)
        if (id == Protocol.CTL_ROLL) {
            if (prev?.first != value && running) { stopInternal(); startInternal(lastReq[0], lastReq[1], lastReq[2]) }
            return@post
        }
        val c = controls ?: return@post
        val b = request ?: return@post
        if (c.set(id, value, auto)) {
            c.apply(b)
            applyExtras(b)
            try { session?.setRepeatingRequest(b.build(), captureCounter, handler) } catch (e: Exception) { Log.w(TAG, "setControl", e) }
        }
    }

    fun release() {
        orientationListener.disable()
        stop(); thread.quitSafely()
    }

    private fun pickCamera(): String? {
        val wanted = if (facingBack) CameraCharacteristics.LENS_FACING_BACK else CameraCharacteristics.LENS_FACING_FRONT
        return manager.cameraIdList.firstOrNull { manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) == wanted }
            ?: manager.cameraIdList.firstOrNull()
    }

    private fun pickSize(chars: CameraCharacteristics, w: Int, h: Int): Size {
        val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)!!
        val caps = avcCapabilities()
        val sizes = map.getOutputSizes(MediaCodec::class.java).filter {
            it.width <= 1920 && it.height <= 1080 && (caps == null || caps.isSizeSupported(it.width, it.height))
        }
        if (sizes.isEmpty()) return Size(640, 480)
        sizes.firstOrNull { it.width == w && it.height == h }?.let { return it }
        val aspect = w.toFloat() / h
        val sameAspect = sizes.filter { abs(it.width.toFloat() / it.height - aspect) < 0.02f }
        val pool = sameAspect.ifEmpty { sizes }
        return pool.filter { it.width <= w }.maxByOrNull { it.width * it.height } ?: pool.minBy { it.width * it.height }
    }

    private fun pickFpsRange(chars: CameraCharacteristics, fps: Int): Range<Int>? {
        val ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) ?: return null
        return ranges.firstOrNull { it.lower == fps && it.upper == fps }
            ?: ranges.filter { it.upper == fps }.maxByOrNull { it.lower }
            ?: ranges.maxByOrNull { it.upper }
    }

    private fun avcCapabilities(): MediaCodecInfo.VideoCapabilities? = try {
        MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
            .firstOrNull { it.isEncoder && it.supportedTypes.any { t -> t.equals(MediaFormat.MIMETYPE_VIDEO_AVC, true) } }
            ?.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)?.videoCapabilities
    } catch (e: Exception) { null }

    @SuppressLint("MissingPermission")
    private fun startInternal(reqWidth: Int, reqHeight: Int, reqFps: Int) {
        if (running) stopInternal()
        try {
            val id = pickCamera() ?: return sink.onError("No camera")
            val chars = manager.getCameraCharacteristics(id)
            activeId = id
            // Sensor sizes are landscape; a portrait request just means "this many pixels".
            val size = pickSize(chars, maxOf(reqWidth, reqHeight), minOf(reqWidth, reqHeight))
            val fpsRange = pickFpsRange(chars, reqFps)
            width = size.width; height = size.height; fps = fpsRange?.upper?.coerceAtMost(reqFps) ?: reqFps
            rotation = (computeRotation(chars) + roll) % 360
            val camWidth = width; val camHeight = height
            if (rotation % 180 != 0) { width = camHeight; height = camWidth }

            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, (width * height * fps * 0.15).toInt())
                setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 1_000_000L / fps)
                if (Build.VERSION.SDK_INT >= 23) setInteger(MediaFormat.KEY_PRIORITY, 0)
                if (Build.VERSION.SDK_INT >= 30) setInteger(MediaFormat.KEY_LATENCY, 1)
            }
            val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val surface = codec.createInputSurface()
            codec.start()
            encoder = codec; inputSurface = surface
            running = true
            drainThread = Thread({ drain(codec) }, "encoder-drain").apply { start() }

            val gen = ++generation
            // The camera never targets the encoder surface directly (breaks on LEGACY devices).
            val gl = GlBridge(surface, width, height, camWidth, camHeight, (textureRotation(chars) + roll) % 360)
            bridge = gl
            val camSurface = gl.cameraSurface
            val ctl = CameraControls(chars)
            ctl.outputRotation = rotation
            for ((cid, v) in saved) ctl.set(cid, v.first, v.second)
            controls = ctl
            framer = CenterStage(chars, camWidth.toFloat() / camHeight, rotation)
            manager.openCamera(id, object : CameraDevice.StateCallback() {
                override fun onOpened(cam: CameraDevice) {
                    if (gen != generation || !running) { cam.close(); return }
                    device = cam
                    @Suppress("DEPRECATION")
                    try {
                        cam.createCaptureSession(listOf(camSurface), object : CameraCaptureSession.StateCallback() {
                            override fun onConfigured(s: CameraCaptureSession) {
                                if (gen != generation || !running) { s.close(); return }
                                session = s
                                val b = cam.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                                    addTarget(camSurface)
                                    fpsRange?.let { set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, it) }
                                }
                                ctl.apply(b)
                                applyExtras(b)
                                request = b
                                s.setRepeatingRequest(b.build(), captureCounter, handler)
                                sink.onStarted(width, height, fps, ctl.caps)
                            }
                            override fun onConfigureFailed(s: CameraCaptureSession) = sink.onError("Session configure failed")
                        }, handler)
                    } catch (e: Exception) {
                        Log.e(TAG, "createCaptureSession", e)
                        cam.close(); device = null
                        sink.onError(e.message ?: e.toString())
                    }
                }
                override fun onDisconnected(cam: CameraDevice) { cam.close(); if (device === cam) device = null }
                override fun onError(cam: CameraDevice, error: Int) {
                    cam.close()
                    if (device === cam) { device = null; sink.onError("Camera error $error") }
                }
            }, handler)
        } catch (e: Exception) {
            Log.e(TAG, "start", e)
            stopInternal()
            sink.onError(e.message ?: e.toString())
        }
    }

    private fun stopInternal() {
        running = false
        generation++
        try { session?.close() } catch (_: Exception) {}
        try { device?.close() } catch (_: Exception) {}
        session = null; device = null; request = null
        controls?.autoCrop = null
        activeId = null
        drainThread?.join(500); drainThread = null
        bridge?.release(); bridge = null
        try { encoder?.stop() } catch (_: Exception) {}
        encoder?.release(); encoder = null
        inputSurface?.release(); inputSurface = null
    }

    private fun drain(codec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        while (running) {
            val index = try { codec.dequeueOutputBuffer(info, 10_000) } catch (e: IllegalStateException) { break }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) Log.i(TAG, "encoder format ${codec.outputFormat}")
            if (index < 0) continue
            val buf = codec.getOutputBuffer(index)
            if (buf != null && info.size > 0) {
                encodedFrames++
                val data = ByteArray(info.size)
                buf.position(info.offset); buf.get(data)
                if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) sink.onConfig(data)
                else sink.onFrame(data, info.presentationTimeUs, info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0)
            }
            codec.releaseOutputBuffer(index, false)
        }
    }

    companion object { private const val TAG = "CameraStreamer" }
}

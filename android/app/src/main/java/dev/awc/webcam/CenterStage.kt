package dev.awc.webcam

import android.graphics.Rect
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.params.Face
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

/**
 * Center Stage-style auto framing. Uses the camera's own face detection (done by the ISP, no
 * extra processing) and moves the digital crop to keep everyone in frame. Works in sensor
 * (active array) coordinates, the space of both face rectangles and SCALER_CROP_REGION.
 *
 * @param aspect width / height of the camera stream (sensor orientation)
 * @param outputRotation clockwise rotation from sensor to output, to know where "up" is
 */
class CenterStage(chars: CameraCharacteristics, private val aspect: Float, private val outputRotation: Int) {
    private val active = chars.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE) ?: Rect(0, 0, 1, 1)
    private val maxZoom = min(chars.get(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM) ?: 1f, MAX_ZOOM)

    /** Face detection mode to request, or null if the camera can't detect faces. */
    val faceMode: Int? = chars.get(CameraCharacteristics.STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES)?.toSet().orEmpty().let {
        when {
            CameraMetadata.STATISTICS_FACE_DETECT_MODE_SIMPLE in it -> CameraMetadata.STATISTICS_FACE_DETECT_MODE_SIMPLE
            CameraMetadata.STATISTICS_FACE_DETECT_MODE_FULL in it -> CameraMetadata.STATISTICS_FACE_DETECT_MODE_FULL
            else -> null
        }
    }

    // Widest crop with the stream's aspect ratio.
    private val fullW = min(active.width().toFloat(), active.height() * aspect)

    // Current crop (center + width) and the one we're easing towards.
    private var cx = 0f; private var cy = 0f; private var w = 0f
    private var tx = 0f; private var ty = 0f; private var tw = 0f
    private var lost = 0
    private var sent: Rect? = null

    init { reset() }

    fun reset() {
        cx = active.exactCenterX(); cy = active.exactCenterY(); w = fullW
        tx = cx; ty = cy; tw = w
        lost = 0; sent = null
    }

    /** Feeds one frame's faces; returns a new crop region when it moved enough to resend. */
    fun update(faces: Array<Face>?): Rect? {
        val good = faces?.filter { it.score >= MIN_SCORE }.orEmpty()
        if (good.isNotEmpty()) {
            lost = 0
            var l = Float.MAX_VALUE; var t = Float.MAX_VALUE; var r = -Float.MAX_VALUE; var b = -Float.MAX_VALUE
            var size = 0f
            for (f in good) {
                val fb = f.bounds
                l = min(l, fb.left.toFloat()); t = min(t, fb.top.toFloat())
                r = max(r, fb.right.toFloat()); b = max(b, fb.bottom.toFloat())
                size = max(size, max(fb.width(), fb.height()).toFloat())
            }
            // Head and shoulders: about one and a half face sizes of room on every side.
            val m = size * MARGIN
            val nw = max(r - l + 2 * m, (b - t + 2 * m) * aspect).coerceIn(fullW / maxZoom, fullW)
            // Headroom: move the crop towards the viewer's "down" so faces sit in the upper part.
            val (dx, dy) = viewerDown()
            val shift = HEADROOM * (if (dx != 0) nw else nw / aspect)
            val nx = (l + r) / 2 + dx * shift
            val ny = (t + b) / 2 + dy * shift
            // Dead zone: don't chase every small head movement.
            if (abs(nx - tx) > DEAD_ZONE * tw || abs(ny - ty) > DEAD_ZONE * tw / aspect || abs(nw - tw) > DEAD_ZONE * tw) {
                tx = nx; ty = ny; tw = nw
            }
        } else if (++lost > LOST_FRAMES) {
            // Nobody in view for a while: slowly zoom back out to the whole picture.
            tx = active.exactCenterX(); ty = active.exactCenterY(); tw = fullW
        }

        w += (tw - w) * EASE
        cx += (tx - cx) * EASE
        cy += (ty - cy) * EASE
        val h = w / aspect
        cx = cx.coerceIn(active.left + w / 2, active.right - w / 2)
        cy = cy.coerceIn(active.top + h / 2, active.bottom - h / 2)

        val rect = Rect((cx - w / 2).toInt(), (cy - h / 2).toInt(), (cx + w / 2).toInt(), (cy + h / 2).toInt())
        val prev = sent
        val step = (fullW * MIN_STEP).toInt()
        if (prev != null && abs(rect.left - prev.left) <= step && abs(rect.top - prev.top) <= step &&
            abs(rect.width() - prev.width()) <= step) return null
        sent = rect
        return rect
    }

    /** The viewer's "down" in sensor axes (same mapping CameraControls uses for tilt). */
    private fun viewerDown(): Pair<Int, Int> {
        var sx = 0; var sy = 1
        repeat((outputRotation / 90) % 4) { val t = sx; sx = sy; sy = -t }
        return sx to sy
    }

    private companion object {
        const val MIN_SCORE = 20
        const val MARGIN = 1.5f
        const val HEADROOM = 0.1f
        const val DEAD_ZONE = 0.06f
        const val EASE = 0.06f       // per frame; settles in about 1.5 s at 30 fps
        const val LOST_FRAMES = 45   // 1.5 s at 30 fps
        const val MIN_STEP = 0.002f  // of the full width; smaller moves aren't sent
        const val MAX_ZOOM = 3f      // more digital zoom looks too soft
    }
}

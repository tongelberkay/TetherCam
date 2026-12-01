package dev.awc.webcam

import android.graphics.Rect
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraMetadata
import android.hardware.camera2.CaptureRequest
import dev.awc.webcam.Protocol.CAP_AUTO
import dev.awc.webcam.Protocol.CAP_MANUAL
import dev.awc.webcam.Protocol.CAP_SUPPORTED
import dev.awc.webcam.Protocol.ControlCap
import kotlin.math.abs

/**
 * Translates UVC-style controls (as exposed by the Windows virtual camera) to Camera2
 * capture request keys. Only uses keys available since API 21 so it runs on Android 7.
 */
class CameraControls(private val chars: CameraCharacteristics) {
    /** Clockwise rotation from sensor to output, so pan/tilt follow what the viewer sees. */
    @Volatile var outputRotation = 0
    /** Crop chosen by Center Stage; overrides zoom/pan/tilt while set. */
    @Volatile var autoCrop: Rect? = null
    private val front = chars.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_FRONT
    val hasFlash = chars.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
    private class Value(var value: Int, var auto: Boolean)

    private val values = HashMap<Int, Value>()
    private val activeArray: Rect = chars.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE) ?: Rect(0, 0, 1, 1)
    private val maxZoom = chars.get(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM) ?: 1f
    private val aeRange = chars.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE)
    private val awbModes = chars.get(CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES)?.toSet() ?: emptySet()
    private val afModes = chars.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES)?.toSet() ?: emptySet()
    private val edgeModes = chars.get(CameraCharacteristics.EDGE_AVAILABLE_EDGE_MODES)?.toSet() ?: emptySet()
    private val antibanding = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_ANTIBANDING_MODES)?.toSet() ?: emptySet()
    private val minFocusDist = chars.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE) ?: 0f
    private val manualFocus = minFocusDist > 0f && afModes.contains(CameraMetadata.CONTROL_AF_MODE_OFF)

    // Kelvin presets mapped to Camera2 AWB modes.
    private val wbPresets = listOf(
        2800 to CameraMetadata.CONTROL_AWB_MODE_INCANDESCENT,
        3500 to CameraMetadata.CONTROL_AWB_MODE_WARM_FLUORESCENT,
        4200 to CameraMetadata.CONTROL_AWB_MODE_FLUORESCENT,
        5200 to CameraMetadata.CONTROL_AWB_MODE_DAYLIGHT,
        6000 to CameraMetadata.CONTROL_AWB_MODE_CLOUDY_DAYLIGHT,
        7000 to CameraMetadata.CONTROL_AWB_MODE_SHADE,
    ).filter { awbModes.contains(it.second) }

    val caps: List<ControlCap> = buildList {
        val both = CAP_SUPPORTED or CAP_AUTO or CAP_MANUAL
        if (edgeModes.size > 1) add(ControlCap(Protocol.CTL_SHARPNESS, 0, 2, 1, 1, CAP_SUPPORTED or CAP_MANUAL))
        if (wbPresets.isNotEmpty()) add(ControlCap(Protocol.CTL_WHITE_BALANCE, 2800, 7000, 100, 5200, both))
        if (antibanding.size > 1) add(ControlCap(Protocol.CTL_POWERLINE, 0, 3, 1, 3, CAP_SUPPORTED or CAP_MANUAL))
        if (maxZoom > 1.01f) {
            add(ControlCap(Protocol.CTL_ZOOM, 100, (maxZoom * 100).toInt(), 10, 100, CAP_SUPPORTED or CAP_MANUAL))
            add(ControlCap(Protocol.CTL_PAN, -100, 100, 1, 0, CAP_SUPPORTED or CAP_MANUAL))
            add(ControlCap(Protocol.CTL_TILT, -100, 100, 1, 0, CAP_SUPPORTED or CAP_MANUAL))
        }
        add(ControlCap(Protocol.CTL_ROLL, 0, 3, 1, 0, CAP_SUPPORTED or CAP_MANUAL))
        if (aeRange != null && aeRange.upper > aeRange.lower)
            add(ControlCap(Protocol.CTL_EXPOSURE, aeRange.lower, aeRange.upper, 1, 0, both))
        if (manualFocus) add(ControlCap(Protocol.CTL_FOCUS, 0, 100, 1, 0, both))
    }

    init {
        for (c in caps) values[c.id] = Value(c.def, c.caps and CAP_AUTO != 0)
    }

    /** Returns true if the control is known and the repeating request should be rebuilt. */
    @Synchronized
    fun set(id: Int, value: Int, auto: Boolean): Boolean {
        val cap = caps.firstOrNull { it.id == id } ?: return false
        val v = values.getOrPut(id) { Value(cap.def, false) }
        v.value = value.coerceIn(cap.min, cap.max)
        v.auto = auto && (cap.caps and CAP_AUTO != 0)
        return true
    }

    val roll: Int @Synchronized get() = values[Protocol.CTL_ROLL]?.value ?: 0

    @Synchronized
    fun apply(b: CaptureRequest.Builder) {
        b.set(CaptureRequest.CONTROL_MODE, CameraMetadata.CONTROL_MODE_AUTO)
        b.set(CaptureRequest.CONTROL_AE_MODE, CameraMetadata.CONTROL_AE_MODE_ON)

        values[Protocol.CTL_SHARPNESS]?.let {
            val mode = when (it.value) {
                0 -> CameraMetadata.EDGE_MODE_OFF
                1 -> CameraMetadata.EDGE_MODE_FAST
                else -> CameraMetadata.EDGE_MODE_HIGH_QUALITY
            }
            if (edgeModes.contains(mode)) b.set(CaptureRequest.EDGE_MODE, mode)
        }

        values[Protocol.CTL_WHITE_BALANCE]?.let { wb ->
            val mode = if (wb.auto) CameraMetadata.CONTROL_AWB_MODE_AUTO
            else wbPresets.minByOrNull { abs(it.first - wb.value) }?.second ?: CameraMetadata.CONTROL_AWB_MODE_AUTO
            b.set(CaptureRequest.CONTROL_AWB_MODE, mode)
        }

        values[Protocol.CTL_POWERLINE]?.let {
            val mode = when (it.value) {
                0 -> CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_OFF
                1 -> CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_50HZ
                2 -> CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_60HZ
                else -> CameraMetadata.CONTROL_AE_ANTIBANDING_MODE_AUTO
            }
            if (antibanding.contains(mode)) b.set(CaptureRequest.CONTROL_AE_ANTIBANDING_MODE, mode)
        }

        values[Protocol.CTL_EXPOSURE]?.let {
            b.set(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, if (it.auto) 0 else it.value)
        }

        val focus = values[Protocol.CTL_FOCUS]
        if (focus != null && !focus.auto) {
            b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_OFF)
            b.set(CaptureRequest.LENS_FOCUS_DISTANCE, minFocusDist * focus.value / 100f)
        } else if (afModes.contains(CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO)) {
            b.set(CaptureRequest.CONTROL_AF_MODE, CameraMetadata.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
        }

        autoCrop?.let { b.set(CaptureRequest.SCALER_CROP_REGION, it); return }
        values[Protocol.CTL_ZOOM]?.let { zoom ->
            val z = (zoom.value / 100f).coerceIn(1f, maxZoom)
            val w = (activeArray.width() / z).toInt()
            val h = (activeArray.height() / z).toInt()
            val pan = values[Protocol.CTL_PAN]?.value ?: 0
            val tilt = values[Protocol.CTL_TILT]?.value ?: 0
            // Viewer-space (right, down) -> sensor space: undo the output rotation (and front mirror).
            var sx = if (front) -pan else pan
            var sy = -tilt
            repeat((outputRotation / 90) % 4) { val t = sx; sx = sy; sy = -t }
            val cx = activeArray.centerX() + (activeArray.width() - w) / 2 * sx / 100
            val cy = activeArray.centerY() + (activeArray.height() - h) / 2 * sy / 100
            b.set(CaptureRequest.SCALER_CROP_REGION, Rect(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2))
        }
    }
}

package dev.awc.webcam

import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import kotlin.math.atan
import kotlin.math.roundToInt

/** Human-readable camera description, e.g. "Back · 78° · 13 MP · flash  (id 0)". */
object Cameras {
    fun label(context: Context, id: String): String {
        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val c = try { manager.getCameraCharacteristics(id) } catch (_: Exception) { return "id $id" }
        val facing = when (c.get(CameraCharacteristics.LENS_FACING)) {
            CameraCharacteristics.LENS_FACING_FRONT -> "Front"
            CameraCharacteristics.LENS_FACING_BACK -> "Back"
            else -> "External"
        }
        val parts = mutableListOf(facing)
        // Horizontal field of view tells wide, ultra-wide and tele lenses apart.
        val focal = c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)?.minOrNull()
        val sensor = c.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE)
        if (focal != null && focal > 0f && sensor != null) {
            val fov = Math.toDegrees(2 * atan(sensor.width / (2.0 * focal))).roundToInt()
            parts += "$fov°"
        }
        c.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE)?.let {
            parts += "${(it.width.toLong() * it.height / 1_000_000.0).roundToInt()} MP"
        }
        if (c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true) parts += "flash"
        return parts.joinToString(" · ") + "  (id $id)"
    }

}

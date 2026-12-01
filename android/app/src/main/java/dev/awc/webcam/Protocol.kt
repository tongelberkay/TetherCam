package dev.awc.webcam

import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Mirror of windows/common/protocol.h. All integers little-endian. */
object Protocol {
    const val MAGIC = 0x31435741 // "AWC1"
    const val VERSION = 1
    const val DEFAULT_PORT = 5555
    const val HEADER_SIZE = 12

    const val MSG_HELLO = 1
    const val MSG_CONFIG = 2
    const val MSG_FRAME = 3
    const val MSG_CAPS = 4
    const val MSG_CTRL = 5

    const val FLAG_KEYFRAME = 1

    const val CMD_SET_CONTROL = 1
    const val CMD_KEYFRAME = 2
    const val CMD_CONFIGURE = 3
    const val CMD_STREAM_ON = 4
    const val CMD_STREAM_OFF = 5
    const val CMD_SWITCH_CAMERA = 6
    const val CMD_TORCH = 7  // uint32 on
    const val CMD_CENTER_STAGE = 8  // uint32 on

    const val CAP_SUPPORTED = 1
    const val CAP_AUTO = 2
    const val CAP_MANUAL = 4
    const val CTL_FLAG_AUTO = 1

    private fun ctl(set: Int, prop: Int) = (set shl 16) or prop
    val CTL_BRIGHTNESS = ctl(0, 0)
    val CTL_CONTRAST = ctl(0, 1)
    val CTL_SATURATION = ctl(0, 3)
    val CTL_SHARPNESS = ctl(0, 4)
    val CTL_WHITE_BALANCE = ctl(0, 7)
    val CTL_POWERLINE = ctl(0, 13)
    val CTL_PAN = ctl(1, 0)
    val CTL_TILT = ctl(1, 1)
    val CTL_ROLL = ctl(1, 2)  // extra rotation in 90° steps (0..3)
    val CTL_ZOOM = ctl(1, 3)
    val CTL_EXPOSURE = ctl(1, 4)
    val CTL_FOCUS = ctl(1, 6)

    data class ControlCap(val id: Int, val min: Int, val max: Int, val step: Int, val def: Int, val caps: Int)

    fun header(type: Int, flags: Int, length: Int): ByteBuffer =
        ByteBuffer.allocate(HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(MAGIC); putShort(type.toShort()); putShort(flags.toShort()); putInt(length); flip()
        }

    fun hello(width: Int, height: Int, fps: Int, model: String): ByteBuffer =
        ByteBuffer.allocate(16 + 64).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(VERSION); putInt(width); putInt(height); putInt(fps)
            val name = model.toByteArray(Charsets.UTF_8).copyOf(63)
            put(name); put(0)
            flip()
        }

    fun caps(list: List<ControlCap>): ByteBuffer =
        ByteBuffer.allocate(4 + list.size * 24).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(list.size)
            for (c in list) { putInt(c.id); putInt(c.min); putInt(c.max); putInt(c.step); putInt(c.def); putInt(c.caps) }
            flip()
        }
}

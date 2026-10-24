package dev.awc.webcam

import android.util.Log
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * TCP server accepting one PC client at a time. Works for USB (`adb forward`) and Wi-Fi.
 * Outgoing messages go through a bounded queue; when the link can't keep up, non-key
 * frames are dropped and a keyframe is requested so the decoder recovers quickly.
 */
class StreamServer(private val port: Int, private val listener: Listener) {
    interface Listener {
        fun onClientConnected(address: String)
        fun onClientDisconnected()
        fun onCommand(cmd: Int, args: ByteBuffer)
        fun onFramesDropped()
    }

    private class Packet(val type: Int, val flags: Int, val parts: Array<ByteBuffer>)

    private val queue = LinkedBlockingQueue<Packet>(60)
    @Volatile private var server: ServerSocket? = null
    @Volatile private var client: Socket? = null
    @Volatile private var running = false
    private var acceptThread: Thread? = null

    fun start() {
        running = true
        acceptThread = Thread({ acceptLoop() }, "stream-accept").apply { start() }
    }

    fun stop() {
        running = false
        try { server?.close() } catch (_: Exception) {}
        try { client?.close() } catch (_: Exception) {}
        acceptThread?.interrupt()
    }

    val connected get() = client != null

    fun send(type: Int, flags: Int, vararg parts: ByteBuffer) {
        if (client == null) return
        val p = Packet(type, flags, arrayOf(*parts))
        if (!queue.offer(p)) {
            if (type == Protocol.MSG_FRAME && flags and Protocol.FLAG_KEYFRAME == 0) {
                listener.onFramesDropped()
                return
            }
            queue.clear()
            listener.onFramesDropped()
            queue.offer(p)
        }
    }

    private fun acceptLoop() {
        try {
            ServerSocket(port).use { ss ->
                server = ss
                while (running) {
                    val s = try { ss.accept() } catch (e: SocketException) { break }
                    s.tcpNoDelay = true
                    s.sendBufferSize = 1 shl 20
                    serve(s)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "server", e)
        }
    }

    private fun serve(s: Socket) {
        queue.clear()
        client = s
        listener.onClientConnected(s.inetAddress.hostAddress ?: "?")
        val writer = Thread({ writeLoop(s) }, "stream-writer").apply { start() }
        try {
            val input = DataInputStream(s.getInputStream().buffered())
            val header = ByteArray(Protocol.HEADER_SIZE)
            while (running) {
                input.readFully(header)
                val hb = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN)
                if (hb.int != Protocol.MAGIC) break
                val type = hb.short.toInt()
                hb.short
                val len = hb.int
                if (len < 0 || len > 1 shl 16) break
                val payload = ByteArray(len)
                input.readFully(payload)
                if (type == Protocol.MSG_CTRL && len >= 4) {
                    val pb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
                    listener.onCommand(pb.int, pb)
                }
            }
        } catch (_: Exception) {
        } finally {
            client = null
            try { s.close() } catch (_: Exception) {}
            writer.interrupt()
            writer.join(500)
            listener.onClientDisconnected()
        }
    }

    private fun writeLoop(s: Socket) {
        try {
            val out = BufferedOutputStream(s.getOutputStream(), 1 shl 16)
            while (true) {
                val p = queue.poll(1, TimeUnit.SECONDS) ?: continue
                val len = p.parts.sumOf { it.remaining() }
                writeBuf(out, Protocol.header(p.type, p.flags, len))
                for (part in p.parts) writeBuf(out, part)
                if (queue.isEmpty()) out.flush()
            }
        } catch (_: InterruptedException) {
        } catch (_: Exception) {
            try { s.close() } catch (_: Exception) {}
        }
    }

    private fun writeBuf(out: BufferedOutputStream, b: ByteBuffer) {
        if (b.hasArray()) out.write(b.array(), b.arrayOffset() + b.position(), b.remaining())
        else { val a = ByteArray(b.remaining()); b.duplicate().get(a); out.write(a) }
    }

    companion object { private const val TAG = "StreamServer" }
}

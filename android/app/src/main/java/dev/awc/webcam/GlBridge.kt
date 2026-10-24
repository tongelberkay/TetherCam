package dev.awc.webcam

import android.graphics.SurfaceTexture
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLExt
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES20
import android.os.Handler
import android.os.HandlerThread
import android.view.Surface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch

/**
 * Camera -> SurfaceTexture -> GL draw -> encoder input surface.
 *
 * Handing the MediaCodec input surface straight to Camera2 fails on many LEGACY devices
 * (captures time out), so the camera renders into our own texture and we copy each
 * frame into the encoder with OpenGL ES. [cameraSurface] is what the camera targets.
 */
class GlBridge(
    encoderSurface: Surface,
    width: Int,
    height: Int,
    private val camWidth: Int,
    private val camHeight: Int,
    rotation: Int,
) {
    // Rotates the output quad clockwise by [rotation] so the sensor image comes out upright.
    private val rot = Math.toRadians(rotation.toDouble()).let {
        val c = Math.cos(it).toFloat(); val s = Math.sin(it).toFloat()
        floatArrayOf(c, -s, s, c) // column-major mat2: x' = x*c + y*s, y' = -x*s + y*c
    }
    private val thread = HandlerThread("gl-bridge").apply { start() }
    private val handler = Handler(thread.looper)
    private lateinit var display: EGLDisplay
    private lateinit var context: EGLContext
    private lateinit var eglSurface: EGLSurface
    private lateinit var texture: SurfaceTexture
    private var program = 0
    private var texId = 0
    private val matrix = FloatArray(16)
    lateinit var cameraSurface: Surface
        private set
    @Volatile private var released = false

    init {
        val ready = CountDownLatch(1)
        var error: Throwable? = null
        handler.post {
            try { setup(encoderSurface, width, height) } catch (t: Throwable) { error = t }
            ready.countDown()
        }
        ready.await()
        error?.let { release(); throw it }
    }

    private fun setup(encoderSurface: Surface, width: Int, height: Int) {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
        val version = IntArray(2)
        check(EGL14.eglInitialize(display, version, 0, version, 1)) { "eglInitialize failed" }
        val attribs = intArrayOf(
            EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
            EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
            EGL_RECORDABLE_ANDROID, 1,
            EGL14.EGL_NONE
        )
        val configs = arrayOfNulls<EGLConfig>(1)
        val count = IntArray(1)
        check(EGL14.eglChooseConfig(display, attribs, 0, configs, 0, 1, count, 0) && count[0] > 0) { "no EGL config" }
        context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0)
        eglSurface = EGL14.eglCreateWindowSurface(display, configs[0], encoderSurface, intArrayOf(EGL14.EGL_NONE), 0)
        check(EGL14.eglMakeCurrent(display, eglSurface, eglSurface, context)) { "eglMakeCurrent failed" }

        program = buildProgram()
        val tex = IntArray(1)
        GLES20.glGenTextures(1, tex, 0)
        texId = tex[0]
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glViewport(0, 0, width, height)

        texture = SurfaceTexture(texId).apply {
            setDefaultBufferSize(camWidth, camHeight)
            setOnFrameAvailableListener { draw() }
        }
        cameraSurface = Surface(texture)
    }

    // Runs on the GL thread (the listener fires on the thread that created the SurfaceTexture's looper).
    private fun draw() {
        if (released) return
        texture.updateTexImage()
        texture.getTransformMatrix(matrix)
        GLES20.glUseProgram(program)
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0)
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId)
        GLES20.glUniformMatrix4fv(GLES20.glGetUniformLocation(program, "uTex"), 1, false, matrix, 0)
        GLES20.glUniformMatrix2fv(GLES20.glGetUniformLocation(program, "uRot"), 1, false, rot, 0)
        val pos = GLES20.glGetAttribLocation(program, "aPos")
        GLES20.glEnableVertexAttribArray(pos)
        GLES20.glVertexAttribPointer(pos, 2, GLES20.GL_FLOAT, false, 0, QUAD)
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4)
        EGLExt.eglPresentationTimeANDROID(display, eglSurface, texture.timestamp)
        EGL14.eglSwapBuffers(display, eglSurface)
    }

    fun release() {
        released = true
        val done = CountDownLatch(1)
        handler.post {
            try {
                if (::texture.isInitialized) texture.release()
                if (::cameraSurface.isInitialized) cameraSurface.release()
                if (::display.isInitialized) {
                    EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
                    if (::eglSurface.isInitialized) EGL14.eglDestroySurface(display, eglSurface)
                    if (::context.isInitialized) EGL14.eglDestroyContext(display, context)
                    EGL14.eglTerminate(display)
                }
            } finally { done.countDown() }
        }
        done.await()
        thread.quitSafely()
    }

    private fun buildProgram(): Int {
        fun shader(type: Int, src: String) = GLES20.glCreateShader(type).also {
            GLES20.glShaderSource(it, src); GLES20.glCompileShader(it)
        }
        return GLES20.glCreateProgram().also {
            GLES20.glAttachShader(it, shader(GLES20.GL_VERTEX_SHADER, VERTEX))
            GLES20.glAttachShader(it, shader(GLES20.GL_FRAGMENT_SHADER, FRAGMENT))
            GLES20.glLinkProgram(it)
        }
    }

    companion object {
        private const val EGL_RECORDABLE_ANDROID = 0x3142
        private val QUAD = ByteBuffer.allocateDirect(8 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer()
            .apply { put(floatArrayOf(-1f, -1f, 1f, -1f, -1f, 1f, 1f, 1f)); position(0) }
        private const val VERTEX = """
            attribute vec2 aPos;
            uniform mat4 uTex;
            uniform mat2 uRot;
            varying vec2 vUv;
            void main() {
                gl_Position = vec4(uRot * aPos, 0.0, 1.0);
                vUv = (uTex * vec4(aPos * 0.5 + 0.5, 0.0, 1.0)).xy;
            }"""
        private const val FRAGMENT = """
            #extension GL_OES_EGL_image_external : require
            precision mediump float;
            uniform samplerExternalOES sTex;
            varying vec2 vUv;
            void main() { gl_FragColor = texture2D(sTex, vUv); }"""
    }
}

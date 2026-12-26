package com.ahusan.airmirror

import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.graphics.SurfaceTexture
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.TextureView
import android.view.View
import android.widget.FrameLayout
import android.widget.TextView

/**
 * One mirrored device: its own decoder, audio and (once attached) a view with a name label.
 * Created on a network thread; the view is attached later on the UI thread.
 */
class Tile(val id: String, @Volatile var name: String, private val events: Events) : StageLayout.Aspect {

    interface Events {
        fun onTileFirstFrame(tile: Tile)
        fun onTileResized(tile: Tile)
    }

    @Volatile override var aspect = 16f / 9f
        private set

    val video = VideoDecoder(object : VideoDecoder.Callback {
        override fun onFirstFrame() = events.onTileFirstFrame(this@Tile)
        override fun onVideoSizeChanged(width: Int, height: Int) {
            if (width > 0 && height > 0) {
                aspect = width.toFloat() / height
                events.onTileResized(this@Tile)
            }
        }
    })
    val audio = AudioPlayer()
    @Volatile var hasPicture = false

    var view: FrameLayout? = null
        private set
    private var label: TextView? = null

    init {
        video.start()
        audio.start()
    }

    /** UI thread. */
    fun createView(parent: StageLayout, alone: Boolean): View {
        val ctx = parent.context
        val d = ctx.resources.displayMetrics.density
        val frame = FrameLayout(ctx)
        frame.setBackgroundColor(Color.BLACK)
        frame.tag = this
        view = frame
        if (alone) addDirectView(frame) else addSharedView(frame)
        val tv = TextView(ctx).apply {
            text = name
            setTextColor(Color.WHITE)
            textSize = 15f
            setPadding((14 * d).toInt(), (5 * d).toInt(), (14 * d).toInt(), (5 * d).toInt())
            background = GradientDrawable().apply {
                setColor(0xB3000000.toInt())
                cornerRadius = 14 * d
            }
        }
        frame.addView(tv, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL).apply { topMargin = (10 * d).toInt() })
        label = tv
        return frame
    }

    private var direct: SurfaceView? = null
    private var shared = false
    /** The surface the decoder draws on now (UI thread). */
    private var current: Surface? = null

    private fun match() = FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)

    private fun show(s: Surface) { current = s; video.setSurface(s) }

    private fun gone(s: Surface?) { if (s != null && current === s) { current = null; video.setSurface(null) } }

    /** One device: the decoder draws straight on the TV's video plane. Smoothest and fastest. */
    private fun addDirectView(frame: FrameLayout) {
        val v = SurfaceView(frame.context)
        v.holder.addCallback(object : SurfaceHolder.Callback {
            private var mine: Surface? = null
            override fun surfaceCreated(h: SurfaceHolder) { if (!shared) { mine = h.surface; show(h.surface) } }
            override fun surfaceChanged(h: SurfaceHolder, format: Int, width: Int, height: Int) {}
            override fun surfaceDestroyed(h: SurfaceHolder) = gone(mine)
        })
        direct = v
        frame.addView(v, 0, match())
    }

    /**
     * Several devices: drawn through the GPU. TVs often have only one video plane, so two
     * SurfaceViews side by side can show nothing (plain blue screen).
     */
    private fun addSharedView(frame: FrameLayout) {
        shared = true
        val v = TextureView(frame.context)
        v.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            private var mine: Surface? = null
            override fun onSurfaceTextureAvailable(st: SurfaceTexture, width: Int, height: Int) {
                mine = Surface(st).also { show(it) }
                // drop the direct view once the decoder has moved over
                val old = direct ?: return
                direct = null
                frame.postDelayed({ frame.removeView(old) }, 500)
            }
            override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, width: Int, height: Int) {}
            override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                gone(mine)
                mine?.release()
                mine = null
                return true
            }
            override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
        }
        frame.addView(v, if (direct != null) 1 else 0, match())
    }

    /** UI thread. A second device joined: free the TV's single video plane. */
    fun makeShared() {
        val f = view ?: return
        if (!shared) addSharedView(f)
    }

    private val hideLabel = Runnable { label?.animate()?.alpha(0f)?.setDuration(600)?.start() }

    /** UI thread. Shows the name for a few seconds, then fades it out. */
    fun setLabel(text: String, visible: Boolean) {
        name = text
        val l = label ?: return
        l.text = text
        l.removeCallbacks(hideLabel)
        l.animate().cancel()
        if (visible) {
            l.visibility = View.VISIBLE
            l.alpha = 1f
            l.postDelayed(hideLabel, 4000)
        } else {
            l.visibility = View.GONE
        }
    }

    fun release() {
        video.stop()
        audio.stop()
    }
}

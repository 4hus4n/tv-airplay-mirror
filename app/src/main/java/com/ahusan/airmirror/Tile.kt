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

    /** UI thread. The picture itself appears after [setDirect]. */
    fun createView(parent: StageLayout): View {
        val ctx = parent.context
        val d = ctx.resources.displayMetrics.density
        val frame = FrameLayout(ctx)
        frame.setBackgroundColor(Color.BLACK)
        frame.tag = this
        view = frame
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

    // The picture can be shown two ways:
    //  direct = SurfaceView, straight on the TV's video plane: smoothest, but most TVs have only
    //           one plane, so two of these at once can show nothing (plain blue screen)
    //  shared = TextureView, drawn through the GPU: works for any number of devices, but slower
    // MainActivity gives the plane to one tile and moves it when devices come and go.
    private var wantDirect: Boolean? = null
    private var directView: SurfaceView? = null
    private var directSurface: Surface? = null
    private var sharedView: TextureView? = null
    private var sharedSurface: Surface? = null
    /** The surface the decoder draws on now. */
    private var current: Surface? = null

    /** UI thread. True while this tile occupies the TV's video plane. */
    val usesPlane get() = directView != null

    /** UI thread. Switches how the picture is shown; the old view stays until the new one is ready. */
    fun setDirect(want: Boolean) {
        val frame = view ?: return
        if (wantDirect == want) return
        wantDirect = want
        if (want) {
            if (directView == null) addDirectView(frame)
        } else {
            if (sharedView == null) addSharedView(frame)
        }
        useWanted()
    }

    /** Moves the decoder to the wanted view once that has a surface, then removes the other view. */
    private fun useWanted() {
        val want = wantDirect ?: return
        val s = (if (want) directSurface else sharedSurface) ?: return
        if (current !== s) {
            current = s
            video.setSurface(s)
        }
        view?.postDelayed({
            if (wantDirect == want && current === s) {
                if (want) sharedView?.let { sharedView = null; view?.removeView(it) }
                else directView?.let { directView = null; view?.removeView(it) }
            }
        }, 500)
    }

    private fun gone(s: Surface?) {
        if (s != null && current === s) {
            current = null
            video.setSurface(null)
        }
    }

    private fun match() = FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)

    private fun addDirectView(frame: FrameLayout) {
        val v = SurfaceView(frame.context)
        v.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) { directSurface = h.surface; useWanted() }
            override fun surfaceChanged(h: SurfaceHolder, format: Int, width: Int, height: Int) {}
            override fun surfaceDestroyed(h: SurfaceHolder) { gone(directSurface); directSurface = null }
        })
        directView = v
        frame.addView(v, 0, match())
    }

    private fun addSharedView(frame: FrameLayout) {
        val v = TextureView(frame.context)
        v.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            private var mine: Surface? = null
            override fun onSurfaceTextureAvailable(st: SurfaceTexture, width: Int, height: Int) {
                mine = Surface(st)
                sharedSurface = mine
                useWanted()
            }
            override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, width: Int, height: Int) {}
            override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                gone(mine)
                if (sharedSurface === mine) sharedSurface = null
                mine?.release()
                mine = null
                return true
            }
            override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
        }
        sharedView = v
        frame.addView(v, if (directView != null) 1 else 0, match())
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

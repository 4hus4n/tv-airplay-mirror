package com.ahusan.airmirror

import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.graphics.SurfaceTexture
import android.view.Surface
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
    fun createView(parent: StageLayout): View {
        val ctx = parent.context
        val d = ctx.resources.displayMetrics.density
        val frame = FrameLayout(ctx)
        frame.setBackgroundColor(Color.BLACK)
        frame.tag = this
        // TextureView (GPU composited): TVs often have only one hardware video plane,
        // so two SurfaceViews side by side can show nothing (plain blue screen).
        val sv = TextureView(ctx)
        sv.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            private var surface: Surface? = null
            override fun onSurfaceTextureAvailable(st: SurfaceTexture, width: Int, height: Int) {
                surface = Surface(st).also { video.setSurface(it) }
            }
            override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, width: Int, height: Int) {}
            override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                video.setSurface(null)
                surface?.release()
                surface = null
                return true
            }
            override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
        }
        frame.addView(sv, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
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
        view = frame
        return frame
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

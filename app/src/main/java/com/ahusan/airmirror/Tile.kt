package com.ahusan.airmirror

import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.SurfaceHolder
import android.view.SurfaceView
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
        val sv = SurfaceView(ctx)
        sv.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) = video.setSurface(holder.surface)
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {}
            override fun surfaceDestroyed(holder: SurfaceHolder) = video.setSurface(null)
        })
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

    /** UI thread. */
    fun setLabel(text: String, visible: Boolean) {
        name = text
        label?.text = text
        label?.visibility = if (visible) View.VISIBLE else View.GONE
    }

    fun release() {
        video.stop()
        audio.stop()
    }
}

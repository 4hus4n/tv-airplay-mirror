package com.ahusan.airmirror

import android.content.Context
import android.util.AttributeSet
import android.view.ViewGroup

/**
 * Lays out mirrored devices side by side, each at its own aspect ratio, as large as fits.
 * A portrait phone next to a landscape PC gets a narrow column and the PC gets the rest.
 */
class StageLayout @JvmOverloads constructor(
    context: Context, attrs: AttributeSet? = null
) : ViewGroup(context, attrs) {

    interface Aspect { val aspect: Float }

    private val gap = (12 * resources.displayMetrics.density).toInt()

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val h = MeasureSpec.getSize(heightMeasureSpec)
        setMeasuredDimension(w, h)
        val boxes = compute(w, h)
        for (i in 0 until childCount) {
            val b = boxes[i]
            getChildAt(i).measure(
                MeasureSpec.makeMeasureSpec(b[2], MeasureSpec.EXACTLY),
                MeasureSpec.makeMeasureSpec(b[3], MeasureSpec.EXACTLY)
            )
        }
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        val boxes = compute(r - l, b - t)
        for (i in 0 until childCount) {
            val x = boxes[i]
            getChildAt(i).layout(x[0], x[1], x[0] + x[2], x[1] + x[3])
        }
    }

    /** Returns [left, top, width, height] for each child. */
    private fun compute(w: Int, h: Int): List<IntArray> {
        val n = childCount
        if (n == 0 || w == 0 || h == 0) return List(n) { IntArray(4) }
        val ars = (0 until n).map { ((getChildAt(it).tag as? Aspect)?.aspect ?: (16f / 9f)).coerceIn(0.2f, 5f) }
        val gaps = gap * (n - 1)
        val natural = ars.sumOf { (h * it).toDouble() }
        val scale = minOf(1.0, (w - gaps) / natural)
        val th = (h * scale).toInt()
        val widths = ars.map { (th * it).toInt() }
        var x = (w - widths.sum() - gaps) / 2
        val top = (h - th) / 2
        return widths.map { tw -> intArrayOf(x, top, tw, th).also { x += tw + gap } }
    }
}

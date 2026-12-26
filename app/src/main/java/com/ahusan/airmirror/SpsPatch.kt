package com.ahusan.airmirror

import java.io.ByteArrayOutputStream

/**
 * Tells the decoder it may show frames immediately. If an H.264 SPS does not say how many
 * frames can arrive out of order, many TV decoders hold back several frames "just in case",
 * which is pure delay. Mirroring streams never reorder frames, so the SPS is completed with
 * max_num_reorder_frames = 0.
 */
object SpsPatch {

    /** [sps] is one NAL unit without start code. Returned unchanged if already fine or not understood. */
    fun lowDelay(sps: ByteArray): ByteArray = try { patch(sps) } catch (_: Exception) { sps }

    private fun patch(sps: ByteArray): ByteArray {
        val r = Reader(unescape(sps))
        r.skip(8)
        val profile = r.bits(8)
        r.skip(16)
        r.ue()
        if (profile in intArrayOf(100, 110, 122, 244, 44, 83, 86, 118, 128)) {
            val chroma = r.ue()
            if (chroma == 3) r.skip(1)
            r.ue(); r.ue(); r.skip(1)
            if (r.bits(1) == 1) {
                for (i in 0 until if (chroma != 3) 8 else 12) if (r.bits(1) == 1) {
                    var last = 8
                    var next = 8
                    for (j in 0 until if (i < 6) 16 else 64) {
                        if (next != 0) next = (last + r.se() + 256) % 256
                        if (next != 0) last = next
                    }
                }
            }
        }
        r.ue()
        when (r.ue()) {
            0 -> r.ue()
            1 -> { r.skip(1); r.se(); r.se(); repeat(r.ue()) { r.se() } }
        }
        val refFrames = r.ue()
        r.skip(1)
        r.ue(); r.ue()
        if (r.bits(1) == 0) r.skip(1)
        r.skip(1)
        if (r.bits(1) == 1) repeat(4) { r.ue() }

        val w = Writer()
        val vuiFlag = r.pos
        if (r.bits(1) == 0) {
            w.copy(r, vuiFlag)
            w.bits(1, 1)      // VUI present
            w.bits(0, 8)      // aspect, overscan, video signal, chroma, timing, 2 x HRD, pic_struct: absent
        } else {
            if (r.bits(1) == 1 && r.bits(8) == 255) r.skip(32)
            if (r.bits(1) == 1) r.skip(1)
            if (r.bits(1) == 1) { r.skip(4); if (r.bits(1) == 1) r.skip(24) }
            if (r.bits(1) == 1) { r.ue(); r.ue() }
            if (r.bits(1) == 1) r.skip(65)
            val nal = r.bits(1); if (nal == 1) hrd(r)
            val vcl = r.bits(1); if (vcl == 1) hrd(r)
            if (nal == 1 || vcl == 1) r.skip(1)
            r.skip(1)
            val flag = r.pos
            if (r.bits(1) == 1) {
                r.skip(1); repeat(4) { r.ue() }
                if (r.ue() == 0) return sps
            }
            w.copy(r, flag)
        }
        w.bits(1, 1)                        // bitstream_restriction_flag
        w.bits(1, 1)                        // motion vectors may cross the picture edge
        w.ue(2); w.ue(1); w.ue(16); w.ue(16)
        w.ue(0)                             // max_num_reorder_frames
        w.ue(maxOf(refFrames, 1))           // max_dec_frame_buffering
        w.bits(1, 1)                        // stop bit
        return escape(w.bytes())
    }

    private fun hrd(r: Reader) {
        val n = r.ue() + 1
        r.skip(8)
        repeat(n) { r.ue(); r.ue(); r.skip(1) }
        r.skip(20)
    }

    private fun unescape(d: ByteArray): ByteArray {
        val o = ByteArrayOutputStream(d.size)
        var zeros = 0
        for (b in d) {
            if (zeros >= 2 && b.toInt() == 3) { zeros = 0; continue }
            zeros = if (b.toInt() == 0) zeros + 1 else 0
            o.write(b.toInt())
        }
        return o.toByteArray()
    }

    private fun escape(d: ByteArray): ByteArray {
        val o = ByteArrayOutputStream(d.size + 4)
        var zeros = 0
        for (b in d) {
            if (zeros >= 2 && (b.toInt() and 0xff) <= 3) { o.write(3); zeros = 0 }
            zeros = if (b.toInt() == 0) zeros + 1 else 0
            o.write(b.toInt())
        }
        return o.toByteArray()
    }

    private class Reader(val d: ByteArray) {
        var pos = 0
        fun bit(i: Int) = (d[i shr 3].toInt() shr (7 - (i and 7))) and 1
        fun bits(n: Int): Int { var v = 0; repeat(n) { v = (v shl 1) or bit(pos++) }; return v }
        fun skip(n: Int) { pos += n }
        fun ue(): Int {
            var z = 0
            while (bits(1) == 0) if (++z > 31) throw IllegalStateException("bad SPS")
            return (1 shl z) - 1 + bits(z)
        }
        fun se(): Int { val k = ue(); return if (k and 1 == 1) (k + 1) / 2 else -(k / 2) }
    }

    private class Writer {
        private val out = ByteArrayOutputStream()
        private var cur = 0
        private var n = 0
        private fun put(b: Int) { cur = (cur shl 1) or b; if (++n == 8) { out.write(cur); cur = 0; n = 0 } }
        fun bits(v: Int, count: Int) { for (i in count - 1 downTo 0) put((v shr i) and 1) }
        fun ue(v: Int) { val len = 32 - Integer.numberOfLeadingZeros(v + 1); bits(0, len - 1); bits(v + 1, len) }
        fun copy(r: Reader, end: Int) { for (i in 0 until end) put(r.bit(i)) }
        fun bytes(): ByteArray { while (n != 0) put(0); return out.toByteArray() }
    }
}

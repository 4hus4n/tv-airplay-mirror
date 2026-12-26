package com.ahusan.airmirror

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.os.SystemClock
import android.util.Log
import android.view.Surface
import java.nio.ByteBuffer
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * Decodes the H.264 (Annex-B) mirroring stream straight onto a Surface
 * with MediaCodec, rendering each frame as soon as it is decoded (lowest latency).
 */
class VideoDecoder(private val callback: Callback) {

    interface Callback {
        fun onFirstFrame()
        fun onVideoSizeChanged(width: Int, height: Int)
    }

    private class Packet(val data: ByteArray, val ptsUs: Long, val key: Boolean = isKey(data))

    private val queue = LinkedBlockingQueue<Packet>()
    private val lock = Object()
    @Volatile private var surface: Surface? = null
    @Volatile private var running = false
    @Volatile private var flushRequested = false
    @Volatile private var surfaceChanged = false
    private var thread: Thread? = null

    private var codec: MediaCodec? = null
    private val drainInfo = MediaCodec.BufferInfo()
    private var currentSps: ByteArray? = null
    private var lastKeyPacket: Packet? = null
    private var waitForKeyFrame = true
    private var firstFrameSent = false
    private var lastShownMs = 0L

    /** Counters for the on-screen statistics (press OK on the remote while mirroring). */
    @Volatile var framesIn = 0
        private set
    @Volatile var framesShown = 0
        private set
    @Volatile var info = ""
        private set
    val waiting get() = queue.size

    private var maxWidth = 1920
    private var maxHeight = 1080

    fun start() {
        if (running) return
        running = true
        thread = Thread({ loop() }, "VideoDecoder").also { it.start() }
    }

    fun stop() {
        running = false
        thread?.interrupt()
        thread?.join(1000)
        thread = null
        queue.clear()
        releaseCodec()
        currentSps = null
        lastKeyPacket = null
    }

    fun setSurface(s: Surface?) {
        synchronized(lock) {
            surface = s
        }
        surfaceChanged = true
    }

    fun setSourceSize(w: Int, h: Int) {
        if (w > 0 && h > 0) {
            maxWidth = maxOf(w, 1920)
            maxHeight = maxOf(h, 1080)
        }
    }

    /** New session or stream discontinuity: wait for the next SPS/IDR. */
    fun reset() {
        queue.clear()
        flushRequested = true
        lastKeyPacket = null
        waitForKeyFrame = true
        firstFrameSent = false
    }

    fun push(data: ByteArray, ptsUs: Long) {
        if (!running) return
        queue.offer(Packet(data, ptsUs))
        framesIn++
        if (queue.size > 600) {   // decoder is stuck: start again from the next keyframe
            queue.clear()
            waitForKeyFrame = true
        }
    }

    /**
     * Decoder thread. When behind, jump to the newest waiting keyframe if there is one.
     * Ordinary frames are never dropped on their own: iPhones send keyframes rarely, so a
     * gap would freeze the picture until the next one.
     */
    private fun skipToNewestKey() {
        if (queue.size <= MAX_WAITING) return
        val key = queue.lastOrNull { it.key } ?: return
        while (true) {
            val head = queue.peek() ?: return
            if (head === key) return
            queue.poll()
        }
    }

    // ---------------------------------------------------------------------

    private fun loop() {
        val info = MediaCodec.BufferInfo()
        while (running) {
            try {
                if (flushRequested) {
                    flushRequested = false
                    releaseCodec()
                }
                if (surfaceChanged) {
                    surfaceChanged = false
                    applySurface()
                }
                if (surface == null) {   // view not ready yet: keep the frames, the first one matters
                    Thread.sleep(5)
                    continue
                }
                skipToNewestKey()
                val pkt = queue.poll(5, TimeUnit.MILLISECONDS)
                if (flushRequested) {   // came in while waiting: rebuild before using this packet, not after
                    flushRequested = false
                    releaseCodec()
                }
                if (pkt != null) handlePacket(pkt)
                drain(info)
            } catch (e: InterruptedException) {
                break
            } catch (e: Exception) {
                Log.e(TAG, "decoder error, restarting codec", e)
                releaseCodec()
                waitForKeyFrame = true
            }
        }
    }

    /** Moves the running decoder to the new view; rebuilds it from the last keyframe if that fails. */
    private fun applySurface() {
        val s = surface
        val c = codec
        if (s == null) { releaseCodec(); return }
        if (c != null) {
            try {
                c.setOutputSurface(s)
                return
            } catch (e: Exception) {
                Log.w(TAG, "could not switch view, restarting decoder", e)
                releaseCodec()
            }
        }
        lastKeyPacket?.let { handlePacket(it) }
    }

    private fun handlePacket(pkt: Packet) {
        val nals = if (pkt.key) splitNals(pkt.data) else emptyList()
        var data = pkt.data
        var sps: ByteArray? = null
        var pps: ByteArray? = null
        var isKey = false
        for (n in nals) {
            if (n.isEmpty()) continue
            when (n[0].toInt() and 0x1f) {
                7 -> sps = n
                8 -> pps = n
                5 -> isKey = true
            }
        }
        if (sps != null) {
            isKey = true
            val fast = SpsPatch.lowDelay(sps)
            if (fast !== sps) {
                val o = java.io.ByteArrayOutputStream(data.size + 16)
                for (n in nals) { o.write(START); o.write(if (n === sps) fast else n) }
                data = o.toByteArray()
                sps = fast
            }
        }
        if (isKey) {
            lastKeyPacket = pkt
            waitForKeyFrame = false
        }
        if (waitForKeyFrame) return

        val s = surface ?: return
        if (sps != null && pps != null && (codec == null || !sps.contentEquals(currentSps))) {
            configure(s, sps, pps)
        }
        val c = codec ?: return

        // wait for a free input buffer, emptying finished frames meanwhile (never drop the frame)
        var index = c.dequeueInputBuffer(5_000)
        while (index < 0) {
            if (!running || flushRequested || surface == null) return
            drain(drainInfo)
            index = c.dequeueInputBuffer(5_000)
        }
        val buf: ByteBuffer = c.getInputBuffer(index) ?: return
        buf.clear()
        if (data.size > buf.capacity()) {
            Log.w(TAG, "frame too large (${data.size}), skipping")
            c.queueInputBuffer(index, 0, 0, pkt.ptsUs, 0)
            return
        }
        buf.put(data)
        val flags = if (isKey) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
        c.queueInputBuffer(index, 0, data.size, pkt.ptsUs, flags)
    }

    /**
     * Shows only the newest finished frame. While behind, frames are still decoded (so the
     * picture stays correct) but most are not drawn: drawing is limited by the TV's refresh,
     * decoding is not, and that lets the picture catch up with the device.
     */
    private fun drain(info: MediaCodec.BufferInfo) {
        val c = codec ?: return
        var ready = -1
        while (true) {
            val out = c.dequeueOutputBuffer(info, 0)
            if (out >= 0) {
                if (ready >= 0) c.releaseOutputBuffer(ready, false)
                ready = out
            } else if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                reportFormat(c.outputFormat)
            } else if (out == MediaCodec.INFO_TRY_AGAIN_LATER) {
                break
            }
        }
        if (ready < 0) return
        val now = SystemClock.elapsedRealtime()
        val waiting = queue.size
        // a little behind: about 25 pictures a second still looks smooth; far behind: catch up fast
        val show = waiting <= BEHIND || now - lastShownMs >= (if (waiting <= FAR_BEHIND) 38 else 100)
        c.releaseOutputBuffer(ready, show)
        if (show) {
            lastShownMs = now
            framesShown++
            if (!firstFrameSent) {
                firstFrameSent = true
                callback.onFirstFrame()
            }
        }
    }

    private fun reportFormat(f: MediaFormat) {
        var w = f.getInteger(MediaFormat.KEY_WIDTH)
        var h = f.getInteger(MediaFormat.KEY_HEIGHT)
        if (f.containsKey("crop-left") && f.containsKey("crop-right")) {
            w = f.getInteger("crop-right") - f.getInteger("crop-left") + 1
            h = f.getInteger("crop-bottom") - f.getInteger("crop-top") + 1
        }
        Log.i(TAG, "video size ${w}x$h")
        this.info = "${w}x$h ${codec?.name}"
        callback.onVideoSizeChanged(w, h)
    }

    private fun configure(s: Surface, sps: ByteArray, pps: ByteArray) {
        releaseCodec()
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, maxWidth, maxHeight)
        format.setByteBuffer("csd-0", ByteBuffer.wrap(START + sps))
        format.setByteBuffer("csd-1", ByteBuffer.wrap(START + pps))
        format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 * 1024 * 1024)
        format.setInteger(MediaFormat.KEY_PRIORITY, 0)   // realtime
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        }
        format.setInteger(MediaFormat.KEY_OPERATING_RATE, 60)
        // same thing on older TVs, by chip maker; unknown keys are ignored
        format.setInteger("vdec-lowlatency", 1)                              // MediaTek
        format.setInteger("vendor.low-latency.enable", 1)                    // Amlogic
        format.setInteger("vendor.rtc-ext-dec-low-latency.enable", 1)        // Exynos
        format.setInteger("vendor.qti-ext-dec-low-latency.enable", 1)        // Qualcomm
        val c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        try {
            c.configure(format, s, null, 0)
        } catch (e: Exception) {
            // some decoders reject KEY_LOW_LATENCY / priority: retry plainly
            Log.w(TAG, "configure failed, retrying without low-latency keys", e)
            c.reset()
            val plain = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, maxWidth, maxHeight)
            plain.setByteBuffer("csd-0", ByteBuffer.wrap(START + sps))
            plain.setByteBuffer("csd-1", ByteBuffer.wrap(START + pps))
            plain.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 * 1024 * 1024)
            c.configure(plain, s, null, 0)
        }
        c.setVideoScalingMode(MediaCodec.VIDEO_SCALING_MODE_SCALE_TO_FIT)
        c.start()
        codec = c
        currentSps = sps
        Log.i(TAG, "decoder started: ${c.name}")
    }

    private fun releaseCodec() {
        codec?.let {
            try { it.stop() } catch (_: Exception) {}
            try { it.release() } catch (_: Exception) {}
        }
        codec = null
        currentSps = null
    }

    companion object {
        private const val TAG = "VideoDecoder"
        /** More frames than this waiting = running late, stop drawing every one. */
        private const val BEHIND = 3
        private const val FAR_BEHIND = 20
        /** More than this = jump to the newest keyframe. */
        private const val MAX_WAITING = 12
        private val START = byteArrayOf(0, 0, 0, 1)

        /** True if the access unit starts with an SPS or IDR slice (checks only the first bytes). */
        fun isKey(d: ByteArray): Boolean {
            val end = minOf(d.size - 4, 512)
            var i = 0
            while (i < end) {
                if (d[i].toInt() == 0 && d[i + 1].toInt() == 0 && d[i + 2].toInt() == 1) {
                    val t = d[i + 3].toInt() and 0x1f
                    if (t == 7 || t == 5) return true
                    i += 3
                } else i++
            }
            return false
        }

        /** Split an Annex-B buffer into NAL units (without start codes). */
        fun splitNals(d: ByteArray): List<ByteArray> {
            val starts = ArrayList<Int>()   // index of first byte after a start code
            var i = 0
            while (i + 3 <= d.size) {
                if (d[i].toInt() == 0 && d[i + 1].toInt() == 0) {
                    if (d[i + 2].toInt() == 1) {
                        starts.add(i + 3); i += 3; continue
                    }
                    if (i + 4 <= d.size && d[i + 2].toInt() == 0 && d[i + 3].toInt() == 1) {
                        starts.add(i + 4); i += 4; continue
                    }
                }
                i++
            }
            val out = ArrayList<ByteArray>(starts.size)
            for (k in starts.indices) {
                var end = if (k + 1 < starts.size) starts[k + 1] - 3 else d.size
                // trim the extra zero of a 4-byte start code
                if (k + 1 < starts.size && end > starts[k] && d[end - 1].toInt() == 0) end--
                if (end > starts[k]) out.add(d.copyOfRange(starts[k], end))
            }
            return out
        }
    }
}

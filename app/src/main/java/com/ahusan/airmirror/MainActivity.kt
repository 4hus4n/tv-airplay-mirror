package com.ahusan.airmirror

import android.content.Context
import android.net.ConnectivityManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.EditText
import android.widget.TextView
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import java.io.File
import java.net.Inet4Address
import java.util.Locale
import java.util.concurrent.Executors
import kotlin.random.Random

class MainActivity : AppCompatActivity(), AirPlayServer.Listener, SenderServer.Listener, Tile.Events {

    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("airmirror", Context.MODE_PRIVATE) }

    private lateinit var stage: StageLayout
    private lateinit var idleView: View
    private lateinit var deviceName: TextView
    private lateinit var statusText: TextView
    private lateinit var pinView: TextView
    private lateinit var toast: TextView
    private lateinit var codeBtn: Button
    private lateinit var updateBtn: Button

    private val server = AirPlayServer(this)
    /** Mirrored devices on screen (iPhone via AirPlay, phones/PCs via AirMirror Sender), shown side by side. */
    private val tiles = java.util.concurrent.ConcurrentHashMap<String, Tile>()
    private val tileOrder = java.util.Collections.synchronizedList(mutableListOf<String>())
    private val senderServer = SenderServer({ tvName() }, this)
    private var pendingUpdate: Updater.Info? = null
    private var updating = false
    private var multicastLock: WifiManager.MulticastLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private val serverExec = Executors.newSingleThreadExecutor()
    private var serverRunning = false
    private var mirroring = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)

        stage = findViewById(R.id.stage)
        idleView = findViewById(R.id.idleView)
        deviceName = findViewById(R.id.deviceName)
        statusText = findViewById(R.id.statusText)
        pinView = findViewById(R.id.pinView)
        toast = findViewById(R.id.toast)
        codeBtn = findViewById(R.id.codeBtn)
        updateBtn = findViewById(R.id.updateBtn)
        updateBtn.setOnClickListener { onUpdateClicked() }

        findViewById<Button>(R.id.renameBtn).setOnClickListener { showRenameDialog() }
        codeBtn.setOnClickListener {
            prefs.edit().putBoolean("requireCode", !requireCode()).apply()
            restartServer()
        }
        findViewById<Button>(R.id.renameBtn).requestFocus()
        refreshIdleTexts()
        checkForUpdate(silent = true)
    }

    override fun onStart() {
        super.onStart()
        hideSystemUi()
        acquireMulticast()
        startServer()
        senderServer.start()
    }

    override fun onStop() {
        stopServer()
        senderServer.stop()
        for (id in tiles.keys.toList()) removeTile(id)
        multicastLock?.let { if (it.isHeld) it.release() }
        multicastLock = null
        wifiLock?.let { if (it.isHeld) it.release() }
        wifiLock = null
        ui.removeCallbacks(stats)
        statsOn = false
        super.onStop()
    }

    // ------------------------------------------------------------------ server

    private fun startServer() {
        if (serverRunning) return
        statusText.text = "Starting…"
        val name = tvName()
        val mac = deviceId()
        val key = File(filesDir, "airplay.pem").absolutePath
        val code = requireCode()
        serverRunning = true
        serverExec.execute {
            val port = server.start(name, mac, key, 1920, 1080, 30, code)
            ui.post {
                if (port <= 0) serverRunning = false
                statusText.text = if (port > 0) "IP ${localIp() ?: "unknown"} · waiting for a device"
                else "Could not start receiver (error $port). Check Wi-Fi and reopen the app."
            }
        }
    }

    private fun stopServer() {
        if (!serverRunning) return
        serverRunning = false
        mirroring = false
        serverExec.execute { server.stop() }
    }

    private fun restartServer() {
        stopServer()
        refreshIdleTexts()
        startServer()
    }

    // ------------------------------------------------------------------ callbacks (background threads)

    override fun onVideoData(data: ByteArray, ptsUs: Long) = tile(AIRPLAY, "iPhone").video.push(data, ptsUs)

    override fun onVideoSize(width: Int, height: Int) {
        tile(AIRPLAY, "iPhone").video.setSourceSize(width, height)
    }

    override fun onAudioFormat(ct: Int, spf: Int) = tile(AIRPLAY, "iPhone").audio.setFormat(ct)

    override fun onAudioData(data: ByteArray, ct: Int) = tile(AIRPLAY, "iPhone").audio.push(data, ct)

    override fun onVolume(fraction: Float) { tiles[AIRPLAY]?.audio?.setVolume(fraction) }

    override fun onConnections(count: Int) {
        if (count == 0) removeTile(AIRPLAY)
    }

    override fun onClient(name: String) {
        val t = tile(AIRPLAY, name)
        ui.post { t.name = name; relabel(); showToast("Connecting: $name") }
    }

    override fun onPin(pin: String) {
        ui.post {
            pinView.text = "Enter this code on your device\n$pin"
            pinView.textSize = 36f
            pinView.visibility = View.VISIBLE
            ui.removeCallbacks(hidePin)
            ui.postDelayed(hidePin, 60_000)
        }
    }

    override fun onFlushVideo() { tiles[AIRPLAY]?.video?.reset() }

    override fun onFlushAudio() { tiles[AIRPLAY]?.audio?.flush() }

    // ------------------------------------------------------------------ Android phones / PCs (AirMirror Sender)

    override fun onSenderConnected(id: String, name: String) {
        tile(id, name).audio.setFormat(4)   // AAC-LC 44.1 kHz stereo
        ui.post { showToast("Connecting: $name") }
    }

    override fun onSenderVideo(id: String, data: ByteArray, ptsUs: Long) { tiles[id]?.video?.push(data, ptsUs) }

    override fun onSenderAudio(id: String, data: ByteArray) { tiles[id]?.audio?.push(data, 4) }

    override fun onSenderDisconnected(id: String) = removeTile(id)

    // ------------------------------------------------------------------ split screen

    /** Gets or creates the tile for a device (any thread); its view is added on the UI thread. */
    private fun tile(id: String, name: String): Tile {
        tiles[id]?.let { return it }
        synchronized(tiles) {
            tiles[id]?.let { return it }
            val t = Tile(id, name, this)
            tiles[id] = t
            tileOrder.add(id)
            ui.post {
                if (tiles[id] === t && t.view == null) {
                    stage.addView(t.createView(stage))
                    balance.run()
                    relabel()
                }
            }
            return t
        }
    }

    private fun removeTile(id: String) {
        val t = synchronized(tiles) { tileOrder.remove(id); tiles.remove(id) } ?: return
        ui.post {
            t.view?.let { stage.removeView(it) }
            Thread { t.release() }.start()
            ui.removeCallbacks(balance)
            ui.postDelayed(balance, 300)   // once the plane it may have used is free
            relabel()
            updateIdle()
        }
    }

    /**
     * Gives the TV's single fast video plane to one device: a PC/phone sender if there is one
     * (big, full-size picture), otherwise the iPhone. The rest is drawn through the GPU.
     * The plane must be empty before it is handed over, so this repeats until it is.
     */
    private val balance: Runnable = object : Runnable {
        override fun run() {
            ui.removeCallbacks(this)
            val all = tiles.values.toList()
            val order = synchronized(tileOrder) { tileOrder.toList() }
            val owner = tiles[order.firstOrNull { it != AIRPLAY } ?: order.firstOrNull() ?: return] ?: return
            for (t in all) if (t !== owner) t.setDirect(false)
            if (all.any { it !== owner && it.usesPlane }) ui.postDelayed(this, 100)
            else owner.setDirect(true)
            senderServer.setShared(all.size > 1)
        }
    }

    /** Labels show only when more than one device is on screen. */
    private fun relabel() {
        val visible = tiles.size > 1
        for (t in tiles.values) t.setLabel(t.name, visible)
    }

    private fun updateIdle() {
        val showing = tiles.values.any { it.hasPicture }
        mirroring = showing
        if (showing) {
            pinView.visibility = View.GONE
            idleView.visibility = View.GONE
        } else if (tiles.isEmpty()) {
            pinView.visibility = View.GONE
            idleView.visibility = View.VISIBLE
            refreshIdleTexts()
            findViewById<Button>(R.id.renameBtn).requestFocus()
        }
    }

    override fun onTileFirstFrame(tile: Tile) {
        tile.hasPicture = true
        ui.post { updateIdle() }
    }

    override fun onTileResized(tile: Tile) {
        ui.post { stage.requestLayout() }
    }

    // ------------------------------------------------------------------ updates

    private fun onUpdateClicked() {
        val info = pendingUpdate
        if (info == null) checkForUpdate(silent = false) else downloadUpdate(info)
    }

    private fun checkForUpdate(silent: Boolean) {
        if (updating) return
        if (!silent) updateBtn.text = "Checking…"
        Thread {
            val result = try { Result.success(Updater.check(this, "AirMirror.apk")) } catch (e: Exception) { Result.failure(e) }
            ui.post {
                val info = result.getOrNull()
                pendingUpdate = info
                when {
                    info != null -> {
                        updateBtn.text = "Install update (build ${info.build})"
                        if (silent) showToast("A new AirMirror update is available")
                    }
                    result.isFailure -> {
                        updateBtn.text = "Check for updates"
                        if (!silent) showToast("Couldn't check for updates. Check the internet.")
                    }
                    else -> {
                        updateBtn.text = "Check for updates"
                        if (!silent) showToast("AirMirror is up to date (build ${Updater.currentBuild(this)})")
                    }
                }
            }
        }.start()
    }

    private fun downloadUpdate(info: Updater.Info) {
        if (updating) return
        updating = true
        updateBtn.text = "Downloading… 0%"
        Thread {
            try {
                val apk = Updater.download(this, info) { p -> ui.post { updateBtn.text = "Downloading… $p%" } }
                ui.post {
                    updating = false
                    updateBtn.text = "Install update (build ${info.build})"
                    if (!Updater.install(this, apk)) {
                        showToast("Allow AirMirror to install apps, then press Install again")
                    }
                }
            } catch (e: Exception) {
                ui.post {
                    updating = false
                    updateBtn.text = "Install update (build ${info.build})"
                    showToast("Download failed. Try again.")
                }
            }
        }.start()
    }

    private val hidePin = Runnable { pinView.visibility = View.GONE }
    private val hideToast = Runnable { toast.visibility = View.GONE }

    // ------------------------------------------------------------------ UI

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK && mirroring) {
            server.disconnect()
            senderServer.disconnect()
            showToast("Disconnected")
            return true
        }
        if ((keyCode == KeyEvent.KEYCODE_DPAD_CENTER || keyCode == KeyEvent.KEYCODE_ENTER) && mirroring) {
            statsOn = !statsOn
            ui.removeCallbacks(stats)
            if (statsOn) { statsBase.clear(); ui.post(stats) } else toast.visibility = View.GONE
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    // OK on the remote while mirroring: live numbers, to see where a slow picture comes from
    private var statsOn = false
    private val statsBase = HashMap<String, IntArray>()
    private val stats = object : Runnable {
        override fun run() {
            if (!statsOn) return
            val build = Updater.currentBuild(this@MainActivity)
            showToast("Build $build\n" + tiles.values.joinToString("\n") { t ->
                val v = t.video
                val now = intArrayOf(v.framesIn, v.framesShown)
                val old = statsBase.put(t.id, now) ?: now
                "${t.name}: received ${now[0] - old[0]}/s, shown ${now[1] - old[1]}/s, waiting ${v.waiting}\n${v.info}"
            })
            ui.postDelayed(this, 1000)
        }
    }

    private fun showToast(text: String) {
        toast.text = text
        toast.visibility = View.VISIBLE
        ui.removeCallbacks(hideToast)
        ui.postDelayed(hideToast, 3000)
    }

    private fun refreshIdleTexts() {
        deviceName.text = tvName()
        codeBtn.text = if (requireCode()) "Connection code: On" else "Connection code: Off"
    }

    private fun showRenameDialog() {
        val input = EditText(this).apply {
            setText(tvName())
            inputType = InputType.TYPE_CLASS_TEXT
            setSelection(text.length)
        }
        AlertDialog.Builder(this)
            .setTitle("TV name shown on iPhone")
            .setView(input)
            .setPositiveButton("Save") { _, _ ->
                val n = input.text.toString().trim().replace(Regex("[^\\p{L}\\p{N} '\\-]"), "")
                if (n.isNotEmpty()) {
                    prefs.edit().putString("name", n.take(40)).apply()
                    restartServer()
                }
            }
            .setNegativeButton("Cancel", null)
            .show()
    }

    @Suppress("DEPRECATION")
    private fun hideSystemUi() {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY)
    }

    // ------------------------------------------------------------------ settings & network

    private fun requireCode() = prefs.getBoolean("requireCode", false)

    private fun tvName(): String {
        prefs.getString("name", null)?.let { return it }
        val sys = try { Settings.Global.getString(contentResolver, "device_name") } catch (_: Exception) { null }
        return (sys?.takeIf { it.isNotBlank() } ?: Build.MODEL ?: "Android TV")
            .replace(Regex("[^\\p{L}\\p{N} '\\-]"), "").take(40).ifBlank { "Android TV" }
    }

    /** Stable random MAC-style id; iPhones remember the TV by this. */
    private fun deviceId(): String {
        prefs.getString("deviceId", null)?.let { return it }
        val b = Random.nextBytes(6)
        b[0] = ((b[0].toInt() and 0xFC) or 0x02).toByte()   // locally administered, unicast
        val id = b.joinToString(":") { String.format(Locale.US, "%02X", it.toInt() and 0xff) }
        prefs.edit().putString("deviceId", id).apply()
        return id
    }

    private fun acquireMulticast() {
        try {
            val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
            multicastLock = wifi.createMulticastLock("airmirror").apply {
                setReferenceCounted(false)
                acquire()
            }
            // stop the TV's Wi-Fi from napping between packets (makes the picture stutter)
            @Suppress("DEPRECATION")
            val mode = if (Build.VERSION.SDK_INT >= 29) WifiManager.WIFI_MODE_FULL_LOW_LATENCY
            else WifiManager.WIFI_MODE_FULL_HIGH_PERF
            wifiLock = wifi.createWifiLock(mode, "airmirror").apply {
                setReferenceCounted(false)
                acquire()
            }
        } catch (_: Exception) {
        }
    }

    private fun localIp(): String? {
        return try {
            val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
            val lp = cm.getLinkProperties(cm.activeNetwork) ?: return null
            lp.linkAddresses.map { it.address }.firstOrNull { it is Inet4Address }?.hostAddress
        } catch (_: Exception) {
            null
        }
    }

    companion object {
        private const val AIRPLAY = "airplay"
    }
}

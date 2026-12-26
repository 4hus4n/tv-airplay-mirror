/*
 * AirMirror for Windows - "Show this PC on TV".
 *
 * Captures the PC screen (DXGI desktop duplication) and the PC sound (WASAPI
 * loopback), encodes H.264 + AAC-LC with GStreamer and streams them to the
 * AirMirror TV app using the same protocol as the Android phone sender:
 *   TCP 47100, packets [type:1][len:4 BE][ptsUs:8 BE][payload]
 *   1 = hello (sender name), 2 = H.264 Annex-B access unit,
 *   3 = AAC-LC raw frame (44.1 kHz stereo), 4 = keep-alive.
 *
 * Usage:   amsender.exe --host <ip> [--port 47100] [--name "PC name"]
 *          amsender.exe --selftest
 * Exit:    0 = stopped, 2 = could not connect, 3 = connection lost, 4 = capture failed
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>

static SOCKET g_sock = INVALID_SOCKET;
static CRITICAL_SECTION g_send_lock;
static GMainLoop *g_loop;
static volatile LONG g_exit_code = 0;
static int g_width = 1920, g_height = 1080;

/* picture quality follows the Wi-Fi: see adapt_bitrate() */
#define MAX_KBPS 8000
#define SHARED_KBPS 4000   /* while another device is on the same TV */
#define MIN_KBPS 1500
static volatile LONG g_max_kbps = MAX_KBPS;
static volatile LONG g_blocked_ms = 0;   /* time spent waiting for the network */
static GstElement *g_venc;
static int g_kbps = MAX_KBPS;

static void logf_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

static void fail(int code) {
    InterlockedCompareExchange(&g_exit_code, code, 0);
    if (g_loop) g_main_loop_quit(g_loop);
}

/* ------------------------------------------------------------------ network */

static int send_all(const char *p, int len) {
    while (len > 0) {
        int n = send(g_sock, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int send_packet(uint8_t type, const void *data, uint32_t len, uint64_t pts_us) {
    uint8_t h[13];
    h[0] = type;
    h[1] = (uint8_t) (len >> 24); h[2] = (uint8_t) (len >> 16); h[3] = (uint8_t) (len >> 8); h[4] = (uint8_t) len;
    for (int i = 0; i < 8; i++) h[5 + i] = (uint8_t) (pts_us >> (56 - 8 * i));
    int r;
    EnterCriticalSection(&g_send_lock);
    r = send_all((const char *) h, sizeof(h));
    if (r == 0 && len) r = send_all((const char *) data, (int) len);
    LeaveCriticalSection(&g_send_lock);
    if (r != 0) {
        logf_("connection to TV lost");
        fail(3);
    }
    return r;
}

static int connect_tv(const char *host, const char *port) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) { freeaddrinfo(res); return -1; }
    /* 5 second connect timeout */
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, res->ai_addr, (int) res->ai_addrlen);
    freeaddrinfo(res);
    fd_set w, e;
    FD_ZERO(&w); FD_SET(s, &w);
    FD_ZERO(&e); FD_SET(s, &e);
    struct timeval tv = {5, 0};
    if (select(0, NULL, &w, &e, &tv) <= 0 || FD_ISSET(s, &e)) { closesocket(s); return -1; }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *) &one, sizeof(one));
    int sndbuf = 128 * 1024;   /* small on purpose: everything waiting in here is delay on the TV */
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *) &sndbuf, sizeof(sndbuf));
    DWORD to = 10000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *) &to, sizeof(to));
    g_sock = s;
    return 0;
}

/* ------------------------------------------------------------------ GStreamer */

static GstFlowReturn on_sample(GstAppSink *sink, gpointer user) {
    uint8_t type = (uint8_t) GPOINTER_TO_INT(user);
    GstSample *s = gst_app_sink_pull_sample(sink);
    if (!s) return GST_FLOW_EOS;
    GstBuffer *b = gst_sample_get_buffer(s);
    GstMapInfo m;
    if (b && gst_buffer_map(b, &m, GST_MAP_READ)) {
        GstClockTime pts = GST_BUFFER_PTS(b);
        uint64_t us = GST_CLOCK_TIME_IS_VALID(pts) ? pts / 1000 : 0;
        ULONGLONG t0 = GetTickCount64();
        int r = send_packet(type, m.data, (uint32_t) m.size, us);
        if (type == 2) InterlockedExchangeAdd(&g_blocked_ms, (LONG) (GetTickCount64() - t0));
        gst_buffer_unmap(b, &m);
        gst_sample_unref(s);
        return r == 0 ? GST_FLOW_OK : GST_FLOW_ERROR;
    }
    gst_sample_unref(s);
    return GST_FLOW_OK;
}

static void hook_sink(GstElement *pipeline, const char *name, int type) {
    GstElement *e = gst_bin_get_by_name(GST_BIN(pipeline), name);
    if (!e) return;
    GstAppSinkCallbacks cb = {0};
    cb.new_sample = on_sample;
    gst_app_sink_set_callbacks(GST_APP_SINK(e), &cb, GINT_TO_POINTER(type), NULL);
    gst_object_unref(e);
}

/* H.264 encoders, best first; each emits byte-stream AUs with SPS/PPS on every keyframe */
static const char *ENCODERS[] = {
    "x264enc name=venc tune=zerolatency speed-preset=ultrafast bitrate=8000 vbv-buf-capacity=300 key-int-max=60 bframes=0",
    "mfh264enc name=venc low-latency=true bitrate=8000 gop-size=60 bframes=0",
    "openh264enc name=venc bitrate=8000000 gop-size=60 complexity=low",
};
#define TAIL " ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! " \
             "appsink name=vsink sync=false max-buffers=30 drop=true"

static char *video_desc(int capture, int enc) {
    const char *e = ENCODERS[enc];
    if (capture == 0) {   /* GPU path: capture, scale and convert on the GPU */
        return g_strdup_printf(
            "d3d11screencapturesrc show-cursor=true ! video/x-raw(memory:D3D11Memory),framerate=30/1 ! "
            "d3d11convert ! video/x-raw(memory:D3D11Memory),format=NV12,width=%d,height=%d ! d3d11download ! "
            "queue max-size-buffers=2 leaky=downstream ! %s" TAIL, g_width, g_height, e);
    }
    if (capture == 1) {   /* CPU conversion */
        return g_strdup_printf(
            "d3d11screencapturesrc show-cursor=true ! video/x-raw(memory:D3D11Memory),framerate=30/1 ! d3d11download ! "
            "videoconvert ! videoscale ! video/x-raw,format=I420,width=%d,height=%d ! "
            "queue max-size-buffers=2 leaky=downstream ! %s" TAIL, g_width, g_height, e);
    }
    /* old GDI capture as a last resort */
    return g_strdup_printf(
        "gdiscreencapsrc cursor=true ! video/x-raw,framerate=30/1 ! videoconvert ! videoscale ! "
        "video/x-raw,format=I420,width=%d,height=%d ! queue max-size-buffers=2 leaky=downstream ! %s" TAIL,
        g_width, g_height, e);
}

static const char *AUDIO[] = {
    "wasapi2src loopback=true low-latency=true",
    "wasapisrc loopback=true low-latency=true",
};
static char *audio_desc(int src) {
    return g_strdup_printf(
        "%s ! queue ! audioconvert ! audioresample ! audio/x-raw,rate=44100,channels=2 ! "
        "avenc_aac bitrate=160000 ! audio/mpeg,mpegversion=4,stream-format=raw ! "
        "appsink name=asink sync=false max-buffers=50 drop=true", AUDIO[src]);
}

/* Builds and starts a pipeline; returns NULL if it fails to reach PLAYING. */
static GstElement *try_start(const char *desc, gboolean play) {
    GError *err = NULL;
    GstElement *p = gst_parse_launch(desc, &err);
    if (!p || err) {
        if (err) logf_("  not available: %s", err->message);
        g_clear_error(&err);
        if (p) gst_object_unref(p);
        return NULL;
    }
    if (!play) return p;
    if (gst_element_set_state(p, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE ||
        gst_element_get_state(p, NULL, NULL, 4 * GST_SECOND) == GST_STATE_CHANGE_FAILURE) {
        GstBus *bus = gst_element_get_bus(p);
        GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        if (msg) {
            GError *e2 = NULL;
            gst_message_parse_error(msg, &e2, NULL);
            logf_("  failed to start: %s", e2 ? e2->message : "?");
            g_clear_error(&e2);
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
        gst_element_set_state(p, GST_STATE_NULL);
        gst_object_unref(p);
        return NULL;
    }
    return p;
}

static GstElement *start_video(gboolean play) {
    for (int c = 0; c < 3; c++) {
        for (int e = 0; e < 3; e++) {
            char *d = video_desc(c, e);
            logf_("video: trying capture %d / encoder %d", c, e);
            GstElement *p = try_start(d, play);
            g_free(d);
            if (p) { logf_("video: ok"); return p; }
        }
    }
    return NULL;
}

static GstElement *start_audio(gboolean play) {
    for (int a = 0; a < 2; a++) {
        char *d = audio_desc(a);
        logf_("audio: trying source %d", a);
        GstElement *p = try_start(d, play);
        g_free(d);
        if (p) { logf_("audio: ok"); return p; }
    }
    return NULL;
}

static gboolean bus_cb(GstBus *bus, GstMessage *msg, gpointer data) {
    (void) bus;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
        GError *err = NULL;
        gst_message_parse_error(msg, &err, NULL);
        logf_("%s error: %s", (const char *) data, err ? err->message : "?");
        g_clear_error(&err);
        if (!strcmp((const char *) data, "video")) fail(4);
    }
    return TRUE;
}

static gboolean keepalive(gpointer d) {
    (void) d;
    send_packet(4, NULL, 0, 0);
    return G_SOURCE_CONTINUE;
}

/* Every second: if sending had to wait for the network, lower the bitrate so frames
 * go out on time; when it has been clear for a while, raise it again. */
static gboolean adapt_bitrate(gpointer d) {
    static int clear_seconds = 0;
    (void) d;
    LONG blocked = InterlockedExchange(&g_blocked_ms, 0);
    int k = g_kbps;
    if (blocked > 300) {
        clear_seconds = 0;
        k = k * 7 / 10;
        if (k < MIN_KBPS) k = MIN_KBPS;
    } else if (blocked > 100) {
        clear_seconds = 0;
    } else if (++clear_seconds >= 8) {
        clear_seconds = 0;
        k = k * 115 / 100;
    }
    if (k > g_max_kbps) k = g_max_kbps;
    if (k != g_kbps && g_venc) {
        GstElementFactory *f = gst_element_get_factory(g_venc);
        gboolean bits = f && !strcmp(GST_OBJECT_NAME(f), "openh264enc");   /* others use kbit/s */
        g_object_set(g_venc, "bitrate", (guint) (bits ? k * 1000 : k), NULL);
        logf_("network waited %ld ms, bitrate %d -> %d kbit/s", (long) blocked, g_kbps, k);
        g_kbps = k;
    }
    return G_SOURCE_CONTINUE;
}

/* Listens to the TV ('S' = sharing with another device, 'F' = full speed);
 * exits when the TV closes the connection. */
static DWORD WINAPI reader(LPVOID p) {
    (void) p;
    char buf[256];
    int n;
    while ((n = recv(g_sock, buf, sizeof(buf), 0)) > 0) {
        char c = buf[n - 1];
        if (c == 'S') InterlockedExchange(&g_max_kbps, SHARED_KBPS);
        else if (c == 'F') InterlockedExchange(&g_max_kbps, MAX_KBPS);
    }
    logf_("TV closed the connection");
    fail(3);
    return 0;
}

static void pick_size(void) {
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    if (w <= 0 || h <= 0) return;
    double s = 1.0;
    if (w > 1920) s = 1920.0 / w;
    if (h * s > 1080) s = 1080.0 / h;
    g_width = ((int) (w * s)) & ~1;
    g_height = ((int) (h * s)) & ~1;
}

int main(int argc, char **argv) {
    const char *host = NULL, *port = "47100";
    char name[256] = "Windows PC";
    gboolean selftest = FALSE;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = argv[++i];
        else if (!strcmp(argv[i], "--selftest")) selftest = TRUE;
    }
    /* name as UTF-8 from the wide command line */
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        for (int i = 1; i + 1 < wargc; i++)
            if (!wcscmp(wargv[i], L"--name"))
                WideCharToMultiByte(CP_UTF8, 0, wargv[i + 1], -1, name, sizeof(name), NULL, NULL);
        LocalFree(wargv);
    }

    SetProcessDPIAware();   /* real screen pixels, not scaled ones */
    pick_size();
    gst_init(&argc, &argv);

    if (selftest) {   /* CI: are the elements there to build the pipelines? */
        GstElement *v = start_video(FALSE), *a = start_audio(FALSE);
        int ok = v && a;
        if (v) gst_object_unref(v);
        if (a) gst_object_unref(a);
        logf_(ok ? "selftest ok" : "selftest FAILED");
        return ok ? 0 : 1;
    }
    if (!host) { logf_("usage: amsender --host <tv ip>"); return 1; }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    InitializeCriticalSection(&g_send_lock);

    logf_("connecting to %s:%s ...", host, port);
    if (connect_tv(host, port) != 0) { logf_("could not connect"); return 2; }
    send_packet(1, name, (uint32_t) strlen(name), 0);
    logf_("connected, sending %dx%d", g_width, g_height);

    g_loop = g_main_loop_new(NULL, FALSE);
    GstElement *video = start_video(TRUE);
    if (!video) { logf_("screen capture failed"); return 4; }
    hook_sink(video, "vsink", 2);
    g_venc = gst_bin_get_by_name(GST_BIN(video), "venc");
    GstBus *vb = gst_element_get_bus(video);
    gst_bus_add_watch(vb, bus_cb, "video");
    gst_object_unref(vb);

    GstElement *audio = start_audio(TRUE);   /* optional: no sound device is fine */
    if (audio) {
        hook_sink(audio, "asink", 3);
        GstBus *ab = gst_element_get_bus(audio);
        gst_bus_add_watch(ab, bus_cb, "audio");
        gst_object_unref(ab);
    } else {
        logf_("no PC sound capture; sending picture only");
    }

    CreateThread(NULL, 0, reader, NULL, 0, NULL);
    g_timeout_add_seconds(2, keepalive, NULL);
    g_timeout_add_seconds(1, adapt_bitrate, NULL);
    g_main_loop_run(g_loop);

    if (audio) { gst_element_set_state(audio, GST_STATE_NULL); gst_object_unref(audio); }
    if (g_venc) gst_object_unref(g_venc);
    gst_element_set_state(video, GST_STATE_NULL);
    gst_object_unref(video);
    closesocket(g_sock);
    return (int) g_exit_code;
}

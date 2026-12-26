/*
 * AirMirror for Windows - tray launcher.
 *
 * Runs the bundled AirPlay receiver (UxPlay, bin\uxplay.exe) in the background
 * with the bundled GStreamer, shows a tray icon, restarts the receiver if it
 * stops, and offers: Change name, Start with Windows, Show log, Restart, Quit.
 * Also runs bin\amreceiver.exe (Android phones via the AirMirror Sender app)
 * and checks GitHub Releases for updates.
 * "Show this PC on TV" runs bin\amsender.exe to stream this screen to an AirMirror TV.
 */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wchar.h>
#include <stdio.h>
#include <urlmon.h>

#ifndef AM_BUILD
#define AM_BUILD 0
#endif

#define WM_TRAY          (WM_APP + 1)
#define WM_CHILD_EXITED  (WM_APP + 2)
#define ID_TRAY          1
#define IDM_STATUS       100
#define IDM_RENAME       101
#define IDM_AUTOSTART    102
#define IDM_LOG          103
#define IDM_RESTART      104
#define IDM_QUIT         105
#define IDM_FIREWALL     106
#define IDM_UPDATE       107
#define WM_UPDATE_FOUND  (WM_APP + 3)
#define WM_UPDATE_NONE   (WM_APP + 4)
#define WM_UPDATE_READY  (WM_APP + 5)
#define WM_UPDATE_FAILED (WM_APP + 6)
#define WM_CAST_ENDED    (WM_APP + 7)
#define IDM_CAST_STOP    190
#define IDM_CAST_IP      191
#define IDM_CAST_BASE    200   /* 200..215: TVs found on the network */
#define MAX_TVS          16

static const wchar_t *VERSION_URL = L"https://github.com/4hus4n/tv-airplay-mirror/releases/download/pc/pc-version.txt";
static const wchar_t *SETUP_URL = L"https://github.com/4hus4n/tv-airplay-mirror/releases/download/pc/AirMirror-PC-Setup.exe";

static const wchar_t *APP = L"AirMirror";
static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static HWND g_hwnd;
static NOTIFYICONDATAW g_nid;
static HANDLE g_job;
static HANDLE g_child;
static HANDLE g_watch_thread;
static volatile LONG g_quitting = 0;
static wchar_t g_dir[MAX_PATH];        /* install dir (folder of this exe) */
static wchar_t g_data[MAX_PATH];       /* %LOCALAPPDATA%\AirMirror */
static wchar_t g_name[128];
static int g_failures = 0;
static HANDLE g_android;               /* bin\amreceiver.exe (Android phones) */
static HANDLE g_android_thread;
static volatile LONG g_android_stop = 0;
static int g_update_build = 0;         /* newer build found on GitHub, 0 = none */
static volatile LONG g_update_busy = 0;
static wchar_t g_setup_path[MAX_PATH];

/* "Show this PC on TV" */
typedef struct { wchar_t name[128]; char ip[64]; int port; int is_pc; DWORD seen; } tv_t;
static tv_t g_tvs[MAX_TVS];
static int g_ntv = 0;
static tv_t g_menu_tvs[MAX_TVS];        /* snapshot shown in the open menu */
static int g_menu_ntv = 0;
static CRITICAL_SECTION g_tv_lock;
static HANDLE g_cast;                   /* bin\amsender.exe while casting */
static wchar_t g_cast_name[128];
static volatile LONG g_cast_stopping = 0;
static DWORD g_last_start = 0;

/* ------------------------------------------------------------ helpers */

static void path_join(wchar_t *out, size_t n, const wchar_t *a, const wchar_t *b) {
    _snwprintf(out, n, L"%s\\%s", a, b);
    out[n - 1] = 0;
}

static void trim(wchar_t *s) {
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L'\r' || s[n - 1] == L'\n' || s[n - 1] == L' ' || s[n - 1] == L'\t')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == L' ' || s[i] == L'\t' || s[i] == 0xFEFF) i++;
    if (i) memmove(s, s + i, (wcslen(s + i) + 1) * sizeof(wchar_t));
}

/* name file holds the AirPlay name as UTF-8 text */
static void load_name(void) {
    wchar_t file[MAX_PATH];
    path_join(file, MAX_PATH, g_data, L"name.txt");
    g_name[0] = 0;
    FILE *f = _wfopen(file, L"rb");
    if (f) {
        char buf[256] = {0};
        size_t r = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[r] = 0;
        char *p = buf;
        if ((unsigned char) p[0] == 0xEF && (unsigned char) p[1] == 0xBB && (unsigned char) p[2] == 0xBF) p += 3;
        MultiByteToWideChar(CP_UTF8, 0, p, -1, g_name, 127);
        trim(g_name);
    }
    if (!g_name[0]) {
        DWORD n = 127;
        if (!GetComputerNameW(g_name, &n) || !g_name[0]) wcscpy(g_name, L"Windows PC");
        /* write default so the user can edit it */
        f = _wfopen(file, L"wb");
        if (f) {
            char u[512];
            WideCharToMultiByte(CP_UTF8, 0, g_name, -1, u, sizeof(u), NULL, NULL);
            fputs(u, f);
            fputs("\r\n", f);
            fclose(f);
        }
    }
    /* keep only characters that are safe in an mDNS service name */
    for (wchar_t *c = g_name; *c; c++) {
        if (*c == L'"' || *c == L'\\' || *c == L'.' || *c == L'@' || *c < 32) *c = L' ';
    }
    trim(g_name);
    if (!g_name[0]) wcscpy(g_name, L"Windows PC");
}

static BOOL autostart_enabled(void) {
    HKEY k;
    BOOL on = FALSE;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        on = RegQueryValueExW(k, APP, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
        RegCloseKey(k);
    }
    return on;
}

static void set_autostart(BOOL on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_WRITE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH], val[MAX_PATH + 16];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        _snwprintf(val, MAX_PATH + 16, L"\"%s\" --tray", exe);
        RegSetValueExW(k, APP, 0, REG_SZ, (const BYTE *) val, (DWORD) ((wcslen(val) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, APP);
    }
    RegCloseKey(k);
}

static void balloon(const wchar_t *title, const wchar_t *text) {
    g_nid.uFlags = NIF_INFO;
    wcsncpy(g_nid.szInfoTitle, title, 63);
    g_nid.szInfoTitle[63] = 0;
    wcsncpy(g_nid.szInfo, text, 255);
    g_nid.szInfo[255] = 0;
    g_nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void set_tip(const wchar_t *tip) {
    g_nid.uFlags = NIF_TIP;
    wcsncpy(g_nid.szTip, tip, 127);
    g_nid.szTip[127] = 0;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* ------------------------------------------------------------ receiver process */

static DWORD WINAPI watch_child(LPVOID p) {
    HANDLE h = (HANDLE) p;
    WaitForSingleObject(h, INFINITE);
    if (!g_quitting) PostMessageW(g_hwnd, WM_CHILD_EXITED, 0, 0);
    return 0;
}

static void stop_receiver(void) {
    if (g_child) {
        TerminateProcess(g_child, 0);
        WaitForSingleObject(g_child, 3000);
        CloseHandle(g_child);
        g_child = NULL;
    }
    if (g_watch_thread) {
        WaitForSingleObject(g_watch_thread, 1000);
        CloseHandle(g_watch_thread);
        g_watch_thread = NULL;
    }
}

static BOOL start_receiver(void) {
    wchar_t bin[MAX_PATH], exe[MAX_PATH], plugins[MAX_PATH], scanner[MAX_PATH],
            registry[MAX_PATH], logfile[MAX_PATH], keyfile[MAX_PATH];
    path_join(bin, MAX_PATH, g_dir, L"bin");
    path_join(exe, MAX_PATH, bin, L"uxplay.exe");
    path_join(plugins, MAX_PATH, g_dir, L"lib\\gstreamer-1.0");
    path_join(scanner, MAX_PATH, g_dir, L"libexec\\gstreamer-1.0\\gst-plugin-scanner.exe");
    path_join(registry, MAX_PATH, g_data, L"gst-registry.bin");
    path_join(logfile, MAX_PATH, g_data, L"log.txt");
    path_join(keyfile, MAX_PATH, g_data, L"airplay.pem");

    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(NULL, L"bin\\uxplay.exe is missing. Please reinstall AirMirror.", APP, MB_ICONERROR);
        return FALSE;
    }

    /* environment: bundled GStreamer only, never a system-wide one */
    static wchar_t path_env[32768];
    _snwprintf(path_env, 32768, L"%s;%s\\System32;%s", bin, _wgetenv(L"SystemRoot") ? _wgetenv(L"SystemRoot") : L"C:\\Windows",
               _wgetenv(L"SystemRoot") ? _wgetenv(L"SystemRoot") : L"C:\\Windows");
    SetEnvironmentVariableW(L"PATH", path_env);
    SetEnvironmentVariableW(L"GST_PLUGIN_SYSTEM_PATH_1_0", plugins);
    SetEnvironmentVariableW(L"GST_PLUGIN_SYSTEM_PATH", plugins);
    SetEnvironmentVariableW(L"GST_PLUGIN_PATH_1_0", NULL);
    SetEnvironmentVariableW(L"GST_PLUGIN_PATH", NULL);
    SetEnvironmentVariableW(L"GST_PLUGIN_SCANNER_1_0", scanner);
    SetEnvironmentVariableW(L"GST_PLUGIN_SCANNER", scanner);
    SetEnvironmentVariableW(L"GST_REGISTRY_1_0", registry);
    SetEnvironmentVariableW(L"GST_REGISTRY", registry);
    SetEnvironmentVariableW(L"HOME", g_data);   /* uxplay looks for ~/.uxplayrc */

    /* full screen D3D11 window, receiver name, remembered pairing key */
    static wchar_t cmd[2048];
    _snwprintf(cmd, 2048,
               L"\"%s\" -n \"%s\" -nh -vs d3d11videosink -fs -nofreeze -key \"%s\"",
               exe, g_name, keyfile);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE log = CreateFileW(logfile, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    if (log != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
        si.hStdInput = NULL;
    }
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, bin, &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) {
        MessageBoxW(NULL, L"Could not start the AirPlay receiver.", APP, MB_ICONERROR);
        return FALSE;
    }
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_child = pi.hProcess;
    g_last_start = GetTickCount();
    g_watch_thread = CreateThread(NULL, 0, watch_child, g_child, 0, NULL);

    wchar_t tip[128];
    _snwprintf(tip, 128, L"AirMirror - \"%s\" is ready", g_name);
    set_tip(tip);
    return TRUE;
}

/* ------------------------------------------------------------ Android receiver */

static BOOL launch_android(void) {
    wchar_t bin[MAX_PATH], exe[MAX_PATH], logfile[MAX_PATH];
    path_join(bin, MAX_PATH, g_dir, L"bin");
    path_join(exe, MAX_PATH, bin, L"amreceiver.exe");
    path_join(logfile, MAX_PATH, g_data, L"android-log.txt");
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return FALSE;
    static wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%s\" -n \"%s\"", exe, g_name);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE log = CreateFileW(logfile, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    if (log != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
    }
    ZeroMemory(&pi, sizeof(pi));
    /* environment (PATH, GStreamer paths) was already set up by start_receiver */
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, bin, &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) return FALSE;
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_android = pi.hProcess;
    return TRUE;
}

/* keeps amreceiver.exe running; restarts it if it exits */
static DWORD WINAPI android_keeper(LPVOID p) {
    (void) p;
    int quick_fails = 0;
    while (!g_android_stop && !g_quitting) {
        DWORD t0 = GetTickCount();
        if (!launch_android()) return 0;
        WaitForSingleObject(g_android, INFINITE);
        CloseHandle(g_android);
        g_android = NULL;
        if (g_android_stop || g_quitting) break;
        quick_fails = (GetTickCount() - t0 < 10000) ? quick_fails + 1 : 0;
        if (quick_fails >= 5) return 0;
        Sleep(1500);
    }
    return 0;
}

static void start_android(void) {
    InterlockedExchange(&g_android_stop, 0);
    g_android_thread = CreateThread(NULL, 0, android_keeper, NULL, 0, NULL);
}

static void stop_android(void) {
    InterlockedExchange(&g_android_stop, 1);
    HANDLE h = g_android;
    if (h) TerminateProcess(h, 0);
    if (g_android_thread) {
        WaitForSingleObject(g_android_thread, 3000);
        CloseHandle(g_android_thread);
        g_android_thread = NULL;
    }
}

static void restart_receiver(void) {
    stop_android();
    stop_receiver();
    load_name();
    start_receiver();
    start_android();
}

/* ------------------------------------------------------------ updates */

static DWORD WINAPI update_check_thread(LPVOID p) {
    BOOL silent = (BOOL) (INT_PTR) p;
    wchar_t tmp[MAX_PATH], file[MAX_PATH], url[512];
    GetTempPathW(MAX_PATH, tmp);
    path_join(file, MAX_PATH, tmp, L"airmirror-pc-version.txt");
    _snwprintf(url, 512, L"%s?t=%lu", VERSION_URL, GetTickCount());
    DeleteFileW(file);
    int build = 0;
    if (URLDownloadToFileW(NULL, url, file, 0, NULL) == S_OK) {
        FILE *f = _wfopen(file, L"rb");
        if (f) {
            if (fscanf(f, "%d", &build) != 1) build = 0;
            fclose(f);
        }
        DeleteFileW(file);
        PostMessageW(g_hwnd, build > AM_BUILD ? WM_UPDATE_FOUND : WM_UPDATE_NONE, (WPARAM) build, (LPARAM) silent);
    } else {
        PostMessageW(g_hwnd, WM_UPDATE_FAILED, 0, (LPARAM) silent);
    }
    InterlockedExchange(&g_update_busy, 0);
    return 0;
}

static void check_updates(BOOL silent) {
    if (InterlockedExchange(&g_update_busy, 1)) return;
    HANDLE t = CreateThread(NULL, 0, update_check_thread, (LPVOID) (INT_PTR) silent, 0, NULL);
    if (t) CloseHandle(t); else InterlockedExchange(&g_update_busy, 0);
}

static DWORD WINAPI update_download_thread(LPVOID p) {
    (void) p;
    wchar_t tmp[MAX_PATH], url[512];
    GetTempPathW(MAX_PATH, tmp);
    path_join(g_setup_path, MAX_PATH, tmp, L"AirMirror-PC-Setup.exe");
    _snwprintf(url, 512, L"%s?t=%lu", SETUP_URL, GetTickCount());
    DeleteFileW(g_setup_path);
    HRESULT hr = URLDownloadToFileW(NULL, url, g_setup_path, 0, NULL);
    PostMessageW(g_hwnd, hr == S_OK ? WM_UPDATE_READY : WM_UPDATE_FAILED, 0, 0);
    InterlockedExchange(&g_update_busy, 0);
    return 0;
}

static void install_update(void) {
    if (InterlockedExchange(&g_update_busy, 1)) return;
    balloon(APP, L"Downloading the AirMirror update...");
    HANDLE t = CreateThread(NULL, 0, update_download_thread, NULL, 0, NULL);
    if (t) CloseHandle(t); else InterlockedExchange(&g_update_busy, 0);
}

/* ------------------------------------------------------------ menu actions */

static void open_log(void) {
    wchar_t logfile[MAX_PATH];
    path_join(logfile, MAX_PATH, g_data, L"log.txt");
    ShellExecuteW(NULL, L"open", L"notepad.exe", logfile, NULL, SW_SHOWNORMAL);
}

static void rename_receiver(void) {
    wchar_t file[MAX_PATH];
    path_join(file, MAX_PATH, g_data, L"name.txt");
    MessageBoxW(NULL,
                L"Notepad will open with the name your iPhone sees.\n\n"
                L"Type the new name, save (Ctrl+S) and close Notepad.\nAirMirror restarts with the new name.",
                APP, MB_ICONINFORMATION);
    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = L"notepad.exe";
    sei.lpParameters = file;
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }
    restart_receiver();
    wchar_t msg[200];
    _snwprintf(msg, 200, L"Your PC now shows as \"%s\" in Screen Mirroring.", g_name);
    balloon(APP, msg);
}

static void fix_firewall(void) {
    /* re-adds the inbound rule (needs admin, so ask via UAC) */
    wchar_t exe[MAX_PATH], exe2[MAX_PATH], args[2048];
    path_join(exe, MAX_PATH, g_dir, L"bin\\uxplay.exe");
    path_join(exe2, MAX_PATH, g_dir, L"bin\\amreceiver.exe");
    _snwprintf(args, 2048,
               L"/c netsh advfirewall firewall delete rule name=\"AirMirror\" & "
               L"netsh advfirewall firewall add rule name=\"AirMirror\" dir=in action=allow "
               L"program=\"%s\" enable=yes profile=any & "
               L"netsh advfirewall firewall delete rule name=\"AirMirror Android\" & "
               L"netsh advfirewall firewall add rule name=\"AirMirror Android\" dir=in action=allow "
               L"program=\"%s\" enable=yes profile=any", exe, exe2);
    ShellExecuteW(NULL, L"runas", L"cmd.exe", args, NULL, SW_HIDE);
}

/* ------------------------------------------------------------ Show this PC on TV */

static int is_local_ip(const char *ip) {
    char host[256];
    if (!strcmp(ip, "127.0.0.1")) return 1;
    if (gethostname(host, sizeof(host)) != 0) return 0;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) return 0;
    int found = 0;
    for (struct addrinfo *a = res; a && !found; a = a->ai_next) {
        char s[64];
        inet_ntop(AF_INET, &((struct sockaddr_in *) a->ai_addr)->sin_addr, s, sizeof(s));
        if (!strcmp(s, ip)) found = 1;
    }
    freeaddrinfo(res);
    return found;
}

/* broadcasts AIRMIRROR_DISCOVER every few seconds and remembers who answers */
static DWORD WINAPI discovery_thread(LPVOID p) {
    (void) p;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    BOOL on = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *) &on, sizeof(on));
    DWORD to = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *) &to, sizeof(to));
    struct sockaddr_in bc = {0};
    bc.sin_family = AF_INET;
    bc.sin_port = htons(47101);
    bc.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    const char *msg = "AIRMIRROR_DISCOVER";
    DWORD last = 0;
    char buf[512];
    while (!g_quitting) {
        if (GetTickCount() - last > 3000) {
            sendto(s, msg, (int) strlen(msg), 0, (struct sockaddr *) &bc, sizeof(bc));
            last = GetTickCount();
        }
        struct sockaddr_in from;
        int fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, (struct sockaddr *) &from, &fl);
        if (n <= 0) continue;
        buf[n] = 0;
        /* AIRMIRROR|name|port|kind */
        if (strncmp(buf, "AIRMIRROR|", 10) != 0) continue;
        char *name = buf + 10, *bar = strchr(name, '|');
        if (!bar) continue;
        *bar = 0;
        int port = atoi(bar + 1);
        char *kind = strchr(bar + 1, '|');
        char ip[64];
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
        if (port <= 0 || is_local_ip(ip)) continue;
        EnterCriticalSection(&g_tv_lock);
        int i;
        for (i = 0; i < g_ntv; i++) if (!strcmp(g_tvs[i].ip, ip) && g_tvs[i].port == port) break;
        if (i == g_ntv && g_ntv < MAX_TVS) g_ntv++;
        if (i < MAX_TVS) {
            MultiByteToWideChar(CP_UTF8, 0, name, -1, g_tvs[i].name, 127);
            strncpy(g_tvs[i].ip, ip, sizeof(g_tvs[i].ip) - 1);
            g_tvs[i].port = port;
            g_tvs[i].is_pc = kind && !strncmp(kind + 1, "pc", 2);
            g_tvs[i].seen = GetTickCount();
        }
        LeaveCriticalSection(&g_tv_lock);
    }
    closesocket(s);
    return 0;
}

static DWORD WINAPI cast_watch(LPVOID p) {
    HANDLE h = (HANDLE) p;
    WaitForSingleObject(h, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(h, &code);
    PostMessageW(g_hwnd, WM_CAST_ENDED, (WPARAM) code, (LPARAM) h);
    return 0;
}

static void stop_cast(void) {
    if (g_cast) {
        InterlockedExchange(&g_cast_stopping, 1);
        TerminateProcess(g_cast, 0);
        WaitForSingleObject(g_cast, 3000);
    }
}

static void start_cast(const char *ip, int port, const wchar_t *tvname) {
    stop_cast();
    wchar_t bin[MAX_PATH], exe[MAX_PATH], logfile[MAX_PATH];
    path_join(bin, MAX_PATH, g_dir, L"bin");
    path_join(exe, MAX_PATH, bin, L"amsender.exe");
    path_join(logfile, MAX_PATH, g_data, L"cast-log.txt");
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        balloon(APP, L"bin\\amsender.exe is missing. Please reinstall AirMirror.");
        return;
    }
    static wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%s\" --host %S --port %d --name \"%s\"", exe, ip, port, g_name);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE log = CreateFileW(logfile, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    if (log != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log;
        si.hStdError = log;
    }
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, bin, &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) { balloon(APP, L"Could not start screen sharing."); return; }
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_cast = pi.hProcess;
    InterlockedExchange(&g_cast_stopping, 0);
    wcsncpy(g_cast_name, tvname, 127);
    g_cast_name[127] = 0;
    HANDLE t = CreateThread(NULL, 0, cast_watch, g_cast, 0, NULL);
    if (t) CloseHandle(t);
    wchar_t msg[200];
    _snwprintf(msg, 200, L"Showing this PC on \"%s\". Right-click the tray icon to stop.", g_cast_name);
    balloon(APP, msg);
}

/* the user types the TV's IP address into Notepad (shown on the AirMirror TV screen) */
static void cast_to_ip(void) {
    wchar_t file[MAX_PATH];
    path_join(file, MAX_PATH, g_data, L"tv-ip.txt");
    if (GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = _wfopen(file, L"wb");
        if (f) { fputs("192.168.1.", f); fclose(f); }
    }
    MessageBoxW(NULL,
                L"Notepad will open. Type the TV's IP address\n(it is shown on the AirMirror screen on the TV),\n"
                L"then save (Ctrl+S) and close Notepad.",
                APP, MB_ICONINFORMATION);
    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = L"notepad.exe";
    sei.lpParameters = file;
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        CloseHandle(sei.hProcess);
    }
    char ip[64] = {0};
    FILE *f = _wfopen(file, L"rb");
    if (f) {
        if (fgets(ip, sizeof(ip), f)) {
            char *e = ip + strlen(ip);
            while (e > ip && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
        }
        fclose(f);
    }
    struct in_addr a;
    if (inet_pton(AF_INET, ip, &a) != 1) {
        balloon(APP, L"That doesn't look like an IP address (example: 192.168.1.20).");
        return;
    }
    wchar_t wip[64];
    MultiByteToWideChar(CP_UTF8, 0, ip, -1, wip, 64);
    start_cast(ip, 47100, wip);
}

static void show_menu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU m = CreatePopupMenu();
    wchar_t status[160];
    _snwprintf(status, 160, L"Ready as \"%s\"", g_name);
    AppendMenuW(m, MF_STRING | MF_GRAYED, IDM_STATUS, status);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);

    /* Show this PC on TV */
    if (g_cast) {
        wchar_t stop[200];
        _snwprintf(stop, 200, L"Stop showing this PC on \"%s\"", g_cast_name);
        AppendMenuW(m, MF_STRING | MF_DEFAULT, IDM_CAST_STOP, stop);
    } else {
        HMENU sub = CreatePopupMenu();
        EnterCriticalSection(&g_tv_lock);
        g_menu_ntv = 0;
        for (int i = 0; i < g_ntv; i++) {
            if (GetTickCount() - g_tvs[i].seen < 12000) g_menu_tvs[g_menu_ntv++] = g_tvs[i];
        }
        LeaveCriticalSection(&g_tv_lock);
        for (int i = 0; i < g_menu_ntv; i++) {
            wchar_t item[160];
            _snwprintf(item, 160, L"%s%s", g_menu_tvs[i].name, g_menu_tvs[i].is_pc ? L"  (PC)" : L"");
            AppendMenuW(sub, MF_STRING, IDM_CAST_BASE + i, item);
        }
        if (!g_menu_ntv) AppendMenuW(sub, MF_STRING | MF_GRAYED, 0, L"Searching... open AirMirror on the TV");
        AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
        AppendMenuW(sub, MF_STRING, IDM_CAST_IP, L"Enter TV IP address...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR) sub, L"Show this PC on TV");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_RENAME, L"Change name...");
    AppendMenuW(m, MF_STRING | (autostart_enabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_STRING, IDM_RESTART, L"Restart receiver");
    AppendMenuW(m, MF_STRING, IDM_FIREWALL, L"iPhone can't find PC? Fix firewall");
    AppendMenuW(m, MF_STRING, IDM_LOG, L"Show log");
    wchar_t upd[96];
    if (g_update_build) _snwprintf(upd, 96, L"Install update (build %d)", g_update_build);
    else _snwprintf(upd, 96, L"Check for updates (build %d)", AM_BUILD);
    AppendMenuW(m, MF_STRING | (g_update_build ? MF_DEFAULT : 0), IDM_UPDATE, upd);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_QUIT, L"Quit AirMirror");
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) show_menu(hwnd);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_RENAME: rename_receiver(); break;
        case IDM_AUTOSTART: set_autostart(!autostart_enabled()); break;
        case IDM_RESTART: restart_receiver(); balloon(APP, L"Receiver restarted."); break;
        case IDM_FIREWALL: fix_firewall(); break;
        case IDM_LOG: open_log(); break;
        case IDM_UPDATE: if (g_update_build) install_update(); else check_updates(FALSE); break;
        case IDM_QUIT: DestroyWindow(hwnd); break;
        case IDM_CAST_STOP: stop_cast(); break;
        case IDM_CAST_IP: cast_to_ip(); break;
        default: {
            int i = LOWORD(wp) - IDM_CAST_BASE;
            if (i >= 0 && i < g_menu_ntv) start_cast(g_menu_tvs[i].ip, g_menu_tvs[i].port, g_menu_tvs[i].name);
        }
        }
        return 0;
    case WM_CHILD_EXITED: {
        /* receiver stopped on its own (e.g. mirroring window closed): restart it */
        DWORD alive = GetTickCount() - g_last_start;
        g_failures = (alive < 10000) ? g_failures + 1 : 0;
        stop_receiver();
        if (g_failures >= 5) {
            set_tip(L"AirMirror - stopped (see log)");
            balloon(APP, L"The receiver keeps stopping. Right-click the tray icon > Show log.");
            g_failures = 0;
        } else {
            Sleep(g_failures ? 1500 : 300);
            start_receiver();
        }
        return 0;
    }
    case WM_UPDATE_FOUND: {
        g_update_build = (int) wp;
        wchar_t msg[160];
        _snwprintf(msg, 160, L"A new version (build %d) is available. Right-click the tray icon > Install update.", g_update_build);
        balloon(L"AirMirror update", msg);
        return 0;
    }
    case WM_UPDATE_NONE:
        if (!lp) {
            wchar_t msg[96];
            _snwprintf(msg, 96, L"AirMirror is up to date (build %d).", AM_BUILD);
            balloon(APP, msg);
        }
        return 0;
    case WM_UPDATE_FAILED:
        if (!lp) balloon(APP, L"Couldn't reach GitHub to check for updates. Check the internet.");
        return 0;
    case WM_UPDATE_READY: {
        /* silent install; the installer restarts AirMirror when it finishes */
        HINSTANCE r = ShellExecuteW(NULL, L"runas", g_setup_path, L"/SILENT /SUPPRESSMSGBOXES /NORESTART", NULL, SW_SHOWNORMAL);
        if ((INT_PTR) r > 32) DestroyWindow(hwnd);
        else balloon(APP, L"Update cancelled.");
        return 0;
    }
    case WM_TIMER:
        if (wp == 1) { KillTimer(hwnd, 1); check_updates(TRUE); }
        return 0;
    case WM_CAST_ENDED: {
        HANDLE h = (HANDLE) lp;
        if (h == g_cast) {
            g_cast = NULL;
            wchar_t msg[220];
            if (g_cast_stopping) _snwprintf(msg, 220, L"Stopped showing this PC on \"%s\".", g_cast_name);
            else if (wp == 2) _snwprintf(msg, 220, L"Couldn't connect to \"%s\". Is AirMirror open on the TV?", g_cast_name);
            else if (wp == 4) _snwprintf(msg, 220, L"Couldn't capture this PC's screen. See cast-log.txt in the log folder.");
            else _snwprintf(msg, 220, L"Stopped showing this PC on \"%s\" (connection ended).", g_cast_name);
            balloon(APP, msg);
        }
        CloseHandle(h);
        return 0;
    }
    case WM_DESTROY:
        InterlockedExchange(&g_quitting, 1);
        stop_cast();
        stop_android();
        stop_receiver();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show) {
    HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\AirMirrorTray");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"AirMirror is already running.\nLook for its icon in the taskbar tray (near the clock).",
                    APP, MB_ICONINFORMATION);
        return 0;
    }
    BOOL quiet = cmdline && wcsstr(cmdline, L"--tray") != NULL;

    GetModuleFileNameW(NULL, g_dir, MAX_PATH);
    wchar_t *slash = wcsrchr(g_dir, L'\\');
    if (slash) *slash = 0;

    wchar_t local[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, local) != S_OK) wcscpy(local, g_dir);
    path_join(g_data, MAX_PATH, local, L"AirMirror");
    CreateDirectoryW(g_data, NULL);
    load_name();

    /* child receiver dies with us */
    g_job = CreateJobObjectW(NULL, NULL);
    if (g_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        ZeroMemory(&li, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"AirMirrorTrayWnd";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(wc.lpszClassName, APP, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, inst, NULL);

    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = ID_TRAY;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    wcscpy(g_nid.szTip, L"AirMirror");
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    if (!start_receiver()) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        return 1;
    }
    InitializeCriticalSection(&g_tv_lock);
    { HANDLE dt = CreateThread(NULL, 0, discovery_thread, NULL, 0, NULL); if (dt) CloseHandle(dt); }
    start_android();
    SetTimer(g_hwnd, 1, 15000, NULL);   /* check for updates shortly after start */
    if (!quiet) {
        wchar_t msg[256];
        _snwprintf(msg, 256, L"iPhone: Control Centre > Screen Mirroring > \"%s\". Android: AirMirror Sender app.", g_name);
        balloon(L"AirMirror is ready", msg);
    }

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    ReleaseMutex(mutex);
    return 0;
}

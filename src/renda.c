// renda - 軽量連打ツール (Win32 API のみ)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define APP_CLASS L"RendaMainWindow"
#define APP_TITLE L"連打ツール"
#define WM_APP_DONE (WM_APP + 1)
#define WM_APP_TRAY (WM_APP + 2)
#define INPUT_TAG 0x52454E44 // 自分が送った入力の目印 (dwExtraInfo)

#define CPS_MIN 0.01
#define CPS_MAX 1000.0
#define COUNT_MAX 999999999.0
#define KEYS_MAX 4
#define TARGETS_MAX (3 + KEYS_MAX)

enum { TARGET_LEFT, TARGET_RIGHT, TARGET_MIDDLE, TARGET_KEY };
enum { TIMER_STATUS = 1, TIMER_HOVER };
enum { CAP_NONE, CAP_TARGET, CAP_HOTKEY };
enum {
    ID_STATUS = 100, ID_SUB,
    ID_LABEL, ID_NOTE,
    ID_LEFT = 120, ID_RIGHT, ID_MIDDLE, // TARGET_* と同じ順
    ID_KEY1 = 124,                      // KEYS_MAX 個の連番
    ID_SPEED = 130,
    ID_HOTKEY = 140, ID_HOLD, ID_AUTO,
    ID_COUNT = 150,
    ID_MENU_TOGGLE = 200, ID_MENU_EXIT
};

// ---- 設定 ----
static struct {
    BOOL mouse[3];       // 連打するボタン (TARGET_* の順)
    UINT keys[KEYS_MAX]; // 連打するキー (VK)。前から nkeys 個
    int nkeys;
    double cps;          // 1秒あたりの回数
    int hold;            // 1 = 対象を押している間だけ連打 / 0 = 自動で連打し続ける
    long count;          // 自動停止する回数 (0 = 無制限)
    UINT hotkey;         // 開始/停止キー (VK)
} cfg = { { TRUE }, { 0 }, 0, 20.0, 1, 0, VK_F6 }; // 実行中は変更しない

// ---- 状態 ----
// 連打する対象。1つにつき1本のスレッドが受け持つ
typedef struct {
    int kind;                         // TARGET_*
    UINT key;                         // kind が TARGET_KEY のときの VK
    UINT generation;
    HANDLE thread, pressed;           // pressed: 押された合図
    volatile LONG held, done, paused; // 指で押されている / 連打した回数 / 自分の画面の上なので休止中
    BOOL taken;                       // 指で押した分を横取りした
    LONG rateBase;
} Target;
static Target g_targets[TARGETS_MAX];
static int g_ntargets;
static BOOL g_running;
static volatile LONG g_alive; // 動いているスレッドの数
static HWND g_wnd, g_hover; // g_hover: カーソルが乗っているボタン
static HFONT g_font, g_fontBig, g_fontSmall;
static HANDLE g_stop;
static HANDLE g_hookThread, g_hookReady; // 長押しの監視用
static BOOL g_hookOk;
static UINT g_generation;
static int g_capture;
static BOOL g_hotkeyOk;
static LARGE_INTEGER g_freq;
static WCHAR g_ini[MAX_PATH + 16];
static double g_rate;
static BOOL g_rateReady;
static LONGLONG g_rateTime;

// ---- 連打スレッド ----
static LONGLONG now_ticks(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// 指定時刻まで眠る。停止要求が来たら FALSE。
static BOOL wait_until(HANDLE timer, LONGLONG target)
{
    HANDLE h[2] = { g_stop, timer };
    for (;;) {
        LONGLONG rest = target - now_ticks();
        if (rest <= 0) return WaitForSingleObject(g_stop, 0) != WAIT_OBJECT_0;
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)((double)rest * 1e7 / (double)g_freq.QuadPart);
        if (due.QuadPart == 0) due.QuadPart = -1;
        if (!SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) return FALSE;
        if (WaitForMultipleObjects(2, h, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return FALSE;
    }
}

static void make_inputs(const Target *tg, INPUT *down, INPUT *up)
{
    ZeroMemory(down, sizeof *down);
    ZeroMemory(up, sizeof *up);
    if (tg->kind == TARGET_KEY) {
        // ゲームにも届きやすいスキャンコードで送る
        UINT sc = MapVirtualKeyW(tg->key, MAPVK_VK_TO_VSC_EX);
        down->type = INPUT_KEYBOARD;
        down->ki.wVk = (WORD)tg->key;
        down->ki.dwExtraInfo = INPUT_TAG;
        down->ki.wScan = (WORD)(sc & 0xFF);
        if (sc & 0xFF) down->ki.dwFlags = KEYEVENTF_SCANCODE;
        if ((sc >> 8) == 0xE0) down->ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        *up = *down;
        up->ki.dwFlags |= KEYEVENTF_KEYUP;
        return;
    }
    int t = tg->kind;
    // 左右ボタンを入れ替えている環境では SendInput も入れ替わるので戻す
    if (GetSystemMetrics(SM_SWAPBUTTON) && t != TARGET_MIDDLE)
        t = t == TARGET_LEFT ? TARGET_RIGHT : TARGET_LEFT;
    static const DWORD d[] = { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN };
    static const DWORD u[] = { MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP };
    down->type = up->type = INPUT_MOUSE;
    down->mi.dwExtraInfo = up->mi.dwExtraInfo = INPUT_TAG;
    down->mi.dwFlags = d[t];
    up->mi.dwFlags = u[t];
}

// 自分の画面を連打して設定を壊さないための判定
static BOOL over_self(const Target *tg)
{
    if (tg->kind == TARGET_KEY) return GetForegroundWindow() == g_wnd && !IsIconic(g_wnd);
    POINT p;
    if (!GetCursorPos(&p)) return FALSE;
    HWND w = WindowFromPoint(p);
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

static void click_loop(Target *tg, HANDLE timer)
{
    const double freq = (double)g_freq.QuadPart;
    const double period = freq / cfg.cps;
    INPUT down, up;
    make_inputs(tg, &down, &up);
    // 押しっぱなし時間は間隔の半分、最大25ms（1フレームごとに入力を見るゲーム向け）
    double press = period / 2;
    if (press > freq * 0.025) press = freq * 0.025;

    double next = (double)now_ticks();
    for (long n = 0; cfg.count == 0 || n < cfg.count;) {
        if (over_self(tg)) {
            InterlockedExchange(&tg->paused, 1);
            if (!wait_until(timer, now_ticks() + g_freq.QuadPart / 50)) return;
            next = (double)now_ticks();
            continue;
        }
        InterlockedExchange(&tg->paused, 0);
        SendInput(1, &down, sizeof down);
        BOOL go = wait_until(timer, (LONGLONG)(next + press));
        SendInput(1, &up, sizeof up); // 停止時も必ず離す
        InterlockedExchange(&tg->done, ++n);
        if (!go) return;
        // 予定時刻を積み上げるので誤差が溜まらない。大きく遅れたら追いかけず仕切り直す
        next += period;
        double t = (double)now_ticks();
        if (t - next > freq * 0.05) next = t;
        if (!wait_until(timer, (LONGLONG)next)) return;
    }
}

// 対象が押されている間だけ連打する。短く押したときも必ず1回は出す
static void hold_loop(Target *tg, HANDLE timer)
{
    const double freq = (double)g_freq.QuadPart;
    const double period = freq / cfg.cps;
    HANDLE h[2] = { g_stop, tg->pressed };
    INPUT down, up;
    make_inputs(tg, &down, &up);
    double press = period / 2;
    if (press > freq * 0.025) press = freq * 0.025;

    while (WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        double next = (double)now_ticks();
        long n = 0;
        do {
            ResetEvent(tg->pressed);
            if (!over_self(tg)) {
                SendInput(1, &down, sizeof down);
                BOOL go = wait_until(timer, (LONGLONG)(next + press));
                SendInput(1, &up, sizeof up); // 停止時も必ず離す
                InterlockedIncrement(&tg->done);
                n++;
                if (!go) return;
            }
            next += period;
            double t = (double)now_ticks();
            if (t - next > freq * 0.05) next = t;
            // 遅い連打でも、離したらすぐ次の長押しに備える
            while (tg->held && (t = (double)now_ticks()) < next) {
                double slice = t + freq * 0.01;
                if (!wait_until(timer, (LONGLONG)(slice < next ? slice : next))) return;
            }
        } while (tg->held && (cfg.count == 0 || n < cfg.count));
    }
}

// ---- 長押しの監視 ----
// 指で押した分はここで止め、代わりに hold_loop が押す・離すを送る。TRUE なら元の入力を捨てる
static BOOL physical(Target *tg, BOOL down)
{
    if (down) {
        if (tg->held) return TRUE; // キーの自動リピート
        tg->taken = !over_self(tg);
        if (!tg->taken) return FALSE;
        InterlockedExchange(&tg->held, 1);
        SetEvent(tg->pressed);
        return TRUE;
    }
    if (!tg->held) return FALSE;
    InterlockedExchange(&tg->held, 0);
    return tg->taken;
}

static LRESULT CALLBACK mouse_hook(int code, WPARAM w, LPARAM l)
{
    static const UINT downs[] = { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN };
    const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)l;
    if (code == HC_ACTION && m->dwExtraInfo != INPUT_TAG)
        for (int i = 0; i < g_ntargets; i++) {
            Target *tg = &g_targets[i];
            if (tg->kind == TARGET_KEY) continue;
            UINT down = downs[tg->kind];
            if ((w == down || w == down + 1) && physical(tg, w == down)) return 1;
        }
    return CallNextHookEx(NULL, code, w, l);
}

static LRESULT CALLBACK key_hook(int code, WPARAM w, LPARAM l)
{
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)l;
    if (code == HC_ACTION && k->dwExtraInfo != INPUT_TAG) {
        UINT vk = k->vkCode;
        if (vk >= VK_LSHIFT && vk <= VK_RMENU) vk = VK_SHIFT + (vk - VK_LSHIFT) / 2; // 左右の区別をなくす
        for (int i = 0; i < g_ntargets; i++) {
            Target *tg = &g_targets[i];
            if (tg->kind == TARGET_KEY && tg->key == vk && physical(tg, !(k->flags & LLKHF_UP))) return 1;
        }
    }
    return CallNextHookEx(NULL, code, w, l);
}

// 画面の処理に引きずられてマウスが重くならないよう、専用スレッドで監視する
static DWORD WINAPI hook_thread(void *arg)
{
    (void)arg;
    MSG msg;
    PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE); // メッセージ受付を先に作る
    BOOL mouse = FALSE, key = FALSE;
    for (int i = 0; i < g_ntargets; i++) {
        if (g_targets[i].kind == TARGET_KEY) key = TRUE;
        else mouse = TRUE;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    HHOOK mh = mouse ? SetWindowsHookExW(WH_MOUSE_LL, mouse_hook, inst, 0) : NULL;
    HHOOK kh = key ? SetWindowsHookExW(WH_KEYBOARD_LL, key_hook, inst, 0) : NULL;
    g_hookOk = (!mouse || mh) && (!key || kh);
    SetEvent(g_hookReady);
    if (g_hookOk) while (GetMessageW(&msg, NULL, 0, 0) > 0) { }
    if (mh) UnhookWindowsHookEx(mh);
    if (kh) UnhookWindowsHookEx(kh);
    return 0;
}

static void stop_hook(void)
{
    if (!g_hookThread) return;
    PostThreadMessageW(GetThreadId(g_hookThread), WM_QUIT, 0, 0);
    WaitForSingleObject(g_hookThread, INFINITE);
    CloseHandle(g_hookThread);
    g_hookThread = NULL;
}

static BOOL start_hook(void)
{
    g_hookThread = CreateThread(NULL, 0, hook_thread, NULL, 0, NULL);
    if (!g_hookThread) return FALSE;
    SetThreadPriority(g_hookThread, THREAD_PRIORITY_HIGHEST);
    WaitForSingleObject(g_hookReady, INFINITE);
    if (!g_hookOk) stop_hook();
    return g_hookOk;
}

static DWORD WINAPI worker(void *arg)
{
    Target *tg = arg;
    const UINT generation = tg->generation;
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (timer) {
        if (cfg.hold) hold_loop(tg, timer);
        else click_loop(tg, timer);
        CloseHandle(timer);
    }
    // 全部の対象が終わったら停止を頼む
    if (InterlockedDecrement(&g_alive) == 0) PostMessageW(g_wnd, WM_APP_DONE, generation, 0);
    return 0;
}

// ---- 配色 ----
enum { C_BG, C_BUTTON, C_FIELD, C_SEL, C_HOVER, C_LINE, C_TEXT, C_MUTED, C_ACCENT, C_ON_ACCENT, C_COUNT };
static const COLORREF g_light[C_COUNT] = {
    RGB(255, 255, 255), RGB(246, 247, 248), RGB(255, 255, 255), RGB(231, 241, 251), RGB(234, 237, 240),
    RGB(200, 204, 209), RGB(27, 31, 36), RGB(91, 101, 112), RGB(15, 96, 170), RGB(255, 255, 255)
};
static const COLORREF g_dark[C_COUNT] = {
    RGB(31, 34, 38), RGB(43, 47, 53), RGB(24, 27, 30), RGB(38, 59, 80), RGB(56, 61, 68),
    RGB(76, 83, 92), RGB(240, 242, 244), RGB(166, 175, 184), RGB(110, 184, 240), RGB(16, 24, 32)
};
static const COLORREF *g_col = g_light;
static HBRUSH g_br[C_COUNT];

static void load_theme(void)
{
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size);
    g_col = light ? g_light : g_dark;
    for (int i = 0; i < C_COUNT; i++) {
        if (g_br[i]) DeleteObject(g_br[i]);
        g_br[i] = CreateSolidBrush(g_col[i]);
    }
    BOOL dark = !light;
    DwmSetWindowAttribute(g_wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
}

// ---- 部品の一覧 (96dpi 基準) ----
enum { K_LABEL, K_EDIT, K_SEG, K_KEY };
#define CLIENT_W 356
#define HEAD_H 56
#define CLIENT_H 278
#define ROW_H 26

static const struct { int id, kind; const WCHAR *text; int x, y, w; } g_items[] = {
    { ID_LABEL, K_LABEL, L"マウス", 16, 68, 92 },
    { ID_LEFT, K_SEG, L"左", 112, 68, 54 },
    { ID_RIGHT, K_SEG, L"右", 170, 68, 54 },
    { ID_MIDDLE, K_SEG, L"中", 228, 68, 54 },
    { ID_LABEL, K_LABEL, L"キー", 16, 102, 92 },
    { ID_KEY1, K_KEY, L"", 112, 102, 54 },
    { ID_KEY1 + 1, K_KEY, L"", 170, 102, 54 },
    { ID_KEY1 + 2, K_KEY, L"", 228, 102, 54 },
    { ID_KEY1 + 3, K_KEY, L"", 286, 102, 54 },
    { ID_LABEL, K_LABEL, L"速度", 16, 136, 92 },
    { ID_SPEED, K_EDIT, L"", 112, 136, 64 },
    { ID_LABEL, K_LABEL, L"回/秒", 182, 136, 38 },
    { ID_NOTE, K_LABEL, L"（最大1000）", 220, 136, 120 },
    { ID_LABEL, K_LABEL, L"開始/停止キー", 16, 170, 92 },
    { ID_HOTKEY, K_KEY, L"", 112, 170, 132 },
    { ID_LABEL, K_LABEL, L"動作", 16, 204, 92 },
    { ID_HOLD, K_SEG, L"押している間だけ", 112, 204, 122 },
    { ID_AUTO, K_SEG, L"自動", 238, 204, 102 },
    { ID_LABEL, K_LABEL, L"回数制限", 16, 238, 92 },
    { ID_COUNT, K_EDIT, L"", 112, 238, 64 },
    { ID_LABEL, K_LABEL, L"回", 182, 238, 16 },
    { ID_NOTE, K_LABEL, L"（0で無制限）", 198, 238, 120 },
};
#define ITEMS ((int)ARRAYSIZE(g_items))
static HWND g_hwnds[ITEMS], g_status, g_sub;

static HWND item(int id) { return GetDlgItem(g_wnd, id); }

static int kind_of(int id)
{
    for (int i = 0; i < ITEMS; i++) if (g_items[i].id == id) return g_items[i].kind;
    return K_LABEL;
}

static BOOL is_on(int id)
{
    if (id >= ID_LEFT && id <= ID_MIDDLE) return cfg.mouse[id - ID_LEFT];
    switch (id) {
    case ID_HOLD: return cfg.hold;
    case ID_AUTO: return !cfg.hold;
    }
    return FALSE;
}

// ---- 表示の更新 ----
static void key_name(UINT vk, WCHAR *buf, int len)
{
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LONG l = (LONG)((sc & 0xFF) << 16);
    if ((sc >> 8) == 0xE0) l |= 1 << 24;
    if (vk >= VK_F1 && vk <= VK_F24) swprintf(buf, len, L"F%u", vk - VK_F1 + 1);
    else if (!(sc & 0xFF) || !GetKeyNameTextW(l, buf, len)) swprintf(buf, len, L"キー 0x%02X", vk);
}

static void set_text(HWND h, const WCHAR *s)
{
    WCHAR old[128];
    GetWindowTextW(h, old, 128);
    if (lstrcmpW(old, s)) SetWindowTextW(h, s);
}

static BOOL any_held(void)
{
    for (int i = 0; i < g_ntargets; i++) if (g_targets[i].held) return TRUE;
    return FALSE;
}

static void reset_rate(void)
{
    for (int i = 0; i < g_ntargets; i++) g_targets[i].rateBase = g_targets[i].done;
    g_rate = 0;
    g_rateReady = FALSE;
    g_rateTime = now_ticks();
}

// 対象が複数でも設定の速度と比べられるよう、合計ではなく一番速い対象の速さを出す
static void update_rate(void)
{
    LONGLONG t = now_ticks();
    double sec = (double)(t - g_rateTime) / (double)g_freq.QuadPart, best = 0;
    if (sec < 1.0) return;
    for (int i = 0; i < g_ntargets; i++) {
        LONG n = g_targets[i].done;
        double v = (n - g_targets[i].rateBase) / sec;
        if (v > best) best = v;
        g_targets[i].rateBase = n;
    }
    g_rate = g_rateReady ? best : 0; // 最初の1秒は端数なので出さない
    g_rateReady = TRUE;
    g_rateTime = t;
}

// 3桁ごとにカンマを入れる
static void group_digits(long v, WCHAR *out)
{
    WCHAR s[16];
    int n = swprintf(s, 16, L"%ld", v), k = 0;
    for (int i = 0; i < n; i++) {
        if (i && (n - i) % 3 == 0) out[k++] = L',';
        out[k++] = s[i];
    }
    out[k] = 0;
}

static const WCHAR *target_name(void)
{
    static const WCHAR *mouse[] = { L"左ボタン", L"右ボタン", L"中ボタン" };
    static WCHAR key[64];
    if (g_ntargets != 1) return L"対象";
    if (g_targets[0].kind != TARGET_KEY) return mouse[g_targets[0].kind];
    key_name(g_targets[0].key, key, 64);
    return key;
}

static BOOL has_target(void) { return cfg.nkeys || cfg.mouse[0] || cfg.mouse[1] || cfg.mouse[2]; }

static void update_status(void)
{
    WCHAR key[64], big[128], sub[128];
    key_name(cfg.hotkey, key, 64);
    if (g_running) {
        WCHAR num[24];
        long done = 0;
        int paused = 0, keys = 0;
        for (int i = 0; i < g_ntargets; i++) {
            done += g_targets[i].done;
            paused += g_targets[i].paused;
            keys += g_targets[i].kind == TARGET_KEY;
        }
        BOOL idle = cfg.hold && !any_held(), rest = paused == g_ntargets; // 全部休んでいるときだけ知らせる
        group_digits(done, num);
        swprintf(big, 128, rest ? L"ON（一時停止中）　%ls回" : L"ON　%ls回", num);
        if (idle) reset_rate(); // 押していない時間を速度に混ぜない
        else update_rate();
        if (rest) lstrcpyW(sub, !keys ? L"カーソルをウィンドウの外に出すと再開します" : keys == g_ntargets ?
                           L"他のウィンドウに切り替えると再開します" : L"このウィンドウから離れると再開します");
        else if (idle) swprintf(sub, 128, L"%lsを押している間だけ連打（%lsで停止）", target_name(), key);
        else {
            int n = swprintf(sub, 128, L"%lsで停止", key);
            if (cfg.cps >= 2 && g_rate > 0) swprintf(sub + n, 128 - n, L"（実測 %.1f回/秒）", g_rate);
        }
    } else if (g_capture) {
        lstrcpyW(big, g_capture == CAP_HOTKEY ? L"開始/停止キーを押してください" : L"連打するキーを押してください");
        lstrcpyW(sub, L"Escでキャンセル");
    } else if (!g_hotkeyOk) {
        swprintf(big, 128, L"%lsは他のアプリが使用中です", key);
        lstrcpyW(sub, L"別のキーに変更してください");
    } else {
        lstrcpyW(big, L"OFF");
        if (has_target()) swprintf(sub, 128, L"%lsで開始", key);
        else lstrcpyW(sub, L"連打するボタンかキーを選んでください");
    }
    set_text(g_status, big);
    set_text(g_sub, sub);
}

// ---- アイコンと通知領域 ----
static HICON g_icons[2]; // 小さいアイコン [ON]
static BOOL g_tray;      // 通知領域に出ている
static UINT g_taskbarCreated;

static BOOL tray(DWORD action)
{
    NOTIFYICONDATAW n = { .cbSize = sizeof n, .hWnd = g_wnd, .uID = 1, .uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP };
    n.uCallbackMessage = WM_APP_TRAY;
    n.hIcon = g_icons[g_running];
    lstrcpyW(n.szTip, g_running ? APP_TITLE L"　ON" : APP_TITLE L"　OFF");
    return Shell_NotifyIconW(action, &n);
}

// タスクバー、窓の左上、通知領域のアイコン。ON は青、OFF は灰色
static void update_icon(void)
{
    static HICON large[2];
    static int shown = -1;
    int on = g_running;
    if (shown == on) return;
    shown = on;
    if (!large[on]) {
        HINSTANCE inst = GetModuleHandleW(NULL);
        const WCHAR *name = MAKEINTRESOURCEW(on ? 1 : 2);
        large[on] = LoadImageW(inst, name, IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        g_icons[on] = LoadImageW(inst, name, IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    }
    SendMessageW(g_wnd, WM_SETICON, ICON_BIG, (LPARAM)large[on]);
    SendMessageW(g_wnd, WM_SETICON, ICON_SMALL, (LPARAM)g_icons[on]);
    if (g_tray) tray(NIM_MODIFY);
}

static void refresh(void)
{
    update_icon();
    WCHAR s[96];
    BOOL run = g_running;
    // 登録済みのキーと、その右に「追加」を1つ出す
    for (int i = 0; i < KEYS_MAX; i++) {
        HWND h = item(ID_KEY1 + i);
        if (i < cfg.nkeys) key_name(cfg.keys[i], s, 64);
        else lstrcpyW(s, L"追加");
        set_text(h, s);
        BOOL show = i < cfg.nkeys || (i == cfg.nkeys && !run);
        if (!show && GetFocus() == h) SetFocus(g_wnd);
        ShowWindow(h, show ? SW_SHOWNA : SW_HIDE);
    }
    key_name(cfg.hotkey, s, 64);
    lstrcatW(s, L" 変更");
    set_text(item(ID_HOTKEY), g_capture == CAP_HOTKEY ? L"入力待ち" : s);

    for (int i = 0; i < ITEMS; i++) {
        if (g_items[i].kind == K_EDIT) SendMessageW(g_hwnds[i], EM_SETREADONLY, run, 0);
        else if (g_items[i].kind > K_EDIT) {
            if (run && GetFocus() == g_hwnds[i]) SetFocus(g_wnd);
            EnableWindow(g_hwnds[i], !run);
        }
    }
    update_status();
    RedrawWindow(g_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// ---- 入力欄 ----
static double clamp(double v, double lo, double hi) { return !(v >= lo) ? lo : v > hi ? hi : v; }

static void put_number(int id, double v)
{
    WCHAR s[32];
    swprintf(s, 32, v >= 1000 ? L"%.0f" : L"%.6g", v);
    set_text(item(id), s);
}

static double get_number(int id, double fallback, double lo, double hi)
{
    WCHAR s[32], *end;
    GetWindowTextW(item(id), s, 32);
    double v = wcstod(s, &end);
    return end == s ? fallback : clamp(v, lo, hi);
}

static void write_fields(void)
{
    put_number(ID_SPEED, cfg.cps);
    put_number(ID_COUNT, cfg.count);
}

// 入力欄を読み、範囲外なら直して表示へ戻す
static void read_fields(void)
{
    cfg.cps = get_number(ID_SPEED, cfg.cps, CPS_MIN, CPS_MAX);
    cfg.count = (long)get_number(ID_COUNT, 0, 0, COUNT_MAX);
    write_fields();
}

// ---- 設定の保存 (exe と同じ場所の renda.ini) ----
static double load_num(const WCHAR *name, double def, double lo, double hi)
{
    WCHAR s[40], *end;
    GetPrivateProfileStringW(L"renda", name, L"", s, 40, g_ini);
    double v = wcstod(s, &end);
    return end == s ? def : clamp(v, lo, hi);
}

static void save_num(const WCHAR *name, double v)
{
    WCHAR s[40];
    swprintf(s, 40, L"%.10g", v);
    WritePrivateProfileStringW(L"renda", name, s, g_ini);
}

static BOOL has_key(UINT vk)
{
    for (int i = 0; i < cfg.nkeys; i++) if (cfg.keys[i] == vk) return TRUE;
    return FALSE;
}

static void add_key(UINT vk)
{
    if (vk && vk != cfg.hotkey && cfg.nkeys < KEYS_MAX && !has_key(vk)) cfg.keys[cfg.nkeys++] = vk;
}

static const WCHAR *g_mouseNames[] = { L"left", L"right", L"middle" };

static void load_config(void)
{
    DWORD n = GetModuleFileNameW(NULL, g_ini, MAX_PATH);
    while (n && g_ini[n - 1] != L'\\') n--;
    lstrcpyW(g_ini + n, L"renda.ini");
    cfg.cps = load_num(L"cps", cfg.cps, CPS_MIN, CPS_MAX);
    cfg.hold = !(int)load_num(L"auto", !cfg.hold, 0, 1);
    cfg.count = (long)load_num(L"count", cfg.count, 0, COUNT_MAX);
    cfg.hotkey = (UINT)load_num(L"hotkey", cfg.hotkey, 1, 254);
    int old = (int)load_num(L"target", TARGET_LEFT, TARGET_LEFT, TARGET_KEY); // 1.0.0 は対象が1つだけ
    for (int i = 0; i < 3; i++) cfg.mouse[i] = load_num(g_mouseNames[i], old == i, 0, 1) == 1;
    for (int i = 0; i < KEYS_MAX; i++) {
        WCHAR name[8];
        swprintf(name, 8, L"key%d", i + 1);
        add_key((UINT)load_num(name, i == 0 && old == TARGET_KEY ? load_num(L"key", 'Z', 1, 254) : 0, 0, 254));
    }
}

static void save_config(void)
{
    for (int i = 0; i < 3; i++) save_num(g_mouseNames[i], cfg.mouse[i]);
    for (int i = 0; i < KEYS_MAX; i++) {
        WCHAR name[8];
        swprintf(name, 8, L"key%d", i + 1);
        save_num(name, i < cfg.nkeys ? cfg.keys[i] : 0);
    }
    save_num(L"cps", cfg.cps);
    save_num(L"auto", !cfg.hold);
    save_num(L"count", cfg.count);
    save_num(L"hotkey", cfg.hotkey);
}

// ---- ホットキー ----
// Shift や Ctrl を押しながらでも反応するよう組み合わせも登録する
static const UINT g_mods[] = { 0, MOD_SHIFT, MOD_CONTROL, MOD_CONTROL | MOD_SHIFT };

static void unregister_hotkey(void)
{
    for (int i = 0; i < (int)ARRAYSIZE(g_mods); i++) UnregisterHotKey(g_wnd, i + 1);
}

static void register_hotkey(void)
{
    unregister_hotkey();
    g_hotkeyOk = RegisterHotKey(g_wnd, 1, MOD_NOREPEAT, cfg.hotkey);
    for (int i = 1; g_hotkeyOk && i < (int)ARRAYSIZE(g_mods); i++)
        RegisterHotKey(g_wnd, i + 1, g_mods[i] | MOD_NOREPEAT, cfg.hotkey);
}

// ---- 開始・停止 ----
static void stop_run(void)
{
    if (!g_running) return;
    SetEvent(g_stop);
    for (int i = 0; i < g_ntargets; i++) {
        if (!g_targets[i].thread) continue;
        WaitForSingleObject(g_targets[i].thread, INFINITE);
        CloseHandle(g_targets[i].thread);
    }
    stop_hook(); // 監視は pressed を使うので、閉じる前に止める
    for (int i = 0; i < g_ntargets; i++) CloseHandle(g_targets[i].pressed);
    g_running = FALSE;
    KillTimer(g_wnd, TIMER_STATUS);
    refresh();
}

static void add_target(int kind, UINT key)
{
    Target *tg = &g_targets[g_ntargets++];
    ZeroMemory(tg, sizeof *tg);
    tg->kind = kind;
    tg->key = key;
    tg->generation = g_generation;
    tg->pressed = CreateEventW(NULL, FALSE, FALSE, NULL);
}

static void start_run(void)
{
    if (g_running || g_capture) return;
    if (!has_target()) { MessageBeep(MB_ICONWARNING); return; }
    read_fields();
    g_generation++;
    g_ntargets = 0;
    for (int i = 0; i < 3; i++) if (cfg.mouse[i]) add_target(i, 0);
    for (int i = 0; i < cfg.nkeys; i++) add_target(TARGET_KEY, cfg.keys[i]);
    reset_rate();
    ResetEvent(g_stop);
    g_running = TRUE;
    BOOL ok = !cfg.hold || start_hook();
    g_alive = g_ntargets;
    for (int i = 0; ok && i < g_ntargets; i++) {
        Target *tg = &g_targets[i];
        tg->thread = CreateThread(NULL, 0, worker, tg, 0, NULL);
        if (tg->thread) SetThreadPriority(tg->thread, THREAD_PRIORITY_HIGHEST);
        else ok = FALSE;
    }
    if (!ok) {
        stop_run();
        set_text(g_status, L"開始できませんでした");
        return;
    }
    SetTimer(g_wnd, TIMER_STATUS, 100, NULL);
    refresh();
}

// ---- キーの変更 ----
static void end_capture(void)
{
    if (!g_capture) return;
    g_capture = CAP_NONE;
    register_hotkey();
    refresh();
}

static void begin_capture(int what)
{
    g_capture = what;
    unregister_hotkey();
    refresh();
}

static void captured(UINT vk)
{
    if (vk == VK_ESCAPE) { end_capture(); return; }
    BOOL mod = vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN;
    BOOL hot = g_capture == CAP_HOTKEY;
    // 開始キーと連打キーが同じだと自分で自分を止めてしまう
    BOOL same = hot ? has_key(vk) : vk == cfg.hotkey, twice = !hot && has_key(vk);
    if (same || twice || (mod && hot)) {
        MessageBeep(MB_ICONWARNING);
        set_text(g_sub, same ? L"開始/停止キーと連打キーは同じにできません" :
                 twice ? L"そのキーは登録済みです" : L"Shiftなどの修飾キーは使えません");
        return;
    }
    if (hot) cfg.hotkey = vk;
    else add_key(vk);
    end_capture();
}

// ---- レイアウトと描画 ----
static UINT g_dpi = 96;
static int px(int v) { return MulDiv(v, (int)g_dpi, 96); }

static void resize_window(void)
{
    RECT r = { 0, 0, px(CLIENT_W), px(CLIENT_H) };
    AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(g_wnd, GWL_STYLE), FALSE, WS_EX_COMPOSITED, g_dpi);
    SetWindowPos(g_wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static HFONT make_font(int size, int weight, const WCHAR *face)
{
    return CreateFontW(-px(size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

static void layout(void)
{
    HFONT oldFont = g_font, oldBig = g_fontBig, oldSmall = g_fontSmall;
    g_font = make_font(13, FW_NORMAL, L"Yu Gothic UI");
    // 状態表示は数字の幅がそろった Segoe UI。連打中に文字が揺れない
    g_fontBig = make_font(16, FW_BOLD, L"Segoe UI");
    g_fontSmall = make_font(12, FW_NORMAL, L"Segoe UI");
    SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontBig, TRUE);
    SendMessageW(g_sub, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
    MoveWindow(g_status, px(16), px(7), px(CLIENT_W - 32), px(23), TRUE);
    MoveWindow(g_sub, px(16), px(31), px(CLIENT_W - 32), px(18), TRUE);
    for (int i = 0; i < ITEMS; i++) {
        int x = px(g_items[i].x), y = px(g_items[i].y), w = px(g_items[i].w), h = px(ROW_H);
        SendMessageW(g_hwnds[i], WM_SETFONT, (WPARAM)(g_items[i].id == ID_NOTE ? g_fontSmall : g_font), TRUE);
        if (g_items[i].kind == K_EDIT) { // 枠は親が描くので内側に置く
            x += px(6); w -= px(12); y += px(4); h -= px(7);
        } else if (g_items[i].kind == K_LABEL) {
            y += px(4); h -= px(6);
        }
        MoveWindow(g_hwnds[i], x, y, w, h, TRUE);
    }
    if (oldFont) DeleteObject(oldFont);
    if (oldBig) DeleteObject(oldBig);
    if (oldSmall) DeleteObject(oldSmall);
}

static void create_controls(HINSTANCE inst)
{
    const DWORD base = WS_CHILD | WS_VISIBLE;
    g_status = CreateWindowExW(0, L"STATIC", L"", base | SS_NOPREFIX, 0, 0, 0, 0, g_wnd, (HMENU)ID_STATUS, inst, NULL);
    g_sub = CreateWindowExW(0, L"STATIC", L"", base | SS_NOPREFIX, 0, 0, 0, 0, g_wnd, (HMENU)ID_SUB, inst, NULL);
    for (int i = 0; i < ITEMS; i++) {
        int k = g_items[i].kind;
        const WCHAR *cls = k == K_LABEL ? L"STATIC" : k == K_EDIT ? L"EDIT" : L"BUTTON";
        DWORD style = k == K_LABEL ? SS_NOPREFIX : k == K_EDIT ? WS_TABSTOP | ES_RIGHT | ES_AUTOHSCROLL : WS_TABSTOP | BS_OWNERDRAW;
        g_hwnds[i] = CreateWindowExW(0, cls, g_items[i].text, base | style, 0, 0, 0, 0,
                                     g_wnd, (HMENU)(INT_PTR)g_items[i].id, inst, NULL);
        if (k == K_EDIT) SendMessageW(g_hwnds[i], EM_SETLIMITTEXT, 10, 0);
    }
}

static COLORREF mix(COLORREF a, COLORREF b, double t)
{
    return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t + 0.5),
               (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t + 0.5),
               (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t + 0.5));
}

static double cover(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// 角のなめらかな角丸の箱。角だけ1ピクセルずつ混色する（GDI+ を読み込まずに済む）
static void round_box(HDC dc, RECT r, int rad, int fill, int line, int back)
{
    const int bw = px(1) > 0 ? px(1) : 1;
    RECT in = r;
    InflateRect(&in, -bw, -bw);
    FillRect(dc, &r, g_br[line]);
    FillRect(dc, &in, g_br[fill]);
    for (int y = 0; y < rad; y++) for (int x = 0; x < rad; x++) {
        double dx = rad - x - 0.5, dy = rad - y - 0.5, d = sqrt(dx * dx + dy * dy);
        COLORREF c = mix(mix(g_col[back], g_col[line], cover(rad - d + 0.5)), g_col[fill], cover(rad - bw - d + 0.5));
        SetPixelV(dc, r.left + x, r.top + y, c);
        SetPixelV(dc, r.right - 1 - x, r.top + y, c);
        SetPixelV(dc, r.left + x, r.bottom - 1 - y, c);
        SetPixelV(dc, r.right - 1 - x, r.bottom - 1 - y, c);
    }
}

static RECT box(int x, int y, int w)
{
    RECT r = { px(x), px(y), px(x) + px(w), px(y) + px(ROW_H) };
    return r;
}

static void draw_background(HDC dc)
{
    RECT r;
    GetClientRect(g_wnd, &r);
    FillRect(dc, &r, g_br[C_BG]);
    if (g_running) { // ON の間は状態表示の背景を塗る
        RECT head = r;
        head.bottom = px(HEAD_H);
        FillRect(dc, &head, g_br[C_ACCENT]);
    }
    r.top = px(HEAD_H);
    r.bottom = r.top + (px(1) > 0 ? px(1) : 1);
    FillRect(dc, &r, g_br[C_LINE]);
    HWND focus = GetFocus();
    for (int i = 0; i < ITEMS; i++)
        if (g_items[i].kind == K_EDIT)
            round_box(dc, box(g_items[i].x, g_items[i].y, g_items[i].w), px(4), C_FIELD,
                      focus == g_hwnds[i] ? C_ACCENT : C_LINE, C_BG);
}

static void text_in(HDC dc, const WCHAR *s, RECT r, int color, UINT align)
{
    SetTextColor(dc, g_col[color]);
    DrawTextW(dc, s, -1, &r, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

// 割り当て中のキー。開始/停止キーは右に「変更」、連打するキーは中に「×」が付く
static void paint_key(HDC dc, RECT r, int id, BOOL down, BOOL hover, BOOL focus)
{
    WCHAR s[64];
    int button = hover || down ? C_HOVER : C_BUTTON;
    FillRect(dc, &r, g_br[C_BG]);
    if (id == ID_HOTKEY) {
        BOOL wait = g_capture == CAP_HOTKEY;
        RECT key = r;
        key.right = px(76);
        r.left = px(80);
        round_box(dc, r, px(4), button, focus && !wait ? C_ACCENT : C_LINE, C_BG);
        text_in(dc, L"変更", r, g_running ? C_MUTED : C_TEXT, DT_CENTER);
        if (wait) lstrcpyW(s, L"入力待ち");
        else key_name(cfg.hotkey, s, 64);
        round_box(dc, key, px(4), C_FIELD, wait ? C_ACCENT : C_LINE, C_BG);
        text_in(dc, s, key, C_TEXT, DT_CENTER);
        return;
    }
    int i = id - ID_KEY1;
    if (i >= cfg.nkeys) {
        BOOL wait = g_capture == CAP_TARGET;
        round_box(dc, r, px(4), wait ? C_FIELD : button, wait || focus ? C_ACCENT : C_LINE, C_BG);
        text_in(dc, wait ? L"入力待ち" : L"追加", r, C_TEXT, DT_CENTER);
        return;
    }
    round_box(dc, r, px(4), g_running || hover || down ? C_HOVER : C_SEL, g_running ? C_LINE : C_ACCENT, C_BG);
    key_name(cfg.keys[i], s, 64);
    if (!g_running) {
        RECT x = r;
        x.left = x.right - px(16);
        r.left += px(3);
        r.right = x.left;
        text_in(dc, L"×", x, hover || focus ? C_TEXT : C_MUTED, DT_CENTER);
    }
    text_in(dc, s, r, C_TEXT, DT_CENTER);
}

static void paint_button(const DRAWITEMSTRUCT *d)
{
    int id = (int)d->CtlID;
    BOOL on = is_on(id), off = d->itemState & ODS_DISABLED, down = d->itemState & ODS_SELECTED;
    BOOL hover = !off && d->hwndItem == g_hover;
    BOOL focus = (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT);
    SetBkMode(d->hDC, TRANSPARENT);
    SelectObject(d->hDC, g_font);
    if (kind_of(id) == K_KEY) {
        paint_key(d->hDC, d->rcItem, id, down, hover, focus);
        return;
    }
    WCHAR s[64];
    GetWindowTextW(d->hwndItem, s, 64);
    int fill = on ? (off ? C_HOVER : C_SEL) : hover || down ? C_HOVER : C_BUTTON;
    round_box(d->hDC, d->rcItem, px(4), fill, focus || (on && !off) ? C_ACCENT : C_LINE, C_BG);
    text_in(d->hDC, s, d->rcItem, off && !on ? C_MUTED : C_TEXT, DT_CENTER);
}

// 裏で描き終えてから一度に写し、ちらつきを防ぐ
static void draw_button(const DRAWITEMSTRUCT *d)
{
    int w = d->rcItem.right, h = d->rcItem.bottom;
    DRAWITEMSTRUCT m = *d;
    m.hDC = CreateCompatibleDC(d->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(d->hDC, w, h);
    HGDIOBJ oldBmp = SelectObject(m.hDC, bmp), oldFont = GetCurrentObject(m.hDC, OBJ_FONT);
    paint_button(&m);
    BitBlt(d->hDC, 0, 0, w, h, m.hDC, 0, 0, SRCCOPY);
    SelectObject(m.hDC, oldFont);
    SelectObject(m.hDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(m.hDC);
}

// ---- 操作 ----
static void set_hover(HWND h)
{
    if (h == g_hover) return;
    if (g_hover) InvalidateRect(g_hover, NULL, FALSE);
    g_hover = h;
    if (h) { InvalidateRect(h, NULL, FALSE); SetTimer(g_wnd, TIMER_HOVER, 100, NULL); }
    else KillTimer(g_wnd, TIMER_HOVER);
}

static void clicked(int id)
{
    if (g_running) return;
    read_fields();
    end_capture();
    int k = id - ID_KEY1;
    if (id >= ID_LEFT && id <= ID_MIDDLE) cfg.mouse[id - ID_LEFT] = !cfg.mouse[id - ID_LEFT];
    else if (id == ID_HOLD || id == ID_AUTO) cfg.hold = id == ID_HOLD;
    else if (k >= 0 && k < cfg.nkeys) { // 登録済みのキーを押したら外す
        cfg.nkeys--;
        for (; k < cfg.nkeys; k++) cfg.keys[k] = cfg.keys[k + 1];
    } else {
        begin_capture(id == ID_HOTKEY ? CAP_HOTKEY : CAP_TARGET);
        return;
    }
    refresh();
}

static void toggle(void)
{
    if (g_running) stop_run();
    else start_run();
}

static void tray_menu(void)
{
    WCHAR key[64], s[96];
    POINT p;
    HMENU menu = CreatePopupMenu();
    key_name(cfg.hotkey, key, 64);
    swprintf(s, 96, g_running ? L"OFFにする（%ls）" : L"ONにする（%ls）", key);
    AppendMenuW(menu, g_running || has_target() ? MF_STRING : MF_GRAYED, ID_MENU_TOGGLE, s);
    AppendMenuW(menu, MF_STRING, ID_MENU_EXIT, L"終了");
    GetCursorPos(&p);
    SetForegroundWindow(g_wnd); // 外側をクリックしたときにメニューが閉じるように
    int id = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, g_wnd, NULL);
    DestroyMenu(menu);
    if (id == ID_MENU_TOGGLE) toggle();
    else if (id == ID_MENU_EXIT) PostMessageW(g_wnd, WM_CLOSE, 0, 0);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_HOTKEY:
        toggle();
        return 0;
    case WM_SIZE: // 最小化したら通知領域へしまい、戻ったら通知領域から消す
        if (w == SIZE_MINIMIZED) {
            if (!g_tray) g_tray = tray(NIM_ADD);
            if (g_tray) ShowWindow(h, SW_HIDE);
        } else if (g_tray) {
            tray(NIM_DELETE);
            g_tray = FALSE;
        }
        return 0;
    case WM_APP_TRAY:
        if (l == WM_LBUTTONUP) {
            ShowWindow(h, SW_RESTORE);
            SetForegroundWindow(h);
        } else if (l == WM_RBUTTONUP) tray_menu();
        return 0;
    case WM_APP_DONE:
        if (g_running && w == g_generation) stop_run();
        return 0;
    case WM_TIMER:
        if (w == TIMER_HOVER) { // 窓の外へ出たら解除
            POINT p;
            if (GetCursorPos(&p) && WindowFromPoint(p) != g_hover) set_hover(NULL);
        } else update_status();
        return 0;
    case WM_COMMAND:
        if (!l) return 0;
        if (kind_of(LOWORD(w)) == K_EDIT) {
            if (HIWORD(w) == EN_KILLFOCUS && !g_running) read_fields();
            if (HIWORD(w) == EN_KILLFOCUS || HIWORD(w) == EN_SETFOCUS) InvalidateRect(h, NULL, TRUE);
        } else if (LOWORD(w) >= ID_LEFT && (HIWORD(w) == BN_CLICKED || HIWORD(w) == BN_DOUBLECLICKED)) clicked(LOWORD(w));
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) end_capture();
        break;
    case WM_SETCURSOR:
        set_hover(kind_of(GetDlgCtrlID((HWND)w)) >= K_SEG ? (HWND)w : NULL);
        break;
    case WM_ERASEBKGND:
        draw_background((HDC)w);
        return 1;
    case WM_DRAWITEM:
        draw_button((const DRAWITEMSTRUCT *)l);
        return TRUE;
    case WM_CTLCOLORBTN:
        return (LRESULT)g_br[C_BG];
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        int id = GetDlgCtrlID((HWND)l), bg = C_BG, fg = C_TEXT;
        if (id == ID_STATUS || id == ID_SUB) {
            if (g_running) bg = C_ACCENT, fg = C_ON_ACCENT;
            else if (id == ID_SUB) fg = C_MUTED;
        } else if (id == ID_NOTE) fg = C_MUTED;
        else if (id != ID_LABEL) bg = C_FIELD;
        SetBkColor(dc, g_col[bg]);
        SetTextColor(dc, g_col[fg]);
        return (LRESULT)g_br[bg];
    }
    case WM_SETTINGCHANGE:
        if (l && !lstrcmpW((const WCHAR *)l, L"ImmersiveColorSet")) { load_theme(); refresh(); }
        return 0;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)l;
        g_dpi = HIWORD(w);
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        resize_window();
        refresh();
        return 0;
    }
    case WM_ENDSESSION:
        if (!w) return 0;
        // fallthrough
    case WM_CLOSE:
        stop_run();
        read_fields();
        end_capture();
        save_config();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        if (g_tray) tray(NIM_DELETE);
        unregister_hotkey();
        PostQuitMessage(0);
        return 0;
    }
    if (m == g_taskbarCreated && g_tray) tray(NIM_ADD); // エクスプローラーが再起動したら出し直す
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    CreateMutexW(NULL, FALSE, L"Local\\RendaSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(APP_CLASS, NULL);
        if (other) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }

    // 裏に回っても Windows の省電力制御で遅くされないようにする
    PROCESS_POWER_THROTTLING_STATE pt = { PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0 };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);

    QueryPerformanceFrequency(&g_freq);
    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_hookReady = CreateEventW(NULL, FALSE, FALSE, NULL);
    ImmDisableIME(0); // 数字を全角で入れてしまうのを防ぐ
    load_config();

    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = APP_CLASS;
    RegisterClassW(&wc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    g_wnd = CreateWindowExW(WS_EX_COMPOSITED, APP_CLASS, APP_TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, NULL, NULL, inst, NULL);
    if (!g_wnd) return 1;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_wnd, g_taskbarCreated, MSGFLT_ALLOW, NULL); // 管理者で動かしても届くように
    g_dpi = GetDpiForWindow(g_wnd);
    load_theme();
    create_controls(inst);
    layout();
    resize_window();
    write_fields();
    register_hotkey();
    refresh();
    ShowWindow(g_wnd, show);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (g_capture && (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN)) {
            if (!(msg.lParam & (1 << 30))) captured((UINT)msg.wParam);
            continue;
        }
        if (IsDialogMessageW(g_wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

// ==WindhawkMod==
// @id            macos-minimize-animation-fork-upgraded2
// @name          Animations Mod - Upgraded2
// @description   Smooth macOS-style genie, Cloth Ripple, & Origami Fold animations.
// @version       3.7.0
// @author        Yoyomai
// @include       *
// @compilerOptions -ldwmapi -lgdi32
// @license       MIT
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- minimize_anim_style: 3
  $name: Minimize Animation Style
  $description: Choose the visual effect for minimizing a window.
  $options:
    - 0: macOS Genie (Flows down to the taskbar icon)
    - 1: Cloth Ripple (Your original implementation)
    - 2: Wobbly Cloth Ripple (The jiggly/wavy DIB effect)
    - 3: Origami Fold (Clean V-Crease geometric fold)
- restore_anim_style: 3
  $name: Restore Animation Style
  $description: Choose the visual effect for restoring (unminimizing) a window.
  $options:
    - 0: macOS Genie (Flows down to the taskbar icon)
    - 1: Cloth Ripple (Your original implementation)
    - 2: Wobbly Cloth Ripple (The jiggly/wavy DIB effect)
    - 3: Origami Fold (Clean V-Crease geometric fold)
- duration_ms: 450
  $name: Minimize Animation Duration (ms)
  $description: How long the minimize animation lasts. Clamped to 50-2000.
- restore_duration_ms: 450
  $name: Restore Animation Duration (ms)
  $description: How long the restore (unminimize) animation lasts. Clamped to 50-2000.
- open_animation: true
  $name: Animate window restore (open)
  $description: Play the reverse animation when a window is restored from the taskbar.
- launch_animation: false
  $name: Animate app launch (experimental)
  $description: >-
    Play the animation when an application window first opens.
- multi_monitor: false
  $name: Multi-monitor support (experimental)
  $description: >-
    Play the animation on the monitor the window is on.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <dwmapi.h>
#include <math.h>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <algorithm>

typedef LRESULT (WINAPI *DefWindowProcW_t)(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
DefWindowProcW_t DefWindowProcW_Original;

typedef BOOL (WINAPI *ShowWindow_t)(HWND hWnd, int nCmdShow);
ShowWindow_t ShowWindow_Original;

typedef BOOL (WINAPI *ShowWindowAsync_t)(HWND hWnd, int nCmdShow);
ShowWindowAsync_t ShowWindowAsync_Original;

typedef BOOL (WINAPI *SetWindowPlacement_t)(HWND hWnd, const WINDOWPLACEMENT* lpwndpl);
SetWindowPlacement_t SetWindowPlacement_Original;

typedef BOOL (WINAPI *CloseWindow_t)(HWND hWnd);
CloseWindow_t CloseWindow_Original;

typedef BOOL (WINAPI *SetWindowPos_t)(HWND hWnd, HWND hWndInsertAfter, int X, int Y,
                                      int cx, int cy, UINT uFlags);
SetWindowPos_t SetWindowPos_Original;

struct MacGenieAnimData {
    HWND hRealWnd;
    HBITMAP hBitmap;      
    RECT targetRect;      
    RECT monRect;         
    int width;
    int height;
    int targetDockX;      
    BOOL isRising;        
    LONG_PTR originalExStyle;
    BOOL hiddenByCloak;   
    HANDLE hFirstFrameShown; 
};

struct MacGenieLaunchData {
    HWND     hWnd;
    LONG_PTR originalExStyle;
};

// --- THE VAULTS ---
std::unordered_map<HWND, HBITMAP> g_SnapshotCache;
std::unordered_map<HWND, int> g_IconPositions; 
std::unordered_set<HWND> g_LaunchSeen;        
std::unordered_set<HWND> g_AnimActive;        
std::mutex g_CacheMutex;

// --- SETTINGS ---
std::atomic<int> g_minimizeAnimStyle{3}; 
std::atomic<int> g_restoreAnimStyle{3}; 
std::atomic<int> g_durationMs{450};
std::atomic<int> g_restoreDurationMs{450};
std::atomic<bool> g_openAnimation{true};
std::atomic<bool> g_launchAnimation{false};
std::atomic<bool> g_multiMonitor{false};

std::atomic<bool> g_unloading{false};
std::atomic<int>  g_workerCount{0};

void MacGenieLoadSettings() {
    int min_style = Wh_GetIntSetting(L"minimize_anim_style");
    g_minimizeAnimStyle.store(min_style, std::memory_order_relaxed);
    
    int res_style = Wh_GetIntSetting(L"restore_anim_style");
    g_restoreAnimStyle.store(res_style, std::memory_order_relaxed);
    
    int ms = Wh_GetIntSetting(L"duration_ms");
    if (ms < 50) ms = 50;
    if (ms > 2000) ms = 2000;
    g_durationMs.store(ms, std::memory_order_relaxed);

    int r_ms = Wh_GetIntSetting(L"restore_duration_ms");
    if (r_ms < 50) r_ms = 50;
    if (r_ms > 2000) r_ms = 2000;
    g_restoreDurationMs.store(r_ms, std::memory_order_relaxed);

    g_openAnimation.store(Wh_GetIntSetting(L"open_animation") != 0, std::memory_order_relaxed);
    g_launchAnimation.store(Wh_GetIntSetting(L"launch_animation") != 0, std::memory_order_relaxed);
    g_multiMonitor.store(Wh_GetIntSetting(L"multi_monitor") != 0, std::memory_order_relaxed);
}

void MacGenieSetDwmTransitions(HWND hWnd, BOOL enable) {
    BOOL disable = !enable;
    DwmSetWindowAttribute(hWnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
}

void MacGenieSetCloak(HWND hWnd, BOOL cloak) {
    DwmSetWindowAttribute(hWnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
}

static void MacGenieUndoRisingHide(HWND hWnd, LONG_PTR originalExStyle, BOOL cloakHidden) {
    if (cloakHidden) {
        MacGenieSetCloak(hWnd, FALSE);
    } else {
        SetLayeredWindowAttributes(hWnd, 0, 255, LWA_ALPHA);
        if (!(originalExStyle & WS_EX_LAYERED)) {
            SetWindowLongPtrW(hWnd, GWL_EXSTYLE, originalExStyle);
        }
    }
    MacGenieSetDwmTransitions(hWnd, TRUE);
}

static bool MacGenieShouldAnimate(HWND hWnd) {
    if (!hWnd) return false;
    LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
    if (style & WS_CHILD) return false;

    RECT r;
    if (IsIconic(hWnd)) {
        WINDOWPLACEMENT wp;
        wp.length = sizeof(wp);
        if (!GetWindowPlacement(hWnd, &wp)) return false;
        r = wp.rcNormalPosition;
    } else if (!GetWindowRect(hWnd, &r)) {
        return false;
    }
    if ((r.right - r.left) < 40 || (r.bottom - r.top) < 40) return false;
    return true;
}

static bool MacGenieIsLaunchWindow(HWND hWnd) {
    if (!hWnd) return false;
    if (GetAncestor(hWnd, GA_ROOT) != hWnd) return false;
    LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
    if (!(style & WS_CAPTION)) return false;
    LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return false;
    return MacGenieShouldAnimate(hWnd); 
}

float EaseInOutCubic(float t) {
    return t < 0.5f ? 4.0f * t * t * t : 1.0f - pow(-2.0f * t + 2.0f, 3.0f) / 2.0f;
}

// -------------------------------------------------------------------------
// ENGINE 3: Origami Fold (Inverse-Mapped V-Crease)
// -------------------------------------------------------------------------
DWORD WINAPI OrigamiFoldAnimThread(LPVOID lpParam) {
    MacGenieAnimData* data = (MacGenieAnimData*)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const int W = data->width;
    const int H = data->height;
    
    int boundLeft = data->monRect.left;
    int boundTop = data->monRect.top;
    int boundW = data->monRect.right - data->monRect.left;
    int boundH = data->monRect.bottom - data->monRect.top;

    HWND hGhost = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        L"STATIC", NULL, WS_POPUP,
        boundLeft, boundTop, boundW, boundH, 
        NULL, NULL, NULL, NULL
    );

    HDC hScreenDC = GetDC(NULL);
    HDC hSrcDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrc = (HBITMAP)SelectObject(hSrcDC, data->hBitmap);

    // Grab pristine DIB source
    BITMAPINFO sbmi = {0};
    sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    sbmi.bmiHeader.biWidth = W;
    sbmi.bmiHeader.biHeight = -H; 
    sbmi.bmiHeader.biPlanes = 1;
    sbmi.bmiHeader.biBitCount = 32;
    sbmi.bmiHeader.biCompression = BI_RGB;
    BYTE* srcBits = NULL;
    HBITMAP hSrcDib = CreateDIBSection(hScreenDC, &sbmi, DIB_RGB_COLORS, (void**)&srcBits, NULL, 0);
    HDC hSrcDibDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrcDib = (HBITMAP)SelectObject(hSrcDibDC, hSrcDib);
    BitBlt(hSrcDibDC, 0, 0, W, H, hSrcDC, 0, 0, SRCCOPY);
    GdiFlush();
    const int srcStride = W * 4;

    // Create DIB canvas
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = boundW;
    bmi.bmiHeader.biHeight = -boundH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    BYTE* pBits = NULL;
    HBITMAP hCanvas = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, (void**)&pBits, NULL, 0);
    HDC hCanvasDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldCanvas = (HBITMAP)SelectObject(hCanvasDC, hCanvas);
    const int canvasStride = boundW * 4;
    const size_t canvasBytes = (size_t)boundW * 4 * boundH;

    const double totalMs = data->isRising ? 
        (double)g_restoreDurationMs.load(std::memory_order_relaxed) : 
        (double)g_durationMs.load(std::memory_order_relaxed);

    LARGE_INTEGER qpcFreq, qpcStart, qpcNow;
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    BOOL firstFrame = TRUE;
    const float PI = 3.14159265f;
    const float origCenterX = (float)data->targetRect.left + (W / 2.0f);
    const float origTop = (float)data->targetRect.top;
    const float dockXf = (float)data->targetDockX;
    const float dockYf = (float)data->monRect.bottom;

    for (;;) {
        QueryPerformanceCounter(&qpcNow);
        double elapsedMs = (qpcNow.QuadPart - qpcStart.QuadPart) * 1000.0 / qpcFreq.QuadPart;
        BOOL lastFrame = (elapsedMs >= totalMs);
        float progress = lastFrame ? 1.0f : (float)(elapsedMs / totalMs);
        float tt = data->isRising ? (1.0f - progress) : progress;

        float fade = 1.0f;
        if (tt > 0.85f) fade = (1.0f - tt) / 0.15f;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;

        memset(pBits, 0, canvasBytes);

        float e = EaseInOutCubic(tt);
        
        // Squeeze width faster than linear motion to emulate a real fold
        float widthScale = 1.0f - powf(e, 0.7f);
        float curW = (float)W * widthScale;
        if (curW < 2.0f) curW = 2.0f;

        float XC = origCenterX + (dockXf - origCenterX) * e;
        float XL = XC - curW * 0.5f;
        float XR = XC + curW * 0.5f;

        float YTop = origTop + (dockYf - origTop) * e;
        float YBot = YTop + ((float)H * (1.0f - e));
        float curH = YBot - YTop;
        if (curH < 1.0f) curH = 1.0f;

        // V-crease depth peaks at mid animation
        float dip = (float)H * 0.35f * sinf(e * PI);
        
        // Dynamic cinematic shading
        float leftShadow = 1.0f - 0.1f * sinf(e * PI);
        float rightShadow = 1.0f - 0.45f * sinf(e * PI);

        int drawMinX = (int)XL - boundLeft - 1;
        int drawMaxX = (int)XR - boundLeft + 1;
        int drawMinY = (int)YTop - boundTop - 1;
        int drawMaxY = (int)(YBot + dip) - boundTop + 1;

        if (drawMinX < 0) drawMinX = 0;
        if (drawMaxX > boundW) drawMaxX = boundW;
        if (drawMinY < 0) drawMinY = 0;
        if (drawMaxY > boundH) drawMaxY = boundH;

        float invLeftW = 1.0f / ((XC - XL) > 0.1f ? (XC - XL) : 0.1f);
        float invRightW = 1.0f / ((XR - XC) > 0.1f ? (XR - XC) : 0.1f);
        float invCurH = 1.0f / curH;

        for (int yC = drawMinY; yC < drawMaxY; ++yC) {
            float screenY = (float)(yC + boundTop);
            BYTE* dstRowPtr = pBits + (size_t)yC * canvasStride;

            for (int xC = drawMinX; xC < drawMaxX; ++xC) {
                float screenX = (float)(xC + boundLeft);
                
                float u = -1.0f;
                float v = -1.0f;
                float currentDip = 0.0f;
                float shadow = 1.0f;

                if (screenX >= XL && screenX < XC) {
                    float localU = (screenX - XL) * invLeftW; 
                    u = localU * 0.5f;
                    currentDip = dip * localU;
                    v = (screenY - YTop - currentDip) * invCurH;
                    shadow = leftShadow;
                } else if (screenX >= XC && screenX <= XR) {
                    float localU = (screenX - XC) * invRightW; 
                    u = 0.5f + localU * 0.5f;
                    currentDip = dip * (1.0f - localU);
                    v = (screenY - YTop - currentDip) * invCurH;
                    shadow = rightShadow;
                }

                if (u >= 0.0f && u < 1.0f && v >= 0.0f && v < 1.0f) {
                    int srcX = (int)(u * (float)W);
                    int srcY = (int)(v * (float)H);
                    
                    if (srcX >= 0 && srcX < W && srcY >= 0 && srcY < H) {
                        const BYTE* sp = srcBits + (size_t)srcY * srcStride + (size_t)srcX * 4;
                        BYTE* dp = dstRowPtr + (size_t)xC * 4;

                        dp[0] = (BYTE)(sp[0] * shadow);
                        dp[1] = (BYTE)(sp[1] * shadow);
                        dp[2] = (BYTE)(sp[2] * shadow);
                        dp[3] = 255;
                    }
                }
            }
        }

        POINT ptDst = { boundLeft, boundTop };
        SIZE  sz    = { boundW, boundH };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, (BYTE)(255.0f * fade), AC_SRC_ALPHA };
        
        UpdateLayeredWindow(hGhost, hScreenDC, &ptDst, &sz, hCanvasDC, &ptSrc, 0, &bf, ULW_ALPHA);

        if (firstFrame) ShowWindow(hGhost, SW_SHOWNOACTIVATE);
        if (lastFrame || g_unloading.load(std::memory_order_relaxed)) break;
        DwmFlush();

        if (firstFrame) {
            firstFrame = FALSE;
            if (data->hFirstFrameShown) SetEvent(data->hFirstFrameShown);
        }
    }

    if (data->isRising) {
        if (data->hiddenByCloak) {
            MacGenieSetCloak(data->hRealWnd, FALSE);
        } else {
            SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
            if (!(data->originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
            }
        }
    }
    MacGenieSetDwmTransitions(data->hRealWnd, TRUE);

    SelectObject(hCanvasDC, hOldCanvas);
    SelectObject(hSrcDibDC, hOldSrcDib);
    SelectObject(hSrcDC, hOldSrc);
    DeleteObject(hCanvas);
    DeleteObject(hSrcDib);
    DeleteObject(data->hBitmap);
    DeleteDC(hCanvasDC);
    DeleteDC(hSrcDibDC);
    DeleteDC(hSrcDC);
    ReleaseDC(NULL, hScreenDC);
    DestroyWindow(hGhost);

    if (data->hFirstFrameShown) {
        SetEvent(data->hFirstFrameShown);
        CloseHandle(data->hFirstFrameShown);
    }
    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_AnimActive.erase(data->hRealWnd);
    }
    delete data;
    g_workerCount.fetch_sub(1, std::memory_order_release);
    return 0;
}

// -------------------------------------------------------------------------
// ENGINE 0: True Genie Animation (Pixel-Perfect DIB Warp)
// -------------------------------------------------------------------------
DWORD WINAPI MacGenieAnimThread(LPVOID lpParam) {
    MacGenieAnimData* data = (MacGenieAnimData*)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const int W = data->width;
    const int H = data->height;
    const RECT mon = data->monRect;

    const int origLeft = data->targetRect.left;
    const int origTop  = data->targetRect.top;
    const float origCenterX = (float)origLeft + W * 0.5f;

    int dockX = data->targetDockX;
    if (dockX < mon.left) dockX = mon.left;
    if (dockX > mon.right) dockX = mon.right;
    const float dockXf = (float)dockX;
    const float dockY  = (float)mon.bottom;
    float neckW = W * 0.03f;
    if (neckW < 12.0f) neckW = 12.0f;
    if (neckW > 60.0f) neckW = 60.0f;

    int boundLeft   = (origLeft < dockX ? origLeft : dockX) - W / 2;
    int boundRight  = ((origLeft + W) > dockX ? (origLeft + W) : dockX) + W / 2;
    int boundTop    = origTop;
    int boundBottom = mon.bottom;
    if (boundLeft < mon.left) boundLeft = mon.left;
    if (boundRight > mon.right) boundRight = mon.right;
    if (boundTop < mon.top) boundTop = mon.top;
    int boundW = boundRight - boundLeft;
    int boundH = boundBottom - boundTop;
    if (boundW < 1) boundW = 1;
    if (boundH < 1) boundH = 1;

    HWND hGhost = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        L"STATIC", NULL, WS_POPUP,
        boundLeft, boundTop, boundW, boundH,
        NULL, NULL, NULL, NULL);

    HDC hScreenDC = GetDC(NULL);
    HDC hSrcDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrc = (HBITMAP)SelectObject(hSrcDC, data->hBitmap);

    BITMAPINFO sbmi;
    ZeroMemory(&sbmi, sizeof(sbmi));
    sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    sbmi.bmiHeader.biWidth = W;
    sbmi.bmiHeader.biHeight = -H; 
    sbmi.bmiHeader.biPlanes = 1;
    sbmi.bmiHeader.biBitCount = 32;
    sbmi.bmiHeader.biCompression = BI_RGB;
    BYTE* srcBits = NULL;
    HBITMAP hSrcDib = CreateDIBSection(hScreenDC, &sbmi, DIB_RGB_COLORS, (void**)&srcBits, NULL, 0);
    HDC hSrcDibDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrcDib = (HBITMAP)SelectObject(hSrcDibDC, hSrcDib);
    BitBlt(hSrcDibDC, 0, 0, W, H, hSrcDC, 0, 0, SRCCOPY);
    GdiFlush();
    const int srcStride = W * 4;

    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = boundW;
    bmi.bmiHeader.biHeight = -boundH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    BYTE* pBits = NULL;
    HBITMAP hCanvas = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, (void**)&pBits, NULL, 0);
    HDC hCanvasDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldCanvas = (HBITMAP)SelectObject(hCanvasDC, hCanvas);
    const int canvasStride = boundW * 4;

    const float SPREAD = 0.65f;
    const size_t canvasBytes = (size_t)boundW * 4 * boundH;
    
    const double totalMs = data->isRising ? 
        (double)g_restoreDurationMs.load(std::memory_order_relaxed) : 
        (double)g_durationMs.load(std::memory_order_relaxed);

    auto morphAt = [&](float v, float tt) -> float {
        float m = tt * (1.0f + SPREAD) - (1.0f - v) * SPREAD;
        if (m < 0.0f) m = 0.0f;
        if (m > 1.0f) m = 1.0f;
        return m * m * (3.0f - 2.0f * m);
    };

    float* yb = new float[H + 1];

    LARGE_INTEGER qpcFreq, qpcStart, qpcNow;
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    BOOL firstFrame = TRUE;
    for (;;) {
        QueryPerformanceCounter(&qpcNow);
        double elapsedMs = (qpcNow.QuadPart - qpcStart.QuadPart) * 1000.0 / qpcFreq.QuadPart;
        BOOL lastFrame = (elapsedMs >= totalMs);
        float progress = lastFrame ? 1.0f : (float)(elapsedMs / totalMs);

        float tt = data->isRising ? (1.0f - progress) : progress;
        float fade = 1.0f;
        if (tt > 0.8f) fade = (1.0f - tt) / 0.2f;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;

        memset(pBits, 0, canvasBytes);

        for (int k = 0; k <= H; ++k) {
            float v = (float)k / (float)H;
            float e = morphAt(v, tt);
            float idY = (float)origTop + (float)H * v;
            yb[k] = idY + (dockY - idY) * e;
        }

        int kSeg = 0;
        for (int yC = 0; yC < boundH; ++yC) {
            float screenY = (float)(yC + boundTop) + 0.5f;
            if (screenY < yb[0] || screenY >= yb[H]) continue;

            while (kSeg < H - 1 && yb[kSeg + 1] <= screenY) kSeg++;
            float segH = yb[kSeg + 1] - yb[kSeg];
            float frac = segH > 1e-4f ? (screenY - yb[kSeg]) / segH : 0.0f;
            float v = ((float)kSeg + frac) / (float)H;

            float em = morphAt(v, tt);
            float width = (float)W + (neckW - (float)W) * em;
            if (width < 1.0f) width = 1.0f;
            float cx = origCenterX + (dockXf - origCenterX) * em;
            float leftCanvas = (cx - width * 0.5f) - (float)boundLeft;

            int srcRow = (int)(v * (float)H);
            if (srcRow < 0) srcRow = 0;
            if (srcRow > H - 1) srcRow = H - 1;
            const BYTE* srcRowPtr = srcBits + (size_t)srcRow * srcStride;
            BYTE* dstRowPtr = pBits + (size_t)yC * canvasStride;

            int xStart = (int)leftCanvas;
            int xEnd   = (int)(leftCanvas + width) + 1;
            if (xStart < 0) xStart = 0;
            if (xEnd > boundW) xEnd = boundW;

            float invW = 1.0f / width;
            for (int xC = xStart; xC < xEnd; ++xC) {
                float u = ((float)xC + 0.5f - leftCanvas) * invW;
                if (u < 0.0f || u >= 1.0f) continue;
                int srcX = (int)(u * (float)W);
                if (srcX < 0) srcX = 0;
                if (srcX > W - 1) srcX = W - 1;
                const BYTE* sp = srcRowPtr + (size_t)srcX * 4;
                BYTE* dp = dstRowPtr + (size_t)xC * 4;
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255; 
            }
        }

        POINT ptDst = { boundLeft, boundTop };
        SIZE  sz    = { boundW, boundH };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf;
        bf.BlendOp = AC_SRC_OVER;
        bf.BlendFlags = 0;
        bf.SourceConstantAlpha = (BYTE)(255.0f * fade);
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(hGhost, hScreenDC, &ptDst, &sz, hCanvasDC, &ptSrc, 0, &bf, ULW_ALPHA);

        if (firstFrame) {
            ShowWindow(hGhost, SW_SHOWNOACTIVATE);
        }

        if (lastFrame) break;
        if (g_unloading.load(std::memory_order_relaxed)) break;

        DwmFlush();

        if (firstFrame) {
            firstFrame = FALSE;
            if (data->hFirstFrameShown) SetEvent(data->hFirstFrameShown);
        }
    }

    if (data->isRising) {
        if (data->hiddenByCloak) {
            MacGenieSetCloak(data->hRealWnd, FALSE);
        } else {
            SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
            if (!(data->originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
            }
        }
    }

    MacGenieSetDwmTransitions(data->hRealWnd, TRUE);

    delete[] yb;
    SelectObject(hCanvasDC, hOldCanvas);
    SelectObject(hSrcDibDC, hOldSrcDib);
    SelectObject(hSrcDC, hOldSrc);
    DeleteObject(hCanvas);
    DeleteObject(hSrcDib);
    DeleteObject(data->hBitmap);
    DeleteDC(hCanvasDC);
    DeleteDC(hSrcDibDC);
    DeleteDC(hSrcDC);
    ReleaseDC(NULL, hScreenDC);
    DestroyWindow(hGhost);

    if (data->hFirstFrameShown) {
        SetEvent(data->hFirstFrameShown);
        CloseHandle(data->hFirstFrameShown);
    }

    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_AnimActive.erase(data->hRealWnd);
    }
    delete data;
    g_workerCount.fetch_sub(1, std::memory_order_release);
    return 0;
}

// -------------------------------------------------------------------------
// ENGINE 1: Cloth Ripple (Original GDI Implementation)
// -------------------------------------------------------------------------
DWORD WINAPI OriginalClothRippleAnimThread(LPVOID lpParam) {
    MacGenieAnimData* data = (MacGenieAnimData*)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const int W = data->width;
    const int H = data->height;
    const int origLeft = data->targetRect.left;
    const int origTop  = data->targetRect.top;
    const int origCenterX = origLeft + (W / 2);

    int monLeft = data->monRect.left;
    int monTop = data->monRect.top;
    int monW = data->monRect.right - data->monRect.left;
    int monH = data->monRect.bottom - data->monRect.top;

    HWND hGhost = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        L"STATIC", NULL, WS_POPUP,
        monLeft, monTop, monW, monH, 
        NULL, NULL, NULL, NULL
    );

    HDC hScreenDC = GetDC(NULL);
    HDC hOrigDC = CreateCompatibleDC(hScreenDC);
    HDC hScaledDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hScaledBitmap = CreateCompatibleBitmap(hScreenDC, monW, monH);

    HBITMAP hOldOrig = (HBITMAP)SelectObject(hOrigDC, data->hBitmap);
    HBITMAP hOldScaled = (HBITMAP)SelectObject(hScaledDC, hScaledBitmap);

    COLORREF colorKey = RGB(255, 0, 255); 
    HBRUSH bgBrush = CreateSolidBrush(colorKey);

    const double totalMs = data->isRising ? 
        (double)g_restoreDurationMs.load(std::memory_order_relaxed) : 
        (double)g_durationMs.load(std::memory_order_relaxed);

    LARGE_INTEGER qpcFreq, qpcStart, qpcNow;
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    BOOL firstFrame = TRUE;
    RECT lastClearRect = {0, 0, monW, monH}; 

    for (;;) {
        QueryPerformanceCounter(&qpcNow);
        double elapsedMs = (qpcNow.QuadPart - qpcStart.QuadPart) * 1000.0 / qpcFreq.QuadPart;
        BOOL lastFrame = (elapsedMs >= totalMs);
        float progress = lastFrame ? 1.0f : (float)(elapsedMs / totalMs);

        float tt = data->isRising ? (1.0f - progress) : progress;

        float alphaFloat = 1.0f;
        if (tt > 0.8f) alphaFloat = 1.0f - ((tt - 0.8f) / 0.2f);
        if (alphaFloat < 0.0f) alphaFloat = 0.0f;
        BYTE alpha = (BYTE)(255 * alphaFloat);

        POINT ptDst = { 0, 0 };
        SIZE sz = { monW, monH };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, alpha, 0 };

        FillRect(hScaledDC, &lastClearRect, bgBrush);
        SetStretchBltMode(hScaledDC, COLORONCOLOR);

        float easeBox = EaseInOutCubic(tt);
        int topY = origTop + (int)((H / 2.0f) * easeBox);
        int bottomY = (origTop + H) - (int)((H / 2.0f) * easeBox);
        
        if (topY > bottomY) { int temp = topY; topY = bottomY; bottomY = temp; }
        int curH = std::max(1, bottomY - topY);

        int NUM_SLICES = std::max(2, std::min(curH, 200));
        int minDrawX = 999999, maxDrawX = -999999;

        for (int i = 0; i < NUM_SLICES; i++) {
            float v = (float)i / (float)(NUM_SLICES - 1);
            
            float distFromCenter = fabsf(v - 0.5f) * 2.0f;
            float pull = pow(tt, 1.0f + distFromCenter * 1.5f);
            float wave = sin(v * 3.14159f * 6.0f - tt * 12.0f);
            float rippleAmplitude = 0.04f * W * sin(tt * 3.14159f) * (1.0f - distFromCenter * 0.5f); 
            float rippleOffset = wave * rippleAmplitude;

            float sliceWidth = W * (1.0f - pull) + rippleOffset;
            if (sliceWidth < 2.0f) sliceWidth = 2.0f;
            
            int destY = topY + (int)(v * curH);
            int nextDestY = topY + (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * curH);
            int destH = std::max(1, nextDestY - destY);

            int destX = origCenterX - (int)(sliceWidth / 2.0f);

            int srcY = (int)(v * H);
            int nextSrcY = (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * H);
            int srcH = std::max(1, nextSrcY - srcY);

            StretchBlt(hScaledDC, destX - monLeft, destY - monTop, (int)sliceWidth, destH, hOrigDC, 0, srcY, W, srcH, SRCCOPY);

            if (destX < minDrawX) minDrawX = destX;
            if (destX + (int)sliceWidth > maxDrawX) maxDrawX = destX + (int)sliceWidth;
        }
        
        ptDst = { minDrawX, topY };
        sz = { maxDrawX - minDrawX, curH };
        ptSrc = { minDrawX - monLeft, topY - monTop };
        
        lastClearRect = { minDrawX - monLeft, topY - monTop, maxDrawX - monLeft, topY - monTop + curH };
        lastClearRect.left = std::max(0, (int)lastClearRect.left - 2);
        lastClearRect.top = std::max(0, (int)lastClearRect.top - 2);
        lastClearRect.right = std::min(monW, (int)lastClearRect.right + 2);
        lastClearRect.bottom = std::min(monH, (int)lastClearRect.bottom + 2);

        UpdateLayeredWindow(hGhost, NULL, &ptDst, &sz, hScaledDC, &ptSrc, colorKey, &bf, ULW_COLORKEY | ULW_ALPHA);

        if (firstFrame) {
            ShowWindow(hGhost, SW_SHOWNOACTIVATE);
        }

        if (lastFrame) break;
        if (g_unloading.load(std::memory_order_relaxed)) break;

        DwmFlush(); 

        if (firstFrame) {
            firstFrame = FALSE;
            if (data->hFirstFrameShown) SetEvent(data->hFirstFrameShown);
        }
    }

    if (data->isRising) {
        if (data->hiddenByCloak) {
            MacGenieSetCloak(data->hRealWnd, FALSE);
        } else {
            SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
            if (!(data->originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
            }
        }
    }

    MacGenieSetDwmTransitions(data->hRealWnd, TRUE);

    DeleteObject(bgBrush);
    SelectObject(hScaledDC, hOldScaled);
    SelectObject(hOrigDC, hOldOrig);
    DeleteObject(hScaledBitmap);
    DeleteObject(data->hBitmap);
    DeleteDC(hScaledDC);
    DeleteDC(hOrigDC);
    ReleaseDC(NULL, hScreenDC);
    DestroyWindow(hGhost);

    if (data->hFirstFrameShown) {
        SetEvent(data->hFirstFrameShown);
        CloseHandle(data->hFirstFrameShown);
    }

    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_AnimActive.erase(data->hRealWnd);
    }
    delete data;
    g_workerCount.fetch_sub(1, std::memory_order_release);
    return 0;
}


// -------------------------------------------------------------------------
// ENGINE 2: Wobbly Jiggly Cloth (DIB-based w/ Lighting)
// -------------------------------------------------------------------------
DWORD WINAPI WobblyClothAnimThread(LPVOID lpParam) {
    MacGenieAnimData* data = (MacGenieAnimData*)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    const int W = data->width;
    const int H = data->height;
    
    int boundLeft = data->monRect.left;
    int boundTop = data->monRect.top;
    int boundW = data->monRect.right - data->monRect.left;
    int boundH = data->monRect.bottom - data->monRect.top;

    HWND hGhost = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        L"STATIC", NULL, WS_POPUP,
        boundLeft, boundTop, boundW, boundH, 
        NULL, NULL, NULL, NULL
    );

    HDC hScreenDC = GetDC(NULL);
    HDC hSrcDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrc = (HBITMAP)SelectObject(hSrcDC, data->hBitmap);

    BITMAPINFO sbmi = {0};
    sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    sbmi.bmiHeader.biWidth = W;
    sbmi.bmiHeader.biHeight = -H; 
    sbmi.bmiHeader.biPlanes = 1;
    sbmi.bmiHeader.biBitCount = 32;
    sbmi.bmiHeader.biCompression = BI_RGB;
    BYTE* srcBits = NULL;
    HBITMAP hSrcDib = CreateDIBSection(hScreenDC, &sbmi, DIB_RGB_COLORS, (void**)&srcBits, NULL, 0);
    HDC hSrcDibDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldSrcDib = (HBITMAP)SelectObject(hSrcDibDC, hSrcDib);
    BitBlt(hSrcDibDC, 0, 0, W, H, hSrcDC, 0, 0, SRCCOPY);
    GdiFlush();
    const int srcStride = W * 4;

    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = boundW;
    bmi.bmiHeader.biHeight = -boundH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    BYTE* pBits = NULL;
    HBITMAP hCanvas = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, (void**)&pBits, NULL, 0);
    HDC hCanvasDC = CreateCompatibleDC(hScreenDC);
    HBITMAP hOldCanvas = (HBITMAP)SelectObject(hCanvasDC, hCanvas);
    const int canvasStride = boundW * 4;
    const size_t canvasBytes = (size_t)boundW * 4 * boundH;

    const double totalMs = data->isRising ? 
        (double)g_restoreDurationMs.load(std::memory_order_relaxed) : 
        (double)g_durationMs.load(std::memory_order_relaxed);

    LARGE_INTEGER qpcFreq, qpcStart, qpcNow;
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    BOOL firstFrame = TRUE;
    const float PI = 3.14159265f;
    const float folds = 1.5f; 
    const int origCenterX = data->targetRect.left + (W / 2) - boundLeft;

    for (;;) {
        QueryPerformanceCounter(&qpcNow);
        double elapsedMs = (qpcNow.QuadPart - qpcStart.QuadPart) * 1000.0 / qpcFreq.QuadPart;
        BOOL lastFrame = (elapsedMs >= totalMs);
        float progress = lastFrame ? 1.0f : (float)(elapsedMs / totalMs);
        float tt = data->isRising ? (1.0f - progress) : progress;

        float fade = 1.0f;
        if (tt > 0.7f) fade = (1.0f - tt) / 0.3f;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;

        memset(pBits, 0, canvasBytes);

        float easeBox = EaseInOutCubic(tt);
        float amplitude = sin(tt * PI) * 0.1f * W;
        float phase = tt * PI * 2.0f; 
        
        int topY = data->targetRect.top - boundTop + (int)((H / 2.0f) * easeBox);
        int bottomY = (data->targetRect.top - boundTop + H) - (int)((H / 2.0f) * easeBox);
        if (topY > bottomY) std::swap(topY, bottomY);
        int curH = std::max(1, bottomY - topY);

        for (int yC = topY; yC < bottomY; ++yC) {
            if (yC < 0 || yC >= boundH) continue;
            float v = (float)(yC - topY) / (float)curH; 
            
            float slope = cos(v * PI * folds - phase);
            float shadowIntensity = 0.3f * sin(tt * PI);
            float lightMult = 1.0f + (slope * shadowIntensity);

            float distFromCenter = fabsf(v - 0.5f) * 2.0f;
            float pull = pow(tt, 1.0f + distFromCenter * 1.5f);
            float sliceWidth = W * (1.0f - pull);
            if (sliceWidth < 2.0f) sliceWidth = 2.0f;

            float waveOffset = sin(v * PI * folds - phase) * amplitude * (1.0f - distFromCenter * 0.5f);
            int destLeft = origCenterX - (int)(sliceWidth / 2.0f) + (int)waveOffset;
            int destRight = destLeft + (int)sliceWidth;

            int srcRow = (int)(v * (float)H);
            if (srcRow < 0) srcRow = 0;
            if (srcRow >= H) srcRow = H - 1;
            const BYTE* srcRowPtr = srcBits + (size_t)srcRow * srcStride;
            BYTE* dstRowPtr = pBits + (size_t)yC * canvasStride;

            float invW = (float)W / sliceWidth;

            for (int xC = std::max(0, destLeft); xC < std::min(boundW, destRight); ++xC) {
                float u = (float)(xC - destLeft) * invW;
                int srcX = (int)u;
                if (srcX < 0) srcX = 0;
                if (srcX >= W) srcX = W - 1;

                const BYTE* sp = srcRowPtr + (size_t)srcX * 4;
                BYTE* dp = dstRowPtr + (size_t)xC * 4;

                int b = (int)(sp[0] * lightMult);
                int g = (int)(sp[1] * lightMult);
                int r = (int)(sp[2] * lightMult);

                dp[0] = (BYTE)std::min(255, std::max(0, b));
                dp[1] = (BYTE)std::min(255, std::max(0, g));
                dp[2] = (BYTE)std::min(255, std::max(0, r));
                dp[3] = 255; 
            }
        }

        POINT ptDst = { boundLeft, boundTop };
        SIZE  sz    = { boundW, boundH };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, (BYTE)(255.0f * fade), AC_SRC_ALPHA };
        
        UpdateLayeredWindow(hGhost, hScreenDC, &ptDst, &sz, hCanvasDC, &ptSrc, 0, &bf, ULW_ALPHA);

        if (firstFrame) ShowWindow(hGhost, SW_SHOWNOACTIVATE);
        if (lastFrame || g_unloading.load(std::memory_order_relaxed)) break;
        DwmFlush();

        if (firstFrame) {
            firstFrame = FALSE;
            if (data->hFirstFrameShown) SetEvent(data->hFirstFrameShown);
        }
    }

    if (data->isRising) {
        if (data->hiddenByCloak) {
            MacGenieSetCloak(data->hRealWnd, FALSE);
        } else {
            SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
            if (!(data->originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
            }
        }
    }
    MacGenieSetDwmTransitions(data->hRealWnd, TRUE);

    SelectObject(hCanvasDC, hOldCanvas);
    SelectObject(hSrcDibDC, hOldSrcDib);
    SelectObject(hSrcDC, hOldSrc);
    DeleteObject(hCanvas);
    DeleteObject(hSrcDib);
    DeleteObject(data->hBitmap);
    DeleteDC(hCanvasDC);
    DeleteDC(hSrcDibDC);
    DeleteDC(hSrcDC);
    ReleaseDC(NULL, hScreenDC);
    DestroyWindow(hGhost);

    if (data->hFirstFrameShown) {
        SetEvent(data->hFirstFrameShown);
        CloseHandle(data->hFirstFrameShown);
    }
    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_AnimActive.erase(data->hRealWnd);
    }
    delete data;
    g_workerCount.fetch_sub(1, std::memory_order_release);
    return 0;
}

// -------------------------------------------------------------------------
// Core Setup Engine & Smart Tracking Logic
// -------------------------------------------------------------------------
void StartMacGenieAnim(HWND hWnd, BOOL rising, LONG_PTR originalExStyle, BOOL cloakHidden = FALSE) {
    RECT rect;
    GetWindowRect(hWnd, &rect);
    int w = rect.right - rect.left;
    int h = rect.bottom - rect.top;

    if (w <= 0 || h <= 0) {
        if (rising) MacGenieUndoRisingHide(hWnd, originalExStyle, cloakHidden);
        return;
    }

    bool blocked = g_unloading.load(std::memory_order_relaxed);
    if (!blocked) {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        blocked = !g_AnimActive.insert(hWnd).second;
        if (!blocked) g_LaunchSeen.insert(hWnd);
    }
    if (blocked) {
        if (rising) {
            MacGenieUndoRisingHide(hWnd, originalExStyle, cloakHidden);
        } else {
            bool owned;
            {
                std::lock_guard<std::mutex> lock(g_CacheMutex);
                owned = g_AnimActive.count(hWnd) != 0;
            }
            if (!owned) MacGenieSetDwmTransitions(hWnd, TRUE);
        }
        return;
    }

    bool multiMon = g_multiMonitor.load(std::memory_order_relaxed);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!multiMon ||
        !GetMonitorInfoW(MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        mi.rcMonitor.left   = 0;
        mi.rcMonitor.top    = 0;
        mi.rcMonitor.right  = GetSystemMetrics(SM_CXSCREEN);
        mi.rcMonitor.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    // --- SMART ICON TRACKING ---
    POINT pt;
    GetCursorPos(&pt);
    RECT workArea;
    if (multiMon) {
        MONITORINFO cursorMi;
        cursorMi.cbSize = sizeof(cursorMi);
        if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &cursorMi)) {
            workArea = cursorMi.rcWork;
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        }
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    }

    int learnedTargetX = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;

    if (!PtInRect(&workArea, pt)) {
        learnedTargetX = pt.x;
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_IconPositions[hWnd] = learnedTargetX; 
    } else {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        if (g_IconPositions.count(hWnd)) {
            learnedTargetX = g_IconPositions[hWnd];
        }
    }

    MacGenieAnimData* data = new MacGenieAnimData();
    data->hRealWnd = hWnd;
    data->targetRect = rect;
    data->monRect = mi.rcMonitor;
    data->width = w;
    data->height = h;
    data->isRising = rising;
    data->targetDockX = learnedTargetX; 
    data->originalExStyle = originalExStyle;
    data->hiddenByCloak = cloakHidden;

    HDC hScreenDC = GetDC(NULL);
    HDC hMemDC = CreateCompatibleDC(hScreenDC);
    data->hBitmap = CreateCompatibleBitmap(hScreenDC, w, h);
    HBITMAP hOldBmp = (HBITMAP)SelectObject(hMemDC, data->hBitmap);

    if (rising) {
        BOOL fromCache = FALSE;
        {
            std::lock_guard<std::mutex> lock(g_CacheMutex);
            if (g_SnapshotCache.count(hWnd)) {
                HDC hCacheDC = CreateCompatibleDC(hScreenDC);
                HBITMAP hOldCacheBmp = (HBITMAP)SelectObject(hCacheDC, g_SnapshotCache[hWnd]);
                BitBlt(hMemDC, 0, 0, w, h, hCacheDC, 0, 0, SRCCOPY);
                SelectObject(hCacheDC, hOldCacheBmp);
                DeleteDC(hCacheDC);
                DeleteObject(g_SnapshotCache[hWnd]);
                g_SnapshotCache.erase(hWnd);
                fromCache = TRUE;
            }
        }
        if (!fromCache) {
            PrintWindow(hWnd, hMemDC, PW_CLIENTONLY | 0x00000002);
        }
    } else {
        BitBlt(hMemDC, 0, 0, w, h, hScreenDC, rect.left, rect.top, SRCCOPY);
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        if (g_SnapshotCache.count(hWnd)) {
            DeleteObject(g_SnapshotCache[hWnd]);
        }
        g_SnapshotCache[hWnd] = CreateCompatibleBitmap(hScreenDC, w, h);
        HDC hCacheDC = CreateCompatibleDC(hScreenDC);
        HBITMAP hOldCacheBmp = (HBITMAP)SelectObject(hCacheDC, g_SnapshotCache[hWnd]);
        BitBlt(hCacheDC, 0, 0, w, h, hMemDC, 0, 0, SRCCOPY);
        SelectObject(hCacheDC, hOldCacheBmp);
        DeleteDC(hCacheDC);
    }

    SelectObject(hMemDC, hOldBmp);
    DeleteDC(hMemDC);
    ReleaseDC(NULL, hScreenDC);

    HANDLE hFirstShown = NULL;
    data->hFirstFrameShown = NULL;
    if (!rising) {
        hFirstShown = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (hFirstShown &&
            !DuplicateHandle(GetCurrentProcess(), hFirstShown, GetCurrentProcess(),
                             &data->hFirstFrameShown, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            data->hFirstFrameShown = NULL; 
        }
    }

    bool waitForFirstFrame = (data->hFirstFrameShown != NULL);
    g_workerCount.fetch_add(1, std::memory_order_relaxed);
    
    HANDLE hThread = NULL;
    int animStyle = rising ? g_restoreAnimStyle.load(std::memory_order_relaxed) 
                           : g_minimizeAnimStyle.load(std::memory_order_relaxed);
    
    if (animStyle == 1) {
        hThread = CreateThread(NULL, 0, OriginalClothRippleAnimThread, data, 0, NULL);
    } else if (animStyle == 2) {
        hThread = CreateThread(NULL, 0, WobblyClothAnimThread, data, 0, NULL);
    } else if (animStyle == 3) {
        hThread = CreateThread(NULL, 0, OrigamiFoldAnimThread, data, 0, NULL);
    } else {
        hThread = CreateThread(NULL, 0, MacGenieAnimThread, data, 0, NULL);
    }

    if (hThread) {
        CloseHandle(hThread);
        if (hFirstShown) {
            if (waitForFirstFrame) {
                WaitForSingleObject(hFirstShown, 200); 
            }
            CloseHandle(hFirstShown);
        }
    } else {
        g_workerCount.fetch_sub(1, std::memory_order_release);
        if (rising) {
            MacGenieUndoRisingHide(hWnd, data->originalExStyle, data->hiddenByCloak);
        } else {
            MacGenieSetDwmTransitions(hWnd, TRUE);
        }
        if (hFirstShown) CloseHandle(hFirstShown);
        if (data->hFirstFrameShown) CloseHandle(data->hFirstFrameShown);
        DeleteObject(data->hBitmap);
        delete data;
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_AnimActive.erase(hWnd);
    }
}

// -------------------------------------------------------------------------
// Hooks
// -------------------------------------------------------------------------
DWORD WINAPI MacGenieLaunchThread(LPVOID lpParam); 

static bool MacGenieLaunchPrepare(HWND hWnd, int nCmdShow, LONG_PTR* origExOut) {
    if (g_unloading.load(std::memory_order_relaxed)) return false; 
    if (!g_launchAnimation.load(std::memory_order_relaxed)) return false;
    if (nCmdShow != SW_SHOW && nCmdShow != SW_SHOWNORMAL &&
        nCmdShow != SW_SHOWDEFAULT && nCmdShow != SW_SHOWMAXIMIZED) return false;
    if (IsWindowVisible(hWnd) || IsIconic(hWnd)) return false;
    if (!MacGenieIsLaunchWindow(hWnd)) return false;
    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        if (!g_LaunchSeen.insert(hWnd).second) return false; 
    }
    MacGenieSetDwmTransitions(hWnd, FALSE);
    LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
    *origExOut = exStyle;
    SetWindowLongPtrW(hWnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
    SetLayeredWindowAttributes(hWnd, 0, 0, LWA_ALPHA);
    return true;
}

static void MacGenieLaunchCommit(HWND hWnd, LONG_PTR originalExStyle) {
    MacGenieLaunchData* ld = new MacGenieLaunchData();
    ld->hWnd = hWnd;
    ld->originalExStyle = originalExStyle;
    g_workerCount.fetch_add(1, std::memory_order_relaxed);
    HANDLE h = CreateThread(NULL, 0, MacGenieLaunchThread, ld, 0, NULL);
    if (h) {
        CloseHandle(h);
    } else {
        g_workerCount.fetch_sub(1, std::memory_order_release);
        delete ld;
        SetLayeredWindowAttributes(hWnd, 0, 255, LWA_ALPHA);
        if (!(originalExStyle & WS_EX_LAYERED)) {
            SetWindowLongPtrW(hWnd, GWL_EXSTYLE, originalExStyle);
        }
        MacGenieSetDwmTransitions(hWnd, TRUE);
    }
}

BOOL WINAPI ShowWindow_Hook(HWND hWnd, int nCmdShow) {
    if (nCmdShow == SW_MINIMIZE || nCmdShow == SW_SHOWMINIMIZED || nCmdShow == SW_SHOWMINNOACTIVE) {
        if (MacGenieShouldAnimate(hWnd)) {
            MacGenieSetDwmTransitions(hWnd, FALSE);
            StartMacGenieAnim(hWnd, FALSE, GetWindowLongPtrW(hWnd, GWL_EXSTYLE));
        }
        return ShowWindow_Original(hWnd, nCmdShow);
    }

    if ((nCmdShow == SW_RESTORE || nCmdShow == SW_SHOWNORMAL) && IsIconic(hWnd)) {
        if (g_openAnimation.load(std::memory_order_relaxed) && MacGenieShouldAnimate(hWnd)) {
            MacGenieSetDwmTransitions(hWnd, FALSE);
            MacGenieSetCloak(hWnd, TRUE);
            BOOL res = ShowWindow_Original(hWnd, nCmdShow);
            StartMacGenieAnim(hWnd, TRUE, GetWindowLongPtrW(hWnd, GWL_EXSTYLE), TRUE);
            return res;
        }
        return ShowWindow_Original(hWnd, nCmdShow);
    }

    LONG_PTR launchOrigEx;
    if (MacGenieLaunchPrepare(hWnd, nCmdShow, &launchOrigEx)) {
        BOOL res = ShowWindow_Original(hWnd, nCmdShow);
        MacGenieLaunchCommit(hWnd, launchOrigEx);
        return res;
    }

    return ShowWindow_Original(hWnd, nCmdShow);
}

LRESULT WINAPI DefWindowProcW_Hook(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam) {
    if (Msg == WM_DESTROY) {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        if (g_SnapshotCache.count(hWnd)) {
            DeleteObject(g_SnapshotCache[hWnd]);
            g_SnapshotCache.erase(hWnd);
        }
        if (g_IconPositions.count(hWnd)) {
            g_IconPositions.erase(hWnd);
        }
        g_LaunchSeen.erase(hWnd);
    }

    if (Msg == WM_SYSCOMMAND) {
        UINT cmd = wParam & 0xFFF0;
        if (cmd == SC_MINIMIZE) {
            if (MacGenieShouldAnimate(hWnd)) {
                MacGenieSetDwmTransitions(hWnd, FALSE);
                StartMacGenieAnim(hWnd, FALSE, GetWindowLongPtrW(hWnd, GWL_EXSTYLE));
            }
            return DefWindowProcW_Original(hWnd, Msg, wParam, lParam);
        }
        else if (cmd == SC_RESTORE && IsIconic(hWnd) &&
                 g_openAnimation.load(std::memory_order_relaxed) &&
                 MacGenieShouldAnimate(hWnd)) {
            MacGenieSetDwmTransitions(hWnd, FALSE);
            MacGenieSetCloak(hWnd, TRUE);
            LRESULT res = DefWindowProcW_Original(hWnd, Msg, wParam, lParam);
            StartMacGenieAnim(hWnd, TRUE, GetWindowLongPtrW(hWnd, GWL_EXSTYLE), TRUE);
            return res;
        }
    }
    return DefWindowProcW_Original(hWnd, Msg, wParam, lParam);
}

static void MacGenieTryMinimizeAnim(HWND hWnd) {
    if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) return;
    if (!MacGenieShouldAnimate(hWnd)) return;
    MacGenieSetDwmTransitions(hWnd, FALSE);
    StartMacGenieAnim(hWnd, FALSE, GetWindowLongPtrW(hWnd, GWL_EXSTYLE));
}

BOOL WINAPI ShowWindowAsync_Hook(HWND hWnd, int nCmdShow) {
    if (nCmdShow == SW_MINIMIZE || nCmdShow == SW_SHOWMINIMIZED ||
        nCmdShow == SW_SHOWMINNOACTIVE) {
        MacGenieTryMinimizeAnim(hWnd);
    }
    else {
        LONG_PTR launchOrigEx;
        if (MacGenieLaunchPrepare(hWnd, nCmdShow, &launchOrigEx)) {
            BOOL res = ShowWindowAsync_Original(hWnd, nCmdShow);
            MacGenieLaunchCommit(hWnd, launchOrigEx);
            return res;
        }
    }
    return ShowWindowAsync_Original(hWnd, nCmdShow);
}

BOOL WINAPI SetWindowPlacement_Hook(HWND hWnd, const WINDOWPLACEMENT* lpwndpl) {
    if (lpwndpl && (lpwndpl->showCmd == SW_MINIMIZE ||
                    lpwndpl->showCmd == SW_SHOWMINIMIZED ||
                    lpwndpl->showCmd == SW_SHOWMINNOACTIVE)) {
        MacGenieTryMinimizeAnim(hWnd);
    }
    return SetWindowPlacement_Original(hWnd, lpwndpl);
}

BOOL WINAPI CloseWindow_Hook(HWND hWnd) {
    MacGenieTryMinimizeAnim(hWnd);
    return CloseWindow_Original(hWnd);
}

BOOL WINAPI SetWindowPos_Hook(HWND hWnd, HWND hWndInsertAfter, int X, int Y,
                              int cx, int cy, UINT uFlags) {
    if (uFlags & SWP_SHOWWINDOW) {
        LONG_PTR launchOrigEx;
        if (MacGenieLaunchPrepare(hWnd, SW_SHOW, &launchOrigEx)) {
            BOOL res = SetWindowPos_Original(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
            MacGenieLaunchCommit(hWnd, launchOrigEx);
            return res;
        }
    }
    return SetWindowPos_Original(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

DWORD WINAPI MacGenieLaunchThread(LPVOID lpParam) {
    MacGenieLaunchData* ld = (MacGenieLaunchData*)lpParam;
    HWND hWnd = ld->hWnd;
    LONG_PTR originalExStyle = ld->originalExStyle;
    delete ld;

    Sleep(60);
    for (int i = 0; i < 30; ++i) {
        if (!IsWindow(hWnd) || g_unloading.load(std::memory_order_relaxed)) break;
        UINT cloaked = 0;
        if (FAILED(DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) ||
            !cloaked) {
            break;
        }
        Sleep(50);
    }

    if (g_unloading.load(std::memory_order_relaxed) ||
        !IsWindow(hWnd) || IsIconic(hWnd) || !IsWindowVisible(hWnd)) {
        if (IsWindow(hWnd)) {
            SetLayeredWindowAttributes(hWnd, 0, 255, LWA_ALPHA);
            if (!(originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(hWnd, GWL_EXSTYLE, originalExStyle);
            }
            MacGenieSetDwmTransitions(hWnd, TRUE);
        }
        g_workerCount.fetch_sub(1, std::memory_order_release);
        return 0;
    }

    StartMacGenieAnim(hWnd, TRUE, originalExStyle); 
    g_workerCount.fetch_sub(1, std::memory_order_release);
    return 0;
}

BOOL Wh_ModInit() {
    MacGenieLoadSettings();
    Wh_SetFunctionHook((void*)DefWindowProcW, (void*)DefWindowProcW_Hook, (void**)&DefWindowProcW_Original);
    Wh_SetFunctionHook((void*)ShowWindow, (void*)ShowWindow_Hook, (void**)&ShowWindow_Original);
    Wh_SetFunctionHook((void*)ShowWindowAsync, (void*)ShowWindowAsync_Hook, (void**)&ShowWindowAsync_Original);
    Wh_SetFunctionHook((void*)SetWindowPlacement, (void*)SetWindowPlacement_Hook, (void**)&SetWindowPlacement_Original);
    Wh_SetFunctionHook((void*)CloseWindow, (void*)CloseWindow_Hook, (void**)&CloseWindow_Original);
    Wh_SetFunctionHook((void*)SetWindowPos, (void*)SetWindowPos_Hook, (void**)&SetWindowPos_Original);
    return TRUE;
}

void Wh_ModSettingsChanged() {
    MacGenieLoadSettings();
}

void Wh_ModBeforeUninit() {
    g_unloading.store(true, std::memory_order_relaxed);
    for (int i = 0; i < 300 && g_workerCount.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(10);
    }
}

void Wh_ModUninit() {
    std::lock_guard<std::mutex> lock(g_CacheMutex);
    for (auto& pair : g_SnapshotCache) {
        DeleteObject(pair.second);
    }
    g_SnapshotCache.clear();
    g_IconPositions.clear();
    g_LaunchSeen.clear();
}

// ==WindhawkMod==
// @id              minimize-animations
// @name            Animations Mod
// @description     Includes Swoop, macOS Genie, macOS Suck, CRT Close, and Premium Cloth Ripple.
// @version         8.0.5
// @author          yoyomai
// @include         *
// @compilerOptions -ldwmapi -lgdi32
// ==/WindhawkMod==

// ==WindhawkModSettings==
/*
- anim_style: 3
  $name: Minimize Animation Style
  $description: Choose the visual effect for minimizing (implodes to center).
  $options:
    - 0: Simple Swoop
    - 1: True Genie (Hourglass Implosion)
    - 2: Suck Effect (Sharp Implosion)
    - 3: Cloth Ripple (Premium Silk Pull)
- duration_ms: 450
  $name: Minimize Animation Duration (ms)
  $description: How long the minimize animation takes.
- close_anim_enabled: 1
  $name: Enable CRT Close Animation
  $description: Play the Retro TV collapse animation when closing windows.
  $options:
    - 0: Disabled
    - 1: Enabled
- close_duration_ms: 550
  $name: Close Animation Duration (ms)
  $description: How long the close animation takes.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <dwmapi.h>
#include <math.h>
#include <atomic>
#include <unordered_map>
#include <mutex>
#include <algorithm> 

typedef LRESULT (WINAPI *DefWindowProcW_t)(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
DefWindowProcW_t DefWindowProcW_Original;

typedef BOOL (WINAPI *ShowWindow_t)(HWND hWnd, int nCmdShow);
ShowWindow_t ShowWindow_Original;

struct GhostAnimData {
    HWND hRealWnd;
    HBITMAP hBitmap;
    RECT targetRect;
    int width;
    int height;
    int targetDockX;
    int targetDockY;
    bool isClosing;
    LONG_PTR originalExStyle;
    HANDLE hSyncEvent; // NEW: Event to synchronize the perfect seamless handoff
};

std::unordered_map<HWND, bool> g_ClosingWindows;
std::mutex g_CacheMutex;

// Settings
std::atomic<int> g_durationMs{450};
std::atomic<int> g_animStyle{3}; // Default to Cloth Ripple
std::atomic<int> g_closeAnimEnabled{1};
std::atomic<int> g_closeDurationMs{550};

void LoadSettings() {
    int ms = Wh_GetIntSetting(L"duration_ms");
    if (ms < 50) ms = 50;
    if (ms > 2000) ms = 2000;
    g_durationMs.store(ms, std::memory_order_relaxed);
    
    int style = Wh_GetIntSetting(L"anim_style");
    g_animStyle.store(style, std::memory_order_relaxed);

    g_closeAnimEnabled.store(Wh_GetIntSetting(L"close_anim_enabled"), std::memory_order_relaxed);

    int closeMs = Wh_GetIntSetting(L"close_duration_ms");
    if (closeMs < 50) closeMs = 50;
    if (closeMs > 2000) closeMs = 2000;
    g_closeDurationMs.store(closeMs, std::memory_order_relaxed);
}

void SetDwmTransitions(HWND hWnd, BOOL enable) {
    BOOL disable = !enable;
    DwmSetWindowAttribute(hWnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
}

// --- EASING MATH ---
float EaseInOutCubic(float t) {
    return t < 0.5f ? 4.0f * t * t * t : 1.0f - pow(-2.0f * t + 2.0f, 3.0f) / 2.0f;
}
float EaseInQuart(float t) { return t * t * t * t; }
float EaseOutQuart(float t) { return 1.0f - pow(1.0f - t, 4.0f); }
float EaseInQuad(float t) { return t * t; }

// -------------------------------------------------------------------------
// Ghost Animation Thread
// -------------------------------------------------------------------------
DWORD WINAPI GhostAnimationThread(LPVOID lpParam) {
    GhostAnimData* data = (GhostAnimData*)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    HMONITOR hMon = MonitorFromWindow(data->hRealWnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfo(hMon, &mi);

    int monLeft = mi.rcMonitor.left;
    int monTop = mi.rcMonitor.top;
    int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;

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

    int targetDockX = data->targetDockX;
    int targetDockY = data->targetDockY; 
    int startCenterX = data->targetRect.left + (data->width / 2);
    int startY = data->targetRect.top;

    int animStyle = g_animStyle.load(std::memory_order_relaxed);
    
    const double totalMs = data->isClosing ? 
        (double)g_closeDurationMs.load(std::memory_order_relaxed) : 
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
        float t = lastFrame ? 1.0f : (float)(elapsedMs / totalMs);

        float alphaFloat = 1.0f;
        if (t > 0.8f) alphaFloat = 1.0f - ((t - 0.8f) / 0.2f);
        if (alphaFloat < 0.0f) alphaFloat = 0.0f;
        BYTE alpha = (BYTE)(255 * alphaFloat);

        POINT ptDst = { 0, 0 };
        SIZE sz = { monW, monH };
        POINT ptSrc = { 0, 0 };
        BLENDFUNCTION bf;
        bf.BlendOp = AC_SRC_OVER;
        bf.BlendFlags = 0;
        bf.SourceConstantAlpha = alpha;
        bf.AlphaFormat = 0; 

        FillRect(hScaledDC, &lastClearRect, bgBrush);

        if (data->isClosing) {
            SetStretchBltMode(hScaledDC, HALFTONE);
            SetBrushOrgEx(hScaledDC, 0, 0, NULL);

            float scaleX, scaleY;

            if (t < 0.4f) {
                float normT = t / 0.4f;
                scaleY = 1.0f - EaseInQuart(normT);
                scaleX = 1.0f + (0.05f * EaseOutQuart(normT));
            } else {
                float normT = (t - 0.4f) / 0.6f;
                scaleY = 0.0f;
                scaleX = 1.05f * (1.0f - EaseInQuart(normT));
            }

            int newW = std::max(2, (int)(data->width * scaleX));
            int newH = std::max(3, (int)(data->height * scaleY));

            int currentCenterX = startCenterX;
            int currentCenterY = targetDockY; 
            
            int currentX = currentCenterX - (newW / 2);
            int currentY = currentCenterY - (newH / 2);

            StretchBlt(hScaledDC, currentX - monLeft, currentY - monTop, newW, newH, hOrigDC, 0, 0, data->width, data->height, SRCCOPY);
            
            ptDst = { currentX, currentY };
            sz = { newW, newH };
            ptSrc = { currentX - monLeft, currentY - monTop }; 
            
            lastClearRect = { currentX - monLeft, currentY - monTop, currentX - monLeft + newW, currentY - monTop + newH };

        } else if (animStyle == 0) {
            SetStretchBltMode(hScaledDC, HALFTONE);
            SetBrushOrgEx(hScaledDC, 0, 0, NULL);

            float moveY = EaseInOutCubic(t);
            float moveX = EaseInQuart(t); 
            float scaleX = 1.0f - (0.98f * EaseOutQuart(t));
            float scaleY = 1.0f - (0.98f * EaseOutQuart(t));

            int newW = std::max(2, (int)(data->width * scaleX));
            int newH = std::max(2, (int)(data->height * scaleY));

            int currentCenterX = startCenterX + (int)((targetDockX - startCenterX) * moveX);
            int startCenterY = startY + (data->height / 2);
            int currentCenterY = startCenterY + (int)((targetDockY - startCenterY) * moveY);
            
            int currentX = currentCenterX - (newW / 2);
            int currentY = currentCenterY - (newH / 2);

            StretchBlt(hScaledDC, currentX - monLeft, currentY - monTop, newW, newH, hOrigDC, 0, 0, data->width, data->height, SRCCOPY);
            
            ptDst = { currentX, currentY };
            sz = { newW, newH };
            ptSrc = { currentX - monLeft, currentY - monTop }; 
            
            lastClearRect = { currentX - monLeft, currentY - monTop, currentX - monLeft + newW, currentY - monTop + newH };
        } 
        else if (animStyle == 1 || animStyle == 2) {
            SetStretchBltMode(hScaledDC, COLORONCOLOR); 
            
            float easeTop = (animStyle == 2) ? EaseInQuart(t) : EaseInQuad(t); 
            float easeBottom = EaseInOutCubic(t);

            int topY = startY + (int)((targetDockY - startY) * easeTop);
            int bottomY = (startY + data->height) + (int)((targetDockY - (startY + data->height)) * easeBottom);
            
            if (topY > bottomY) {
                int temp = topY;
                topY = bottomY;
                bottomY = temp;
            }
            
            int curH = bottomY - topY;
            if (curH < 1) curH = 1;

            int topCenterX = startCenterX + (int)((targetDockX - startCenterX) * easeTop);
            int bottomCenterX = startCenterX + (int)((targetDockX - startCenterX) * easeBottom);

            float topWidth = data->width * (1.0f - t) + 2.0f * t; 
            float targetWidth = 2.0f; 

            int NUM_SLICES = std::min(curH, 200);
            if (NUM_SLICES < 2) NUM_SLICES = 2;

            int minDrawX = 999999, maxDrawX = -999999;

            for (int i = 0; i < NUM_SLICES; i++) {
                float v = (float)i / (float)(NUM_SLICES - 1); 
                float curvePoint = (animStyle == 2) ? pow(v, 1.5f) : ((1.0f - cos(v * 3.14159f)) / 2.0f);

                int sliceCenterX = topCenterX + (int)((bottomCenterX - topCenterX) * curvePoint);
                float sliceWidth = topWidth + (targetWidth - topWidth) * curvePoint;
                
                int destY = topY + (int)(v * curH);
                int nextDestY = topY + (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * curH);
                int destH = nextDestY - destY;
                if (destH < 1) destH = 1;

                int destX = sliceCenterX - (int)(sliceWidth / 2.0f);

                int srcY = (int)(v * data->height);
                int nextSrcY = (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * data->height);
                int srcH = std::max(1, nextSrcY - srcY);

                StretchBlt(hScaledDC, destX - monLeft, destY - monTop, (int)sliceWidth, destH, hOrigDC, 0, srcY, data->width, srcH, SRCCOPY);

                if (destX < minDrawX) minDrawX = destX;
                if (destX + (int)sliceWidth > maxDrawX) maxDrawX = destX + (int)sliceWidth;
            }
            
            ptDst = { minDrawX, topY };
            sz = { maxDrawX - minDrawX, curH };
            ptSrc = { minDrawX - monLeft, topY - monTop };
            
            lastClearRect = { minDrawX - monLeft, topY - monTop, maxDrawX - monLeft, topY - monTop + curH };
        }
        else if (animStyle == 3) {
            SetStretchBltMode(hScaledDC, COLORONCOLOR);

            float easeBox = EaseInOutCubic(t);
            int topY = startY + (int)((data->height / 2.0f) * easeBox);
            int bottomY = (startY + data->height) - (int)((data->height / 2.0f) * easeBox);
            
            if (topY > bottomY) {
                int temp = topY;
                topY = bottomY;
                bottomY = temp;
            }
            
            int curH = bottomY - topY;
            if (curH < 1) curH = 1;

            int NUM_SLICES = std::min(curH, 200);
            if (NUM_SLICES < 2) NUM_SLICES = 2;

            int minDrawX = 999999, maxDrawX = -999999;

            for (int i = 0; i < NUM_SLICES; i++) {
                float v = (float)i / (float)(NUM_SLICES - 1);
                
                float distFromCenter = fabsf(v - 0.5f) * 2.0f;
                float pull = pow(t, 1.0f + distFromCenter * 1.5f);
                float wave = sin(v * 3.14159f * 6.0f - t * 12.0f);
                float rippleAmplitude = 0.04f * data->width * sin(t * 3.14159f) * (1.0f - distFromCenter * 0.5f); 
                float rippleOffset = wave * rippleAmplitude;

                float sliceWidth = data->width * (1.0f - pull) + rippleOffset;
                if (sliceWidth < 2.0f) sliceWidth = 2.0f;
                
                int destY = topY + (int)(v * curH);
                int nextDestY = topY + (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * curH);
                int destH = std::max(1, nextDestY - destY);

                int destX = targetDockX - (int)(sliceWidth / 2.0f);

                int srcY = (int)(v * data->height);
                int nextSrcY = (int)(((float)(i + 1) / (float)(NUM_SLICES - 1)) * data->height);
                int srcH = std::max(1, nextSrcY - srcY);

                StretchBlt(hScaledDC, destX - monLeft, destY - monTop, (int)sliceWidth, destH, hOrigDC, 0, srcY, data->width, srcH, SRCCOPY);

                if (destX < minDrawX) minDrawX = destX;
                if (destX + (int)sliceWidth > maxDrawX) maxDrawX = destX + (int)sliceWidth;
            }
            
            ptDst = { minDrawX, topY };
            sz = { maxDrawX - minDrawX, curH };
            ptSrc = { minDrawX - monLeft, topY - monTop };
            
            lastClearRect = { minDrawX - monLeft, topY - monTop, maxDrawX - monLeft, topY - monTop + curH };
        }

        lastClearRect.left = std::max(0, (int)lastClearRect.left - 2);
        lastClearRect.top = std::max(0, (int)lastClearRect.top - 2);
        lastClearRect.right = std::min(monW, (int)lastClearRect.right + 2);
        lastClearRect.bottom = std::min(monH, (int)lastClearRect.bottom + 2);

        UpdateLayeredWindow(hGhost, NULL, &ptDst, &sz, hScaledDC, &ptSrc, colorKey, &bf, ULW_COLORKEY | ULW_ALPHA);

        if (firstFrame) {
            ShowWindow(hGhost, SW_SHOWNOACTIVATE);
            
            // Handoff Sync: Tell the main thread the first frame is officially drawn!
            if (data->hSyncEvent) {
                SetEvent(data->hSyncEvent);
            }
            
            firstFrame = FALSE;
        }

        if (lastFrame) break;
        DwmFlush(); 
    }

    if (data->isClosing) {
        {
            std::lock_guard<std::mutex> lock(g_CacheMutex);
            g_ClosingWindows.erase(data->hRealWnd);
        }

        PostMessageW(data->hRealWnd, WM_CLOSE, 0, 0);

        bool opacityRestored = false;
        for (int i = 0; i < 40; i++) { 
            Sleep(50);
            if (!IsWindow(data->hRealWnd)) {
                break;
            }

            HWND hPopup = GetLastActivePopup(data->hRealWnd);
            if (hPopup != data->hRealWnd && IsWindowVisible(hPopup)) {
                SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
                if (!(data->originalExStyle & WS_EX_LAYERED)) {
                    SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
                }
                opacityRestored = true;
                break;
            }
        }

        if (!opacityRestored && IsWindow(data->hRealWnd)) {
            SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
            if (!(data->originalExStyle & WS_EX_LAYERED)) {
                SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
            }
        }
    } else {
        SetDwmTransitions(data->hRealWnd, TRUE);
        
        SetLayeredWindowAttributes(data->hRealWnd, 0, 255, LWA_ALPHA);
        if (!(data->originalExStyle & WS_EX_LAYERED)) {
            SetWindowLongPtrW(data->hRealWnd, GWL_EXSTYLE, data->originalExStyle);
        }
    }

    DeleteObject(bgBrush);
    SelectObject(hScaledDC, hOldScaled);
    SelectObject(hOrigDC, hOldOrig);
    DeleteObject(hScaledBitmap);
    
    // Close the synchronization event safely before deleting data
    if (data->hSyncEvent) {
        CloseHandle(data->hSyncEvent);
    }
    
    DeleteObject(data->hBitmap);
    DeleteDC(hScaledDC);
    DeleteDC(hOrigDC);
    ReleaseDC(NULL, hScreenDC);
    DestroyWindow(hGhost);
    delete data;

    return 0;
}

void StartGenieAnim(HWND hWnd, bool isClosing = false) {
    RECT rect;
    GetWindowRect(hWnd, &rect);
    int w = rect.right - rect.left;
    int h = rect.bottom - rect.top;
    if (w <= 0 || h <= 0) return;

    GhostAnimData* data = new GhostAnimData();
    data->hRealWnd = hWnd;
    data->targetRect = rect;
    data->width = w;
    data->height = h;
    
    data->targetDockX = rect.left + (w / 2); 
    data->targetDockY = rect.top + (h / 2); 
    
    data->isClosing = isClosing;
    data->originalExStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
    
    // Create the synchronization event
    data->hSyncEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

    HDC hScreenDC = GetDC(NULL);
    HDC hMemDC = CreateCompatibleDC(hScreenDC);
    data->hBitmap = CreateCompatibleBitmap(hScreenDC, w, h);
    HBITMAP hOldBmp = (HBITMAP)SelectObject(hMemDC, data->hBitmap);

    PrintWindow(hWnd, hMemDC, 2); 

    SelectObject(hMemDC, hOldBmp);
    DeleteDC(hMemDC);
    ReleaseDC(NULL, hScreenDC);

    CreateThread(NULL, 0, GhostAnimationThread, data, 0, NULL);
    
    // Wait up to 150ms for the animation thread to draw the first frame before continuing
    WaitForSingleObject(data->hSyncEvent, 150);
}

BOOL WINAPI ShowWindow_Hook(HWND hWnd, int nCmdShow) {
    if (nCmdShow == SW_MINIMIZE || nCmdShow == SW_SHOWMINIMIZED || nCmdShow == SW_SHOWMINNOACTIVE) {
        SetDwmTransitions(hWnd, FALSE);
        
        // This function will now completely block until the ghost animation is fully visible on the screen
        StartGenieAnim(hWnd, false);
        
        LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
        SetWindowLongPtrW(hWnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
        SetLayeredWindowAttributes(hWnd, 0, 0, LWA_ALPHA);

        return ShowWindow_Original(hWnd, nCmdShow);
    }
    return ShowWindow_Original(hWnd, nCmdShow);
}

LRESULT WINAPI DefWindowProcW_Hook(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam) {
    if (Msg == WM_DESTROY) {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        g_ClosingWindows.erase(hWnd);
    }

    if (Msg == WM_SYSCOMMAND) {
        UINT cmd = wParam & 0xFFF0;
        
        if (cmd == SC_MINIMIZE) {
            SetDwmTransitions(hWnd, FALSE);
            
            // This function will now completely block until the ghost animation is fully visible on the screen
            StartGenieAnim(hWnd, false);
            
            LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
            SetWindowLongPtrW(hWnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
            SetLayeredWindowAttributes(hWnd, 0, 0, LWA_ALPHA);

            return DefWindowProcW_Original(hWnd, Msg, wParam, lParam);
        }
        
        if (cmd == SC_CLOSE) {
            if (!IsIconic(hWnd) && g_closeAnimEnabled.load(std::memory_order_relaxed)) {
                bool shouldAnimate = false;
                {
                    std::lock_guard<std::mutex> lock(g_CacheMutex);
                    if (!g_ClosingWindows.count(hWnd)) {
                        g_ClosingWindows[hWnd] = true;
                        shouldAnimate = true;
                    }
                }
                if (shouldAnimate) {
                    SetDwmTransitions(hWnd, FALSE);
                    
                    // This function will now completely block until the ghost animation is fully visible on the screen
                    StartGenieAnim(hWnd, true); 
                    
                    LONG_PTR exStyle = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
                    SetWindowLongPtrW(hWnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
                    SetLayeredWindowAttributes(hWnd, 0, 0, LWA_ALPHA);
                    
                    return 0; 
                }
            }
        }
    }
    return DefWindowProcW_Original(hWnd, Msg, wParam, lParam);
}

BOOL Wh_ModInit() {
    LoadSettings();
    Wh_SetFunctionHook((void*)DefWindowProcW, (void*)DefWindowProcW_Hook, (void**)&DefWindowProcW_Original);
    Wh_SetFunctionHook((void*)ShowWindow, (void*)ShowWindow_Hook, (void**)&ShowWindow_Original);
    return TRUE;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
}

void Wh_ModUninit() {
    std::lock_guard<std::mutex> lock(g_CacheMutex);
    g_ClosingWindows.clear();
}
// ShotPeek: macOS-style screenshot preview for Windows.
//
// F6 freezes the screen instantly (ShotPeek is already running, so there is no
// app to start): drag a box to capture it, Esc or right-click cancels. The shot
// is saved to the Screenshots folder and copied to the clipboard.
// Every new image in the Screenshots folder (ShotPeek's own, and Win+Shift+S
// snips from Snipping Tool) slides in as a thumbnail at the bottom-right of the
// screen for a few seconds:
//   drag it      -> drops the image file into any app (chat, mail, folder)
//   click it     -> opens the image
//   swipe right  -> dismisses it
//   right-click  -> Open / Show in folder / Copy / Close / Quit
//
// Build (w64devkit):
//   gcc -std=c99 -Os -municode -mwindows -s -o shotpeek.exe src/shotpeek.c -lgdiplus -lole32 -luuid -lshell32 -lshcore -ldwmapi -lwinmm -lgdi32

#define COBJMACROS
#include <windows.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

//================
// GDI+ flat API (declared here; only these few calls are needed)
//================

typedef struct { UINT32 GdiplusVersion; void *DebugEventCallback; BOOL SuppressBackgroundThread; BOOL SuppressExternalCodecs; } GpStartupInput;
int WINAPI GdiplusStartup(ULONG_PTR *token, const GpStartupInput *input, void *output);
int WINAPI GdipCreateBitmapFromFile(const WCHAR *file, void **bitmap);
int WINAPI GdipCreateBitmapFromScan0(INT width, INT height, INT stride, INT format, BYTE *scan0, void **bitmap);
int WINAPI GdipGetImageWidth(void *image, UINT *width);
int WINAPI GdipGetImageHeight(void *image, UINT *height);
int WINAPI GdipGetImageGraphicsContext(void *image, void **graphics);
int WINAPI GdipSetInterpolationMode(void *graphics, INT mode);
int WINAPI GdipSetPixelOffsetMode(void *graphics, INT mode);
int WINAPI GdipDrawImageRectI(void *graphics, void *image, INT x, INT y, INT width, INT height);
int WINAPI GdipDeleteGraphics(void *graphics);
int WINAPI GdipDisposeImage(void *image);
int WINAPI GdipSaveImageToFile(void *image, const WCHAR *file, const CLSID *encoder, const void *params);
#define PixelFormat32bppPARGB      0x000E200B
#define PixelFormat32bppRGB        0x00022009
static const CLSID PngEncoder = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
#define InterpolationHighQualityBicubic 7
#define PixelOffsetHighQuality     2

//================
// State
//================

#define WM_NEWSHOT  (WM_APP + 1) // lparam: malloc'd path from the watcher thread
#define WM_ANIMDONE (WM_APP + 2) // wparam: animation generation, lparam: hide afterwards
#define TIMER_DISMISS 1
#define TIMER_RETRY   2
#define SHOW_MS    6000
#define HOTKEY_F6  1

static HWND          Peek;            // The thumbnail window (layered, never activates)
static wchar_t       ShotDir[MAX_PATH];
static wchar_t       ShotPath[MAX_PATH];  // Image shown in the thumbnail
static wchar_t       PendingPath[MAX_PATH]; // New image still being written
static int           PendingTries;
static float         Scale = 1;
static int           PeekW, PeekH;   // Window size, shadow included
static POINT         PeekHome;       // Resting position
static int           PeekGone;       // x where the window is fully off the right edge
static int           PeekX;          // Current x
static bool          Hovering, Pressed, Swiping;
static POINT         PressAt;
static volatile LONG AnimGen;

static HDC           PeekDC;         // The thumbnail bitmap, kept for clipped redraws
static HBITMAP       PeekBmp;
static HGDIOBJ       PeekOldBmp;
static int           PeekEdge;       // Right edge of the thumbnail's monitor

// Moves the thumbnail, cut off at its monitor's right edge so it never shows on the screen next
// to it while sliding in, out or being swiped (Doruk, 2026-11-24)
static void Place(int x)
{
	PeekX = x;
	if (!PeekDC) return;
	int w = PeekEdge - x;
	if (w > PeekW) w = PeekW;
	POINT pos = {x, PeekHome.y}, src = {0, 0};
	if (w <= 0) { pos.x = PeekEdge - 1; src.x = PeekW - 1; w = 1; } // Off the edge: only the transparent rim column remains
	SIZE size = {w, PeekH};
	BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
	UpdateLayeredWindow(Peek, NULL, &pos, &size, PeekDC, &src, 0, &blend, ULW_ALPHA);
}

//================
// Slide animation, synced to the display
//================

struct anim { LONG gen; int x0, x1; DWORD ms; bool hide; };

static DWORD WINAPI AnimThread(LPVOID param)
{
	struct anim a = *(struct anim *)param;
	free(param);
	DWORD start = timeGetTime();
	for (;;) {
		if (AnimGen != a.gen) return 0; // Superseded
		float t = (timeGetTime() - start) / (float)a.ms;
		if (t > 1) t = 1;
		float e = 1 - (1 - t) * (1 - t) * (1 - t); // Ease-out cubic
		Place(a.x0 + (int)((a.x1 - a.x0) * e));
		if (t >= 1) break;
		DwmFlush();
	}
	PostMessageW(Peek, WM_ANIMDONE, (WPARAM)a.gen, a.hide);
	return 0;
}

static void Animate(int to, DWORD ms, bool hide)
{
	struct anim *a = malloc(sizeof *a);
	if (!a) return;
	*a = (struct anim){InterlockedIncrement(&AnimGen), PeekX, to, ms, hide};
	HANDLE thread = CreateThread(NULL, 0, AnimThread, a, 0, NULL);
	if (thread) CloseHandle(thread); else free(a);
}

static void StopAnimation(void) { InterlockedIncrement(&AnimGen); }

static void Dismiss(void)
{
	KillTimer(Peek, TIMER_DISMISS);
	Animate(PeekGone, 400, true);
}

static void HideNow(void)
{
	KillTimer(Peek, TIMER_DISMISS);
	StopAnimation();
	ShowWindow(Peek, SW_HIDE);
}

//================
// Thumbnail drawing
//================

static float RoundRectDistance(float x, float y, float cx, float cy, float hw, float hh, float r) // Signed: < 0 inside
{
	float dx = fabsf(x - cx) - (hw - r), dy = fabsf(y - cy) - (hh - r);
	float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
	float inside = dx > dy ? dx : dy;
	return sqrtf(ox * ox + oy * oy) + (inside < 0 ? inside : 0) - r;
}

static bool RenderPeek(const wchar_t *path)
{
	void *image = NULL;
	if (GdipCreateBitmapFromFile(path, &image) != 0 || !image) return false;
	UINT iw = 0, ih = 0;
	GdipGetImageWidth(image, &iw);
	GdipGetImageHeight(image, &ih);
	if (!iw || !ih) { GdipDisposeImage(image); return false; }

	// Monitor under the mouse, bottom-right corner
	POINT mouse; GetCursorPos(&mouse);
	HMONITOR monitor = MonitorFromPoint(mouse, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi = {.cbSize = sizeof mi};
	GetMonitorInfoW(monitor, &mi);
	UINT dpiX = 96, dpiY = 96;
	GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	Scale = dpiX / 96.0f;

	float fit = fminf(300 * Scale / iw, 200 * Scale / ih);
	if (fit > 1) fit = 1;
	int tw = (int)(iw * fit + 0.5f), th = (int)(ih * fit + 0.5f);
	if (tw < 24 * Scale) tw = 24 * Scale;
	if (th < 24 * Scale) th = 24 * Scale;
	int pad = 16 * Scale; // Room for the shadow
	int W = tw + 2 * pad, H = th + 2 * pad;

	// Scaled image, high quality, flattened onto white (transparent screenshots stay readable)
	uint32_t *thumb = calloc((size_t)tw * th, 4);
	if (!thumb) { GdipDisposeImage(image); return false; }
	void *target = NULL, *graphics = NULL;
	GdipCreateBitmapFromScan0(tw, th, tw * 4, PixelFormat32bppPARGB, (BYTE *)thumb, &target);
	if (target && GdipGetImageGraphicsContext(target, &graphics) == 0) {
		GdipSetInterpolationMode(graphics, InterpolationHighQualityBicubic);
		GdipSetPixelOffsetMode(graphics, PixelOffsetHighQuality);
		GdipDrawImageRectI(graphics, image, 0, 0, tw, th);
		GdipDeleteGraphics(graphics);
	}
	if (target) GdipDisposeImage(target);
	GdipDisposeImage(image); // Releases the file

	HDC screen = GetDC(NULL);
	BITMAPINFO bmi = {0};
	bmi.bmiHeader.biSize = sizeof bmi.bmiHeader; bmi.bmiHeader.biWidth = W; bmi.bmiHeader.biHeight = -H;
	bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
	uint32_t *px = NULL;
	HBITMAP bitmap = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
	if (!bitmap) { free(thumb); ReleaseDC(NULL, screen); return false; }

	// Rounded image with a thin light rim, over a soft drop shadow (premultiplied BGRA)
	float radius = 9 * Scale, rim = Scale < 1 ? 1 : Scale, blur = 7 * Scale, drop = 3 * Scale;
	float cx = W / 2.0f, cy = H / 2.0f, hw = tw / 2.0f, hh = th / 2.0f;
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			float sd = RoundRectDistance(x + 0.5f, y + 0.5f, cx, cy, hw, hh, radius);
			float cover = 0.5f - sd; cover = cover < 0 ? 0 : cover > 1 ? 1 : cover;
			float shadowD = RoundRectDistance(x + 0.5f, y + 0.5f, cx, cy + drop, hw, hh, radius);
			float shadow = shadowD <= 0 ? 0.42f : 0.42f * expf(-(shadowD * shadowD) / (blur * blur));
			float r = 0, g = 0, b = 0;
			if (cover > 0) {
				int sx = x - pad, sy = y - pad;
				sx = sx < 0 ? 0 : sx >= tw ? tw - 1 : sx;
				sy = sy < 0 ? 0 : sy >= th ? th - 1 : sy;
				uint32_t p = thumb[(size_t)sy * tw + sx];
				float a = (p >> 24) / 255.0f;
				r = (p >> 16 & 0xFF) + 255 * (1 - a);
				g = (p >> 8 & 0xFF) + 255 * (1 - a);
				b = (p & 0xFF) + 255 * (1 - a);
				if (sd > -rim) { r = r * 0.45f + 255 * 0.55f; g = g * 0.45f + 255 * 0.55f; b = b * 0.45f + 255 * 0.55f; }
			}
			float alpha = cover + shadow * (1 - cover);
			px[(size_t)y * W + x] = (uint32_t)(alpha * 255 + 0.5f) << 24 | (uint32_t)(r * cover + 0.5f) << 16 | (uint32_t)(g * cover + 0.5f) << 8 | (uint32_t)(b * cover + 0.5f);
		}
	}
	free(thumb);

	int margin = 14 * Scale;
	PeekW = W; PeekH = H;
	PeekHome.x = mi.rcWork.right - W - margin + pad;
	PeekHome.y = mi.rcWork.bottom - H - 60 * Scale + pad; // Clear of the auto-hidden taskbar when it pops up
	PeekGone = mi.rcMonitor.right + 2;

	StopAnimation();
	if (PeekDC) { SelectObject(PeekDC, PeekOldBmp); DeleteDC(PeekDC); DeleteObject(PeekBmp); }
	PeekDC = CreateCompatibleDC(screen);
	PeekBmp = bitmap;
	PeekOldBmp = SelectObject(PeekDC, bitmap);
	PeekEdge = mi.rcMonitor.right;
	ReleaseDC(NULL, screen);
	Place(Pressed || Swiping ? PeekX : PeekGone);
	return true;
}

static void ShowShot(const wchar_t *path)
{
	Pressed = Swiping = false;
	if (!RenderPeek(path)) return;
	wcsncpy(ShotPath, path, MAX_PATH - 1);
	SetWindowPos(Peek, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
	KillTimer(Peek, TIMER_DISMISS);
	Animate(PeekHome.x, 300, false); // The 6 s start once it has arrived (WM_ANIMDONE)
}

//================
// Drag, open, copy
//================

static const GUID BHID_DataObjectLocal = {0xb8c0bd9f, 0xed24, 0x455c, {0x83, 0xe6, 0xd5, 0x39, 0x0c, 0x4f, 0xe8, 0xc4}};

static IDataObject *ShotDataObject(void) // The file as Explorer offers it, so every app accepts the drop
{
	IShellItem *item = NULL;
	IDataObject *data = NULL;
	if (SUCCEEDED(SHCreateItemFromParsingName(ShotPath, NULL, &IID_IShellItem, (void **)&item))) {
		IShellItem_BindToHandler(item, NULL, &BHID_DataObjectLocal, &IID_IDataObject, (void **)&data);
		IShellItem_Release(item);
	}
	return data;
}

static void DragShot(void)
{
	IDataObject *data = ShotDataObject();
	if (!data) return;
	KillTimer(Peek, TIMER_DISMISS);
	StopAnimation();
	ShowWindow(Peek, SW_HIDE); // The shell's drag image (the thumbnail) follows the cursor instead
	DWORD effect = DROPEFFECT_NONE;
	HRESULT result = SHDoDragDrop(Peek, data, NULL, DROPEFFECT_COPY, &effect);
	IDataObject_Release(data);
	if (result == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE) return; // Dropped: done, like macOS
	// Cancelled: come back
	Place(PeekHome.x);
	ShowWindow(Peek, SW_SHOWNOACTIVATE);
	SetTimer(Peek, TIMER_DISMISS, SHOW_MS, NULL);
}

static void OpenShot(void)  { ShellExecuteW(NULL, L"open", ShotPath, NULL, NULL, SW_SHOWNORMAL); }

static void RevealShot(void)
{
	PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(ShotPath);
	if (pidl) { SHOpenFolderAndSelectItems(pidl, 0, NULL, 0); ILFree(pidl); }
}

static void CopyShot(void)
{
	IDataObject *data = ShotDataObject();
	if (data) { OleSetClipboard(data); OleFlushClipboard(); IDataObject_Release(data); }
}

static void ShowMenu(void)
{
	KillTimer(Peek, TIMER_DISMISS);
	HMENU menu = CreatePopupMenu();
	AppendMenuW(menu, MF_STRING, 1, L"Open");
	AppendMenuW(menu, MF_STRING, 2, L"Show in folder");
	AppendMenuW(menu, MF_STRING, 3, L"Copy");
	AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(menu, MF_STRING, 4, L"Close");
	AppendMenuW(menu, MF_STRING, 5, L"Quit ShotPeek");
	POINT at; GetCursorPos(&at);
	SetForegroundWindow(Peek); // Lets the menu close when clicking elsewhere
	int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, Peek, NULL);
	DestroyMenu(menu);
	switch (choice) {
		case 1: OpenShot(); HideNow(); break;
		case 2: RevealShot(); HideNow(); break;
		case 3: CopyShot(); Dismiss(); break;
		case 4: Dismiss(); break;
		case 5: DestroyWindow(Peek); break;
		default: SetTimer(Peek, TIMER_DISMISS, SHOW_MS, NULL);
	}
}

//================
// Screenshots folder watcher
//================

static bool IsImageName(const wchar_t *name)
{
	const wchar_t *ext = wcsrchr(name, L'.');
	return ext && (!_wcsicmp(ext, L".png") || !_wcsicmp(ext, L".jpg") || !_wcsicmp(ext, L".jpeg"));
}

static DWORD WINAPI WatchThread(LPVOID unused)
{
	(void)unused;
	HANDLE dir = CreateFileW(ShotDir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (dir == INVALID_HANDLE_VALUE) return 1;
	static DWORD buffer[8192];
	DWORD got = 0;
	while (ReadDirectoryChangesW(dir, buffer, sizeof buffer, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, &got, NULL, NULL)) {
		if (!got) continue;
		FILE_NOTIFY_INFORMATION *n = (FILE_NOTIFY_INFORMATION *)buffer;
		for (;;) {
			size_t len = n->FileNameLength / sizeof(wchar_t);
			if ((n->Action == FILE_ACTION_ADDED || n->Action == FILE_ACTION_RENAMED_NEW_NAME) && len < MAX_PATH / 2) {
				wchar_t name[MAX_PATH];
				wmemcpy(name, n->FileName, len);
				name[len] = 0;
				wchar_t *path = malloc(MAX_PATH * sizeof(wchar_t));
				if (path && IsImageName(name)) {
					swprintf(path, MAX_PATH, L"%ls\\%ls", ShotDir, name);
					PostMessageW(Peek, WM_NEWSHOT, 0, (LPARAM)path);
				} else {
					free(path);
				}
			}
			if (!n->NextEntryOffset) break;
			n = (FILE_NOTIFY_INFORMATION *)((BYTE *)n + n->NextEntryOffset);
		}
	}
	CloseHandle(dir);
	return 0;
}

//================
// Capture overlay: frozen, dimmed screen; drag a box; Esc cancels
//================

static HWND      Snip;                    // Overlay window (exists only while capturing)
static int       SnipX, SnipY, SnipW, SnipH; // Virtual-screen rectangle it covers
static uint32_t *SnipPixels;              // Frozen screen, top-down BGRA
static HDC       SnipBright, SnipDim, SnipBack; // Memory DCs: original, darkened, back buffer
static HBITMAP   SnipBrightBmp, SnipDimBmp, SnipBackBmp;
static HGDIOBJ   SnipOld[3];
static HFONT     SnipFont;
static bool      Selecting;
static POINT     SelFrom, SelTo;          // Client coordinates

// Two selection modes, picked in a toolbar at the top of the screen (like Snipping Tool's), or with
// R / F / Tab (Doruk, 2026-12-01). Free-drag: the dragged outline is cut out of its smallest fitting
// rectangle, and the parts outside the outline are filled with the shot's background colour.
enum { MODE_RECT, MODE_FREE };
static int       SnipMode;                // Remembered between captures (HKCU\Software\ShotPeek, Mode)
static POINT    *FreePts;                 // Free-drag outline, client coordinates
static int       FreeCount, FreeCap;
static RECT      ToolBar, ToolBtn[2];     // Toolbar and its two buttons, client coordinates
static int       ToolHover = -1;          // Button under the mouse, or -1
static float     SnipScale = 1;           // Display scale of the monitor the toolbar is on

static void LoadSnipMode(void)
{
	DWORD v = 0, size = sizeof v;
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\ShotPeek", L"Mode", RRF_RT_REG_DWORD, NULL, &v, &size) == ERROR_SUCCESS)
		SnipMode = v == MODE_FREE ? MODE_FREE : MODE_RECT;
}

static void SetSnipMode(int mode)
{
	if (mode == SnipMode) return;
	SnipMode = mode;
	DWORD v = (DWORD)mode;
	RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\ShotPeek", L"Mode", REG_DWORD, &v, sizeof v);
	if (Snip) InvalidateRect(Snip, NULL, FALSE);
}

static void AddFreePoint(POINT pt)
{
	if (FreeCount) {
		POINT last = FreePts[FreeCount - 1];
		if (abs(pt.x - last.x) + abs(pt.y - last.y) < 2) return;
	}
	if (FreeCount == FreeCap) {
		int cap = FreeCap ? FreeCap * 2 : 1024;
		POINT *grown = realloc(FreePts, (size_t)cap * sizeof *grown);
		if (!grown) return;
		FreePts = grown; FreeCap = cap;
	}
	FreePts[FreeCount++] = pt;
}

static RECT FreeBounds(void)
{
	RECT r = {SnipW, SnipH, 0, 0};
	for (int i = 0; i < FreeCount; i++) {
		r.left = min(r.left, FreePts[i].x); r.top = min(r.top, FreePts[i].y);
		r.right = max(r.right, FreePts[i].x + 1); r.bottom = max(r.bottom, FreePts[i].y + 1);
	}
	if (!FreeCount) SetRectEmpty(&r);
	return r;
}

static int ToolButtonAt(POINT pt)
{
	for (int i = 0; i < 2; i++) if (PtInRect(&ToolBtn[i], pt)) return i;
	return -1;
}

static RECT SelRect(void)
{
	RECT r = {min(SelFrom.x, SelTo.x), min(SelFrom.y, SelTo.y), max(SelFrom.x, SelTo.x) + 1, max(SelFrom.y, SelTo.y) + 1};
	return r;
}

static HBITMAP MakeDib(HDC like, int w, int h, uint32_t **bits)
{
	BITMAPINFO bmi = {0};
	bmi.bmiHeader.biSize = sizeof bmi.bmiHeader; bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = -h;
	bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
	return CreateDIBSection(like, &bmi, DIB_RGB_COLORS, (void **)bits, NULL, 0);
}

static void EndSnip(void)
{
	if (!Snip) return;
	HWND window = Snip;
	Snip = NULL;
	Selecting = false;
	ReleaseCapture();
	DestroyWindow(window);
	SelectObject(SnipBright, SnipOld[0]); SelectObject(SnipDim, SnipOld[1]); SelectObject(SnipBack, SnipOld[2]);
	DeleteDC(SnipBright); DeleteDC(SnipDim); DeleteDC(SnipBack);
	DeleteObject(SnipBrightBmp); DeleteObject(SnipDimBmp); DeleteObject(SnipBackBmp);
	if (SnipFont) DeleteObject(SnipFont);
	SnipFont = NULL;
	SnipPixels = NULL; // Owned by SnipBrightBmp
	FreeCount = 0;
	ToolHover = -1;
}

static void CopyToClipboard(const uint32_t *top, int w, int h) // CF_DIB, bottom-up 32 bpp
{
	size_t bytes = sizeof(BITMAPINFOHEADER) + (size_t)w * h * 4;
	HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!mem) return;
	BITMAPINFOHEADER *hdr = GlobalLock(mem);
	*hdr = (BITMAPINFOHEADER){sizeof *hdr, w, h, 1, 32, BI_RGB, (DWORD)(w * h * 4)};
	uint32_t *dst = (uint32_t *)(hdr + 1);
	for (int y = 0; y < h; y++) memcpy(dst + (size_t)(h - 1 - y) * w, top + (size_t)y * w, (size_t)w * 4);
	GlobalUnlock(mem);
	if (OpenClipboard(Peek)) {
		EmptyClipboard();
		if (!SetClipboardData(CF_DIB, mem)) GlobalFree(mem);
		CloseClipboard();
	} else {
		GlobalFree(mem);
	}
}

// Free-drag: everything in the crop outside the outline becomes the background colour, read from
// the pixels just inside the outline (the most common colour there, averaged within its bucket),
// so text cut out of a grey panel ends up on a clean rectangle of the same grey.
static void FillOutsideOutline(uint32_t *crop, int w, int h, RECT r)
{
	if (FreeCount < 3) return;
	HDC screen = GetDC(NULL);
	uint32_t *mask = NULL;
	HBITMAP bmp = MakeDib(screen, w, h, &mask);
	HDC dc = CreateCompatibleDC(screen);
	ReleaseDC(NULL, screen);
	if (!bmp || !dc) { if (bmp) DeleteObject(bmp); if (dc) DeleteDC(dc); return; }
	HGDIOBJ old = SelectObject(dc, bmp);
	memset(mask, 0, (size_t)w * h * 4);
	POINT *pts = malloc((size_t)FreeCount * sizeof *pts);
	if (!pts) { SelectObject(dc, old); DeleteDC(dc); DeleteObject(bmp); return; }
	for (int i = 0; i < FreeCount; i++) pts[i] = (POINT){FreePts[i].x - r.left, FreePts[i].y - r.top};
	SetPolyFillMode(dc, WINDING); // A loop that crosses itself still keeps everything it encircles
	HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(WHITE_BRUSH)), oldPen = SelectObject(dc, GetStockObject(WHITE_PEN));
	Polygon(dc, pts, FreeCount);
	SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
	GdiFlush();
	free(pts);

	// Background colour: histogram of the inside pixels that touch the outside (5 bits per channel)
	uint32_t *bins = calloc(32768, sizeof *bins);
	uint64_t sum[3] = {0};
	bool anyOutside = false;
	if (bins) {
		for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
			size_t i = (size_t)y * w + x;
			if (!(mask[i] & 0xFF)) { anyOutside = true; continue; }
			bool edge = false; // Within 2 px of the outside
			for (int dy = -2; dy <= 2 && !edge; dy++) for (int dx = -2; dx <= 2 && !edge; dx++) {
				int nx = x + dx, ny = y + dy;
				edge = nx < 0 || ny < 0 || nx >= w || ny >= h ? false : !(mask[(size_t)ny * w + nx] & 0xFF);
			}
			if (!edge) continue;
			uint32_t c = crop[i];
			bins[(c >> 19 & 31) << 10 | (c >> 11 & 31) << 5 | (c >> 3 & 31)]++;
		}
		int best = 0;
		for (int k = 1; k < 32768; k++) if (bins[k] > bins[best]) best = k;
		uint32_t n = 0;
		if (bins[best]) for (size_t i = 0; i < (size_t)w * h; i++) {
			uint32_t c = crop[i];
			if (!(mask[i] & 0xFF) || (int)((c >> 19 & 31) << 10 | (c >> 11 & 31) << 5 | (c >> 3 & 31)) != best) continue;
			sum[0] += c >> 16 & 0xFF; sum[1] += c >> 8 & 0xFF; sum[2] += c & 0xFF; n++;
		}
		if (anyOutside && n) {
			uint32_t bg = 0xFF000000 | (uint32_t)(sum[0] / n) << 16 | (uint32_t)(sum[1] / n) << 8 | (uint32_t)(sum[2] / n);
			for (size_t i = 0; i < (size_t)w * h; i++) if (!(mask[i] & 0xFF)) crop[i] = bg;
		}
		free(bins);
	}
	SelectObject(dc, old);
	DeleteDC(dc);
	DeleteObject(bmp);
}

static void FinishSnip(void)
{
	bool free_ = SnipMode == MODE_FREE;
	RECT r = SelRect();
	if (free_) {
		r = FreeBounds();
		IntersectRect(&r, &r, &(RECT){0, 0, SnipW, SnipH});
	}
	int w = r.right - r.left, h = r.bottom - r.top;
	if (w < 4 || h < 4) { EndSnip(); return; } // A click, not a box: cancel
	uint32_t *crop = malloc((size_t)w * h * 4);
	if (crop) for (int y = 0; y < h; y++) memcpy(crop + (size_t)y * w, SnipPixels + (size_t)(r.top + y) * SnipW + r.left, (size_t)w * 4);
	if (crop && free_) FillOutsideOutline(crop, w, h, r);
	EndSnip(); // Overlay gone before the (slower) file write
	if (!crop) return;

	CopyToClipboard(crop, w, h);
	SYSTEMTIME t; GetLocalTime(&t);
	wchar_t path[MAX_PATH];
	swprintf(path, MAX_PATH, L"%ls\\Screenshot %04d-%02d-%02d %02d%02d%02d.png", ShotDir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	for (int n = 2; GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && n < 100; n++)
		swprintf(path, MAX_PATH, L"%ls\\Screenshot %04d-%02d-%02d %02d%02d%02d (%d).png", ShotDir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, n);
	void *bitmap = NULL;
	if (GdipCreateBitmapFromScan0(w, h, w * 4, PixelFormat32bppRGB, (BYTE *)crop, &bitmap) == 0 && bitmap) {
		GdipSaveImageToFile(bitmap, path, &PngEncoder, NULL); // The folder watcher then shows the preview
		GdipDisposeImage(bitmap);
	}
	free(crop);
}

static void PaintToolbar(HDC dc)
{
	float s = SnipScale;
	int radius = ToolBar.bottom - ToolBar.top;
	HBRUSH pill = CreateSolidBrush(RGB(32, 32, 32));
	HPEN rim = CreatePen(PS_SOLID, max(1, (int)s), RGB(78, 78, 78));
	HGDIOBJ oldBrush = SelectObject(dc, pill), oldPen = SelectObject(dc, rim);
	RoundRect(dc, ToolBar.left, ToolBar.top, ToolBar.right, ToolBar.bottom, radius * 2 / 3, radius * 2 / 3);
	SelectObject(dc, GetStockObject(NULL_PEN));
	for (int i = 0; i < 2; i++) {
		RECT b = ToolBtn[i];
		bool on = i == SnipMode, hot = i == ToolHover;
		if (on || hot) {
			HBRUSH fill = CreateSolidBrush(on ? RGB(72, 72, 72) : RGB(52, 52, 52));
			SelectObject(dc, fill);
			int br = (b.bottom - b.top) / 2;
			RoundRect(dc, b.left, b.top, b.right + 1, b.bottom + 1, br, br);
			SelectObject(dc, pill);
			DeleteObject(fill);
		}
		// Icons: a rectangle, and a free-drawn loop
		COLORREF ink = on ? RGB(250, 250, 250) : RGB(200, 200, 200);
		HPEN pen = CreatePen(PS_SOLID, max(1, (int)(1.6f * s + 0.5f)), ink);
		SelectObject(dc, pen);
		SelectObject(dc, GetStockObject(NULL_BRUSH));
		int cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
		int iw = (int)(9 * s), ih = (int)(7 * s);
		if (i == MODE_RECT) {
			Rectangle(dc, cx - iw, cy - ih, cx + iw + 1, cy + ih + 1);
		} else {
			POINT loop[13] = {
				{cx - iw, cy + ih / 3},
				{cx - iw, cy - ih * 2 / 3}, {cx - iw / 3, cy - ih - (int)s}, {cx + iw / 4, cy - ih * 2 / 3},
				{cx + iw * 2 / 3, cy - ih / 3}, {cx + iw + (int)s, cy - ih}, {cx + iw, cy},
				{cx + iw, cy + ih * 2 / 3}, {cx + iw / 3, cy + ih + (int)s}, {cx - iw / 4, cy + ih * 2 / 3},
				{cx - iw / 2, cy + ih / 2}, {cx - iw - (int)s, cy + ih + (int)s}, {cx - iw, cy + ih / 3},
			};
			PolyBezier(dc, loop, 13);
		}
		SelectObject(dc, GetStockObject(NULL_PEN));
		DeleteObject(pen);
	}
	SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
	DeleteObject(pill); DeleteObject(rim);

	// Mode name and keys, under the toolbar while hovering a button
	if (ToolHover >= 0) {
		const wchar_t *tip = ToolHover == MODE_RECT ? L"Rectangle  (R)" : L"Free-drag  (F)";
		int len = (int)wcslen(tip);
		HGDIOBJ oldFont = SelectObject(dc, SnipFont);
		SIZE ts; GetTextExtentPoint32W(dc, tip, len, &ts);
		int padX = ts.cy / 2, padY = ts.cy / 5;
		int lw = ts.cx + 2 * padX, lh = ts.cy + 2 * padY;
		int lx = (ToolBtn[ToolHover].left + ToolBtn[ToolHover].right) / 2 - lw / 2, ly = ToolBar.bottom + (int)(6 * s);
		HBRUSH tb = CreateSolidBrush(RGB(32, 32, 32));
		HGDIOBJ ob = SelectObject(dc, tb), op = SelectObject(dc, GetStockObject(NULL_PEN));
		RoundRect(dc, lx, ly, lx + lw + 1, ly + lh + 1, lh / 2, lh / 2);
		SelectObject(dc, ob); SelectObject(dc, op);
		DeleteObject(tb);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(245, 245, 245));
		TextOutW(dc, lx + padX, ly + padY, tip, len);
		SelectObject(dc, oldFont);
	}
}

static void PaintSnip(HDC target)
{
	BitBlt(SnipBack, 0, 0, SnipW, SnipH, SnipDim, 0, 0, SRCCOPY);
	if (Selecting && SnipMode == MODE_FREE && FreeCount > 1) {
		RECT r = FreeBounds();
		int w = r.right - r.left, h = r.bottom - r.top;
		// The outline's inside shows bright (closed straight back to the start), the rest stays dim
		BeginPath(SnipBack);
		Polygon(SnipBack, FreePts, FreeCount);
		EndPath(SnipBack);
		SetPolyFillMode(SnipBack, WINDING);
		SelectClipPath(SnipBack, RGN_COPY);
		BitBlt(SnipBack, r.left, r.top, w, h, SnipBright, r.left, r.top, SRCCOPY);
		SelectClipRgn(SnipBack, NULL);
		HPEN pen = CreatePen(PS_SOLID, max(1, (int)(1.5f * SnipScale + 0.5f)), RGB(255, 255, 255));
		HGDIOBJ oldPen = SelectObject(SnipBack, pen);
		Polyline(SnipBack, FreePts, FreeCount);
		SelectObject(SnipBack, oldPen);
		DeleteObject(pen);
		// The rectangle the shot will have
		HPEN dash = CreatePen(PS_DOT, 1, RGB(200, 200, 200));
		oldPen = SelectObject(SnipBack, dash);
		HGDIOBJ oldBrush = SelectObject(SnipBack, GetStockObject(NULL_BRUSH));
		SetBkMode(SnipBack, TRANSPARENT);
		Rectangle(SnipBack, r.left, r.top, r.right, r.bottom);
		SelectObject(SnipBack, oldPen); SelectObject(SnipBack, oldBrush);
		DeleteObject(dash);
	}
	if (Selecting) {
		RECT r = SnipMode == MODE_FREE ? FreeBounds() : SelRect();
		int w = r.right - r.left, h = r.bottom - r.top;
		if (SnipMode == MODE_RECT) {
			BitBlt(SnipBack, r.left, r.top, w, h, SnipBright, r.left, r.top, SRCCOPY);
			HBRUSH white = GetStockObject(WHITE_BRUSH);
			FrameRect(SnipBack, &r, white);
		}

		// Size label in a dark pill below the box (above it near the bottom edge)
		wchar_t label[32];
		int len = swprintf(label, 32, L"%d × %d", w, h);
		HGDIOBJ oldFont = SelectObject(SnipBack, SnipFont);
		SIZE ts; GetTextExtentPoint32W(SnipBack, label, len, &ts);
		int padX = ts.cy / 2, padY = ts.cy / 5, gap = ts.cy / 2;
		int lw = ts.cx + 2 * padX, lh = ts.cy + 2 * padY;
		int lx = r.left, ly = r.bottom + gap;
		if (ly + lh > SnipH) ly = r.top - gap - lh;
		if (ly < 0) ly = r.top + gap;
		if (lx + lw > SnipW) lx = SnipW - lw;
		HBRUSH pill = CreateSolidBrush(RGB(32, 32, 32));
		HGDIOBJ oldBrush = SelectObject(SnipBack, pill), oldPen = SelectObject(SnipBack, GetStockObject(NULL_PEN));
		RoundRect(SnipBack, lx, ly, lx + lw + 1, ly + lh + 1, lh / 2, lh / 2);
		SelectObject(SnipBack, oldBrush); SelectObject(SnipBack, oldPen);
		DeleteObject(pill);
		SetBkMode(SnipBack, TRANSPARENT);
		SetTextColor(SnipBack, RGB(245, 245, 245));
		TextOutW(SnipBack, lx + padX, ly + padY, label, len);
		SelectObject(SnipBack, oldFont);
	} else {
		PaintToolbar(SnipBack); // Hidden while dragging, so it never covers the selection
	}
	BitBlt(target, 0, 0, SnipW, SnipH, SnipBack, 0, 0, SRCCOPY);
}

static LRESULT CALLBACK SnipProcedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	switch (message) {
		case WM_ERASEBKGND:
			return 1;
		case WM_PAINT: {
			PAINTSTRUCT ps;
			HDC dc = BeginPaint(hwnd, &ps);
			if (SnipBack) PaintSnip(dc);
			EndPaint(hwnd, &ps);
			return 0;
		}
		case WM_LBUTTONDOWN: {
			POINT pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
			int button = ToolButtonAt(pt);
			if (button >= 0) { SetSnipMode(button); return 0; }
			if (PtInRect(&ToolBar, pt)) return 0;
			SetCapture(hwnd);
			Selecting = true;
			ToolHover = -1;
			SelFrom = SelTo = pt;
			FreeCount = 0;
			if (SnipMode == MODE_FREE) AddFreePoint(pt);
			InvalidateRect(hwnd, NULL, FALSE);
			return 0;
		}
		case WM_MOUSEMOVE: {
			POINT pt = {max(0, min(SnipW - 1, GET_X_LPARAM(lparam))), max(0, min(SnipH - 1, GET_Y_LPARAM(lparam)))};
			if (Selecting) {
				SelTo = pt;
				if (SnipMode == MODE_FREE) AddFreePoint(pt);
				InvalidateRect(hwnd, NULL, FALSE);
			} else {
				int hover = ToolButtonAt(pt);
				if (hover != ToolHover) { ToolHover = hover; InvalidateRect(hwnd, NULL, FALSE); }
			}
			return 0;
		}
		case WM_SETCURSOR: {
			POINT pt; GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
			if (!Selecting && PtInRect(&ToolBar, pt)) { SetCursor(LoadCursorW(NULL, IDC_ARROW)); return TRUE; }
			break;
		}
		case WM_LBUTTONUP:
			if (Selecting) FinishSnip();
			return 0;
		case WM_RBUTTONDOWN:
			EndSnip();
			return 0;
		case WM_KEYDOWN:
			if (wparam == VK_ESCAPE) EndSnip();
			else if (!Selecting && wparam == 'R') SetSnipMode(MODE_RECT);
			else if (!Selecting && wparam == 'F') SetSnipMode(MODE_FREE);
			else if (!Selecting && wparam == VK_TAB) SetSnipMode(SnipMode == MODE_RECT ? MODE_FREE : MODE_RECT);
			return 0;
		case WM_ACTIVATE:
			if (LOWORD(wparam) == WA_INACTIVE && !Selecting) EndSnip(); // Switched away (Alt+Tab, Win key)
			return 0;
		case WM_DPICHANGED:
			return 0; // Keep covering the whole virtual screen as created
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

static void StartSnip(void)
{
	if (Snip) return;
	HideNow(); // Keep an old preview out of the shot
	SnipX = GetSystemMetrics(SM_XVIRTUALSCREEN); SnipY = GetSystemMetrics(SM_YVIRTUALSCREEN);
	SnipW = GetSystemMetrics(SM_CXVIRTUALSCREEN); SnipH = GetSystemMetrics(SM_CYVIRTUALSCREEN);

	HDC screen = GetDC(NULL);
	uint32_t *dim = NULL, *back = NULL;
	SnipBrightBmp = MakeDib(screen, SnipW, SnipH, &SnipPixels);
	SnipDimBmp = MakeDib(screen, SnipW, SnipH, &dim);
	SnipBackBmp = MakeDib(screen, SnipW, SnipH, &back);
	SnipBright = CreateCompatibleDC(screen); SnipDim = CreateCompatibleDC(screen); SnipBack = CreateCompatibleDC(screen);
	if (!SnipBrightBmp || !SnipDimBmp || !SnipBackBmp) {
		if (SnipBrightBmp) DeleteObject(SnipBrightBmp);
		if (SnipDimBmp) DeleteObject(SnipDimBmp);
		if (SnipBackBmp) DeleteObject(SnipBackBmp);
		DeleteDC(SnipBright); DeleteDC(SnipDim); DeleteDC(SnipBack);
		ReleaseDC(NULL, screen);
		return;
	}
	SnipOld[0] = SelectObject(SnipBright, SnipBrightBmp);
	SnipOld[1] = SelectObject(SnipDim, SnipDimBmp);
	SnipOld[2] = SelectObject(SnipBack, SnipBackBmp);
	BitBlt(SnipBright, 0, 0, SnipW, SnipH, screen, SnipX, SnipY, SRCCOPY | CAPTUREBLT);
	ReleaseDC(NULL, screen);
	GdiFlush();
	size_t count = (size_t)SnipW * SnipH;
	for (size_t i = 0; i < count; i++) {
		uint32_t p = SnipPixels[i] | 0xFF000000; // Opaque, for the PNG and clipboard
		SnipPixels[i] = p;
		dim[i] = 0xFF000000 | ((p >> 16 & 0xFF) * 175 / 255) << 16 | ((p >> 8 & 0xFF) * 175 / 255) << 8 | (p & 0xFF) * 175 / 255;
	}

	POINT mouse; GetCursorPos(&mouse);
	HMONITOR monitor = MonitorFromPoint(mouse, MONITOR_DEFAULTTOPRIMARY);
	UINT dpiX = 96, dpiY = 96;
	GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	SnipFont = CreateFontW(-(int)(13 * dpiX / 96), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI Variable Text");

	// Toolbar at the top centre of the screen the mouse is on
	LoadSnipMode();
	SnipScale = dpiX / 96.0f;
	MONITORINFO mi = {sizeof mi};
	GetMonitorInfoW(monitor, &mi);
	float sc = SnipScale;
	int bw = (int)(44 * sc), bh = (int)(34 * sc), pad = (int)(4 * sc);
	int tw = 2 * bw + 3 * pad, th = bh + 2 * pad;
	int tx = (mi.rcMonitor.left + mi.rcMonitor.right) / 2 - SnipX - tw / 2, ty = mi.rcMonitor.top - SnipY + (int)(16 * sc);
	ToolBar = (RECT){tx, ty, tx + tw, ty + th};
	for (int i = 0; i < 2; i++) ToolBtn[i] = (RECT){tx + pad + i * (bw + pad), ty + pad, tx + pad + i * (bw + pad) + bw, ty + pad + bh};
	ToolHover = -1;
	FreeCount = 0;

	Selecting = false;
	Snip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ShotPeekSnip", L"ShotPeek capture", WS_POPUP,
	                       SnipX, SnipY, SnipW, SnipH, NULL, NULL, GetModuleHandleW(NULL), NULL);
	if (!Snip) { // Free the buffers EndSnip would have freed
		SelectObject(SnipBright, SnipOld[0]); SelectObject(SnipDim, SnipOld[1]); SelectObject(SnipBack, SnipOld[2]);
		DeleteDC(SnipBright); DeleteDC(SnipDim); DeleteDC(SnipBack);
		DeleteObject(SnipBrightBmp); DeleteObject(SnipDimBmp); DeleteObject(SnipBackBmp);
		DeleteObject(SnipFont); SnipFont = NULL;
		return;
	}
	ShowWindow(Snip, SW_SHOW);
	SetForegroundWindow(Snip);
	SetFocus(Snip);
	UpdateWindow(Snip);
}

//================
// Window
//================

static LRESULT CALLBACK PeekProcedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	switch (message) {
		case WM_HOTKEY:
			if (wparam == HOTKEY_F6) StartSnip();
			return 0;
		case WM_NEWSHOT: {
			wchar_t *path = (wchar_t *)lparam;
			wcsncpy(PendingPath, path, MAX_PATH - 1);
			free(path);
			PendingTries = 0;
			SetTimer(hwnd, TIMER_RETRY, 120, NULL); // Give the snipping tool a moment to finish writing
			return 0;
		}
		case WM_TIMER:
			if (wparam == TIMER_RETRY) {
				// The file may still be open for writing; retry for about 3 seconds
				HANDLE file = CreateFileW(PendingPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
				LARGE_INTEGER size = {0};
				bool ready = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &size) && size.QuadPart > 0;
				if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
				if (ready || ++PendingTries > 25) {
					KillTimer(hwnd, TIMER_RETRY);
					if (ready) ShowShot(PendingPath);
				}
			} else if (wparam == TIMER_DISMISS) {
				if (Hovering || Pressed) return 0; // Stays while the mouse is on it
				Dismiss();
			}
			return 0;
		case WM_ANIMDONE:
			if ((LONG)wparam != AnimGen) return 0;
			if (lparam) ShowWindow(hwnd, SW_HIDE);
			else SetTimer(hwnd, TIMER_DISMISS, SHOW_MS, NULL); // Resting in the corner: full 6 s from now
			return 0;
		case WM_MOUSEACTIVATE:
			return MA_NOACTIVATE; // Never take focus from the app being worked in
		case WM_MOUSEMOVE: {
			if (!Hovering) {
				TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, hwnd, 0};
				TrackMouseEvent(&track);
				Hovering = true;
			}
			if (!Pressed) return 0;
			POINT now; GetCursorPos(&now);
			int dx = now.x - PressAt.x, dy = now.y - PressAt.y;
			int slop = 6 * Scale;
			if (!Swiping && (abs(dx) > slop || abs(dy) > slop)) {
				if (dx > 0 && dx > 2 * abs(dy)) {
					Swiping = true; // Rightward flick: dismiss gesture
					StopAnimation();
				} else {
					Pressed = false; // Anything else: drag the file out
					ReleaseCapture();
					DragShot();
					return 0;
				}
			}
			if (Swiping) {
				// Well into the next screen, a rightward drag is heading for the other monitor: drag the
				// file there instead of dismissing (Doruk, 2026-11-24). A short flick still dismisses.
				MONITORINFO mi = {.cbSize = sizeof mi};
				HMONITOR home = MonitorFromPoint(PeekHome, MONITOR_DEFAULTTONEAREST);
				HMONITOR under = MonitorFromPoint(now, MONITOR_DEFAULTTONULL);
				GetMonitorInfoW(home, &mi);
				if (under && under != home && now.x - mi.rcMonitor.right > 60 * Scale) {
					Swiping = Pressed = false;
					ReleaseCapture();
					DragShot(); // Puts the thumbnail back home if the drop is cancelled
					return 0;
				}
				Place(PeekHome.x + (dx > 0 ? dx : 0));
			}
			return 0;
		}
		case WM_MOUSELEAVE:
			Hovering = false;
			return 0;
		case WM_LBUTTONDOWN:
			SetCapture(hwnd);
			Pressed = true;
			Swiping = false;
			GetCursorPos(&PressAt);
			return 0;
		case WM_LBUTTONUP: {
			bool wasPressed = Pressed, wasSwiping = Swiping;
			Pressed = Swiping = false;
			ReleaseCapture();
			if (wasSwiping) {
				if (PeekX - PeekHome.x > 40 * Scale) Dismiss();
				else Animate(PeekHome.x, 180, false);
			} else if (wasPressed) {
				OpenShot();
				HideNow();
			}
			return 0;
		}
		case WM_CAPTURECHANGED:
			if (Swiping) { Swiping = Pressed = false; Animate(PeekHome.x, 180, false); }
			return 0;
		case WM_RBUTTONUP:
			ShowMenu();
			return 0;
		case WM_DESTROY:
			UnregisterHotKey(hwnd, HOTKEY_F6);
			PostQuitMessage(0);
			return 0;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR args, int show)
{
	(void)previous; (void)show;
	CreateMutexW(NULL, TRUE, L"ShotPeekSingleInstance");
	if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	OleInitialize(NULL);
	ULONG_PTR token;
	GpStartupInput gdiplus = {1, NULL, FALSE, FALSE};
	GdiplusStartup(&token, &gdiplus, NULL);

	// Snipping Tool's save folder (Pictures\Screenshots)
	PWSTR known = NULL;
	if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Screenshots, KF_FLAG_CREATE, NULL, &known))) {
		wcsncpy(ShotDir, known, MAX_PATH - 1);
		CoTaskMemFree(known);
	} else {
		return 1;
	}

	WNDCLASSEXW wc = {0};
	wc.cbSize = sizeof wc;
	wc.lpfnWndProc = PeekProcedure;
	wc.hInstance = instance;
	wc.hCursor = LoadCursorW(NULL, IDC_HAND);
	wc.lpszClassName = L"ShotPeek";
	RegisterClassExW(&wc);
	Peek = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"ShotPeek", L"ShotPeek",
	                       WS_POPUP, 0, 0, 0, 0, NULL, NULL, instance, NULL);
	if (!Peek) return 1;

	WNDCLASSEXW snip = {0};
	snip.cbSize = sizeof snip;
	snip.lpfnWndProc = SnipProcedure;
	snip.hInstance = instance;
	snip.hCursor = LoadCursorW(NULL, IDC_CROSS);
	snip.lpszClassName = L"ShotPeekSnip";
	RegisterClassExW(&snip);

	if (!RegisterHotKey(Peek, HOTKEY_F6, MOD_NOREPEAT, VK_F6) && !(args && wcsstr(args, L"--autorun"))) {
		MessageBoxW(NULL, L"F6 is already taken by another app, so ShotPeek can't use it.\nScreenshots taken with Win+Shift+S still show the preview.", L"ShotPeek", MB_ICONWARNING);
	}

	HANDLE watcher = CreateThread(NULL, 0, WatchThread, NULL, 0, NULL);
	if (watcher) CloseHandle(watcher);

	// A path on the command line shows it straight away (used for testing)
	if (args && *args && args[0] != L'-') {
		wchar_t path[MAX_PATH];
		wcsncpy(path, args[0] == L'"' ? args + 1 : args, MAX_PATH - 1);
		path[MAX_PATH - 1] = 0;
		wchar_t *quote = wcschr(path, L'"');
		if (quote) *quote = 0;
		ShowShot(path);
	}

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	OleUninitialize();
	return 0;
}

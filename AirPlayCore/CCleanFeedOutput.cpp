#include "CCleanFeedOutput.h"
#include "DebugLogger.h"
#include "SDL_syswm.h"

#include <ShObjIdl.h>

#include <math.h>

namespace
{
	const char* const CLEAN_FEED_WINDOW_TITLE = "AirPlay Receiver - Clean Feed";
	// Time for the blanked surface to be composed before the window is hidden.
	const ULONGLONG HIDE_DELAY_MS = 100;
	const ULONGLONG CREATE_RETRY_MS = 1000;

	int ScaleCoordinate(int value, int sourceSize, int targetSize)
	{
		if (sourceSize <= 0 || targetSize <= 0) return 0;
		return (int)(((long long)value * targetSize + sourceSize / 2) / sourceSize);
	}
}

CCleanFeedOutput::CCleanFeedOutput()
	: m_videoWindow(NULL)
	, m_videoHwnd(NULL)
	, m_topLevelHwnd(NULL)
	, m_window(NULL)
	, m_renderer(NULL)
	, m_videoTexture(NULL)
	, m_enabled(false)
	, m_textureHasFrame(false)
	, m_visible(false)
	, m_hideTick(0)
	, m_taskbarTabHidden(false)
	, m_createRetryTick(0)
	, m_videoWidth(0)
	, m_videoHeight(0)
{
}

CCleanFeedOutput::~CCleanFeedOutput()
{
	Shutdown();
}

bool CCleanFeedOutput::Init(SDL_Window* videoWindow, HWND videoHwnd, HWND topLevelHwnd)
{
	m_videoWindow = videoWindow;
	m_videoHwnd = videoHwnd;
	m_topLevelHwnd = topLevelHwnd;
	return m_videoWindow != NULL && m_videoHwnd != NULL && m_topLevelHwnd != NULL;
}

void CCleanFeedOutput::Shutdown()
{
	DestroySurface();
	m_videoWindow = NULL;
	m_videoHwnd = NULL;
	m_topLevelHwnd = NULL;
	m_enabled = false;
}

void CCleanFeedOutput::ApplySettings(bool enabled)
{
	if (m_enabled != enabled) {
		m_enabled = enabled;
		if (!m_enabled) {
			DestroySurface();
		}
	}

	if (m_enabled) {
		EnsureSurface();
		if (m_hideTick != 0 && GetTickCount64() >= m_hideTick) {
			FinishHide();
		}
	}
}

HWND CCleanFeedOutput::NativeWindow() const
{
	SDL_SysWMinfo wmInfo = {};
	SDL_VERSION(&wmInfo.version);
	if (m_window == NULL || !SDL_GetWindowWMInfo(m_window, &wmInfo) ||
		wmInfo.subsystem != SDL_SYSWM_WINDOWS) {
		return NULL;
	}
	return wmInfo.info.win.window;
}

bool CCleanFeedOutput::EnsureSurface()
{
	if (m_window != NULL && m_renderer != NULL) {
		return true;
	}
	if (m_videoWindow == NULL || m_videoHwnd == NULL || m_topLevelHwnd == NULL ||
		GetTickCount64() < m_createRetryTick) {
		return false;
	}

	m_window = SDL_CreateWindow(CLEAN_FEED_WINDOW_TITLE,
		SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 1, 1,
		SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALLOW_HIGHDPI);
	if (m_window == NULL) {
		DebugLogger::Write("cleanfeed", "could not create window: %s", SDL_GetError());
		m_createRetryTick = GetTickCount64() + CREATE_RETRY_MS;
		return false;
	}

	HWND captureHwnd = NativeWindow();
	if (captureHwnd != NULL) {
		LONG_PTR exStyle = GetWindowLongPtrW(captureHwnd, GWL_EXSTYLE);
		// Discord can omit transparent/no-activate popups as overlay windows.
		// Advertise this as a normal top-level application window instead. It is
		// still kept behind the receiver window, and its SDL input events are
		// ignored by CSDLPlayer.
		exStyle |= WS_EX_APPWINDOW;
		exStyle &= ~(WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW);
		SetWindowLongPtrW(captureHwnd, GWL_EXSTYLE, exStyle);
		SetWindowPos(captureHwnd, NULL, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}

	m_renderer = SDL_CreateRenderer(m_window, -1, SDL_RENDERER_ACCELERATED);
	if (m_renderer == NULL) {
		DebugLogger::Write("cleanfeed", "could not create renderer: %s", SDL_GetError());
		DestroySurface();
		m_createRetryTick = GetTickCount64() + CREATE_RETRY_MS;
		return false;
	}
	SDL_SetRenderDrawBlendMode(m_renderer, SDL_BLENDMODE_NONE);
	return true;
}

void CCleanFeedOutput::DestroySurface()
{
	if (m_videoTexture != NULL) {
		SDL_DestroyTexture(m_videoTexture);
		m_videoTexture = NULL;
	}
	if (m_renderer != NULL) {
		SDL_DestroyRenderer(m_renderer);
		m_renderer = NULL;
	}
	if (m_window != NULL) {
		SDL_DestroyWindow(m_window);
		m_window = NULL;
	}
	m_textureHasFrame = false;
	m_visible = false;
	m_hideTick = 0;
	m_taskbarTabHidden = false;
	m_videoWidth = 0;
	m_videoHeight = 0;
}

bool CCleanFeedOutput::HideTaskbarTab(HWND hwnd)
{
	if (hwnd == NULL) {
		return false;
	}

	// Keep WS_EX_APPWINDOW so Discord can enumerate this normal application
	// window, then remove only the Shell taskbar tab. This does not change the
	// window's visibility, title, or capture eligibility.
	HRESULT initializeResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	bool shouldUninitialize = SUCCEEDED(initializeResult);
	if (FAILED(initializeResult) && initializeResult != RPC_E_CHANGED_MODE) {
		return false;
	}

	ITaskbarList* taskbar = NULL;
	HRESULT result = CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(&taskbar));
	if (SUCCEEDED(result)) {
		result = taskbar->HrInit();
		if (SUCCEEDED(result)) {
			result = taskbar->DeleteTab(hwnd);
		}
		taskbar->Release();
	}

	if (shouldUninitialize) {
		CoUninitialize();
	}
	return SUCCEEDED(result);
}

void CCleanFeedOutput::InvalidateVideoTexture()
{
	if (m_videoTexture != NULL) {
		SDL_DestroyTexture(m_videoTexture);
		m_videoTexture = NULL;
	}
	m_textureHasFrame = false;
	m_videoWidth = 0;
	m_videoHeight = 0;
}

bool CCleanFeedOutput::EnsureVideoTexture(int width, int height)
{
	if (!EnsureSurface() || width <= 0 || height <= 0) {
		return false;
	}
	if (m_videoTexture != NULL && m_videoWidth == width && m_videoHeight == height) {
		return true;
	}

	InvalidateVideoTexture();
	if (GetTickCount64() < m_createRetryTick) {
		return false;
	}
	m_videoTexture = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_IYUV,
		SDL_TEXTUREACCESS_STREAMING, width, height);
	if (m_videoTexture == NULL) {
		DebugLogger::Write("cleanfeed", "could not create texture: %s", SDL_GetError());
		m_createRetryTick = GetTickCount64() + CREATE_RETRY_MS;
		return false;
	}
	m_videoWidth = width;
	m_videoHeight = height;
	return true;
}

bool CCleanFeedOutput::UploadYUV(int width, int height,
	const Uint8* yPlane, int yPitch,
	const Uint8* uPlane, int uPitch,
	const Uint8* vPlane, int vPitch)
{
	if (!m_enabled || !EnsureVideoTexture(width, height) ||
		yPlane == NULL || uPlane == NULL || vPlane == NULL) {
		return false;
	}

	if (SDL_UpdateYUVTexture(m_videoTexture, NULL,
		yPlane, yPitch, uPlane, uPitch, vPlane, vPitch) != 0) {
		DebugLogger::Write("cleanfeed", "SDL_UpdateYUVTexture failed: %s", SDL_GetError());
		return false;
	}
	m_textureHasFrame = true;
	return true;
}

void CCleanFeedOutput::PositionBehindMain(const SDL_Rect& captureBounds,
	int mainRenderWidth, int mainRenderHeight)
{
	if (m_window == NULL || m_videoHwnd == NULL || m_topLevelHwnd == NULL ||
		captureBounds.w <= 0 || captureBounds.h <= 0 ||
		mainRenderWidth <= 0 || mainRenderHeight <= 0) {
		return;
	}

	RECT mainClient = {};
	if (!GetClientRect(m_videoHwnd, &mainClient)) {
		return;
	}
	int clientWidth = mainClient.right - mainClient.left;
	int clientHeight = mainClient.bottom - mainClient.top;
	if (clientWidth <= 0 || clientHeight <= 0) {
		return;
	}

	int left = ScaleCoordinate(captureBounds.x, mainRenderWidth, clientWidth);
	int top = ScaleCoordinate(captureBounds.y, mainRenderHeight, clientHeight);
	int right = ScaleCoordinate(captureBounds.x + captureBounds.w, mainRenderWidth, clientWidth);
	int bottom = ScaleCoordinate(captureBounds.y + captureBounds.h, mainRenderHeight, clientHeight);
	int width = right - left;
	int height = bottom - top;
	if (width < 1 || height < 1) {
		return;
	}

	POINT screenPoint = { 0, 0 };
	if (!ClientToScreen(m_videoHwnd, &screenPoint)) {
		return;
	}

	// Resize through SDL first. Directly resizing the HWND leaves SDL's D3D
	// renderer at its original 1x1 backbuffer on some systems, which makes OBS
	// receive a single averaged pixel stretched across the capture source.
	int mainWindowWidth = 0;
	int mainWindowHeight = 0;
	SDL_GetWindowSize(m_videoWindow, &mainWindowWidth, &mainWindowHeight);
	if (mainWindowWidth <= 0 || mainWindowHeight <= 0) {
		return;
	}
	int logicalLeft = ScaleCoordinate(captureBounds.x, mainRenderWidth, mainWindowWidth);
	int logicalTop = ScaleCoordinate(captureBounds.y, mainRenderHeight, mainWindowHeight);
	int logicalRight = ScaleCoordinate(captureBounds.x + captureBounds.w,
		mainRenderWidth, mainWindowWidth);
	int logicalBottom = ScaleCoordinate(captureBounds.y + captureBounds.h,
		mainRenderHeight, mainWindowHeight);
	int logicalWidth = logicalRight - logicalLeft;
	int logicalHeight = logicalBottom - logicalTop;
	if (logicalWidth < 1 || logicalHeight < 1) {
		return;
	}

	HWND captureHwnd = NativeWindow();
	if (captureHwnd == NULL) {
		return;
	}

	// Move to the receiver's monitor before SDL translates the requested
	// logical dimensions for that monitor's DPI.
	SetWindowPos(captureHwnd, m_topLevelHwnd,
		screenPoint.x + left, screenPoint.y + top, 0, 0,
		SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	int currentLogicalWidth = 0;
	int currentLogicalHeight = 0;
	SDL_GetWindowSize(m_window, &currentLogicalWidth, &currentLogicalHeight);
	if (currentLogicalWidth != logicalWidth || currentLogicalHeight != logicalHeight) {
		SDL_SetWindowSize(m_window, logicalWidth, logicalHeight);
	}

	// Placed behind the receiver and shown in one step, so the window never
	// appears in front of it.
	bool wasVisible = m_visible;
	m_visible = SetWindowPos(captureHwnd, m_topLevelHwnd,
		screenPoint.x + left, screenPoint.y + top, 0, 0,
		SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW) != FALSE;
	if (m_visible && !wasVisible) {
		// SDL does not notice a window shown behind its back and would then
		// skip SDL_HideWindow. With this hint its own show call changes nothing
		// on screen and only brings SDL's state up to date.
		SDL_SetHint(SDL_HINT_WINDOW_NO_ACTIVATION_WHEN_SHOWN, "1");
		SDL_ShowWindow(m_window);
	}
	if (m_visible && !m_taskbarTabHidden) {
		m_taskbarTabHidden = HideTaskbarTab(captureHwnd);
	}
}

void CCleanFeedOutput::Render(const SDL_Rect& mainDestination, const SDL_Rect& captureBounds,
	int mainRenderWidth, int mainRenderHeight, int rotation,
	bool connected, bool videoVisible, bool mainWindowMinimized,
	bool capturePrivacyActive)
{
	if (!m_enabled || !connected || !videoVisible || mainWindowMinimized ||
		(!capturePrivacyActive && (!m_textureHasFrame || m_videoTexture == NULL)) ||
		captureBounds.w <= 0 || captureBounds.h <= 0) {
		Hide();
		return;
	}
	if (!EnsureSurface()) {
		return;
	}

	// The window is wanted again; a hide that was still pending is off.
	m_hideTick = 0;
	PositionBehindMain(captureBounds, mainRenderWidth, mainRenderHeight);
	if (!m_visible) {
		return;
	}

	int outputWidth = 0;
	int outputHeight = 0;
	if (SDL_GetRendererOutputSize(m_renderer, &outputWidth, &outputHeight) != 0 ||
		outputWidth <= 0 || outputHeight <= 0) {
		return;
	}
	if ((outputWidth == 1 && captureBounds.w > 1) ||
		(outputHeight == 1 && captureBounds.h > 1)) {
		// SDL processes a native resize lazily on a few D3D backends. Never
		// present that stale 1x1 backbuffer; it will be correct on the next frame.
		SDL_RenderFlush(m_renderer);
		if (SDL_GetRendererOutputSize(m_renderer, &outputWidth, &outputHeight) != 0 ||
			outputWidth <= 1 || outputHeight <= 1) {
			return;
		}
	}

	float scaleX = (float)outputWidth / (float)captureBounds.w;
	float scaleY = (float)outputHeight / (float)captureBounds.h;
	SDL_Rect destination = {};
	destination.x = (int)lroundf((float)(mainDestination.x - captureBounds.x) * scaleX);
	destination.y = (int)lroundf((float)(mainDestination.y - captureBounds.y) * scaleY);
	destination.w = (int)lroundf((float)mainDestination.w * scaleX);
	destination.h = (int)lroundf((float)mainDestination.h * scaleY);

	SDL_SetRenderDrawColor(m_renderer, 0, 0, 0, 255);
	SDL_RenderClear(m_renderer);
	if (!capturePrivacyActive && SDL_RenderCopyEx(m_renderer, m_videoTexture, NULL, &destination,
		(double)rotation, NULL, SDL_FLIP_NONE) != 0) {
		DebugLogger::Write("cleanfeed", "SDL_RenderCopyEx failed: %s", SDL_GetError());
		return;
	}
	SDL_RenderPresent(m_renderer);
}

void CCleanFeedOutput::HandleRendererReset()
{
	InvalidateVideoTexture();
}

void CCleanFeedOutput::Hide()
{
	if (m_window == NULL || !m_visible || m_hideTick != 0) {
		return;
	}

	// Capture tools keep showing the last frame of a window that went away.
	// Make that frame black and hide the window once it has been composed.
	if (m_renderer != NULL) {
		SDL_SetRenderDrawColor(m_renderer, 0, 0, 0, 255);
		SDL_RenderClear(m_renderer);
		SDL_RenderPresent(m_renderer);
	}
	m_hideTick = GetTickCount64() + HIDE_DELAY_MS;
}

void CCleanFeedOutput::FinishHide()
{
	m_hideTick = 0;
	if (m_window != NULL) {
		SDL_HideWindow(m_window);
		// SDL skips the call when it does not consider the window shown.
		HWND captureHwnd = NativeWindow();
		if (captureHwnd != NULL && IsWindowVisible(captureHwnd)) {
			ShowWindow(captureHwnd, SW_HIDE);
		}
	}
	m_visible = false;
	m_taskbarTabHidden = false;
}

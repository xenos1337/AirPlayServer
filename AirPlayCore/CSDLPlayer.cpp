#include "CSDLPlayer.h"
#include <stdio.h>
#include <malloc.h>  // For _aligned_malloc/_aligned_free
#include <math.h>    // For powf() in volume conversion
#include <new>
#include "CAutoLock.h"
#include "DebugLogger.h"
#include "FgUtf8Utils.h"

// Windows Core Audio API for querying system audio device format
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <bcrypt.h>

// Link against required libraries
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "bcrypt.lib")

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {
	constexpr float MIN_VIDEO_ZOOM = 1.0f;
	constexpr float MAX_VIDEO_ZOOM = 5.0f;
	constexpr float VIDEO_ZOOM_STEP = 1.10f;
	constexpr float VIDEO_PAN_DRAG_THRESHOLD = 4.0f;
	constexpr unsigned int MIN_ADVERTISED_WIDTH = 640;
	constexpr unsigned int MIN_ADVERTISED_HEIGHT = 360;
	constexpr unsigned int MAX_ADVERTISED_WIDTH = 7680;
	constexpr unsigned int MAX_ADVERTISED_HEIGHT = 4320;
	constexpr unsigned int MAX_VIDEO_DIMENSION = 8192;
	constexpr unsigned int MAX_AUDIO_PACKET_BYTES = 256 * 1024;
	const wchar_t VIDEO_WINDOW_CLASS[] = L"AirPlayCoreVideo";

	constexpr DWORD PIN_APPROVAL_TIMEOUT_MS = 60000;      // Waiting for Allow or Deny
	constexpr ULONGLONG PIN_SHOWN_TIMEOUT_MS = 120000;    // An allowed PIN stays on screen this long
	constexpr DWORD PIN_REVOKE_WAIT_MS = 2000;

	// Render loop waits. Without video on screen nothing is drawn unless the
	// window needs it, and the loop only wakes to look after its timers.
	constexpr double IDLE_WAIT_MS = 250.0;
	constexpr double SESSION_IDLE_WAIT_MS = 100.0;
	// With video on screen the picture is redrawn this often even without a
	// new frame, so a redraw that was missed cannot last.
	constexpr double VIDEO_REFRESH_MS = 100.0;
	// The clean feed has to follow the receiver window, which sends no message
	// to the view when it moves.
	constexpr double CLEAN_FEED_REFRESH_MS = 1000.0 / 60.0;
	// Mouse input asks for redraws faster than they are worth drawing.
	constexpr double MIN_REDRAW_INTERVAL_MS = 8.0;
	// A frame may come this much early; that keeps timing jitter from costing it.
	constexpr double FRAME_INTERVAL_TOLERANCE = 0.90;
	// A frame replaced while it was still staged this long after it could have
	// been shown was dropped by a slow renderer, not skipped by the pacing.
	constexpr double FRAME_LATE_SLACK = 0.25;
	constexpr double FRAME_LATE_SLACK_MIN_MS = 4.0;

	constexpr ULONGLONG HOUSEKEEPING_INTERVAL_MS = 100;
	constexpr ULONGLONG RECEIVER_SETTINGS_DEBOUNCE_MS = 1000;
	constexpr ULONGLONG MONITOR_SIZE_REFRESH_MS = 1000;
	constexpr ULONGLONG VIDEO_RETRY_MS = 500;
	constexpr ULONGLONG AUDIO_OPEN_RETRY_MS = 3000;
	constexpr DWORD SERVER_HEALTH_INTERVAL_MS = 1000;

	enum EPinApprovalState
	{
		PIN_APPROVAL_IDLE = 0,
		PIN_APPROVAL_WAITING,
		PIN_APPROVAL_SHOWING_CODE
	};

	float ClampFloat(float value, float minimum, float maximum)
	{
		if (value < minimum) return minimum;
		if (value > maximum) return maximum;
		return value;
	}

	bool IsEventForDifferentWindow(const SDL_Event& event, Uint32 mainWindowId)
	{
		if (mainWindowId == 0) return false;
		Uint32 eventWindowId = 0;
		switch (event.type) {
		case SDL_WINDOWEVENT: eventWindowId = event.window.windowID; break;
		case SDL_KEYDOWN:
		case SDL_KEYUP: eventWindowId = event.key.windowID; break;
		case SDL_TEXTEDITING: eventWindowId = event.edit.windowID; break;
		case SDL_TEXTINPUT: eventWindowId = event.text.windowID; break;
		case SDL_MOUSEMOTION: eventWindowId = event.motion.windowID; break;
		case SDL_MOUSEBUTTONDOWN:
		case SDL_MOUSEBUTTONUP: eventWindowId = event.button.windowID; break;
		case SDL_MOUSEWHEEL: eventWindowId = event.wheel.windowID; break;
		default: return false;
		}
		return eventWindowId != 0 && eventWindowId != mainWindowId;
	}

	// The video child window belongs to the render thread but its parent belongs
	// to the caller, so their input queues are attached. Waiting must keep
	// servicing sent messages or window creation and destruction can deadlock.
	DWORD WaitServicingSentMessages(DWORD count, const HANDLE* handles)
	{
		for (;;) {
			DWORD result = MsgWaitForMultipleObjects(count, handles, FALSE, INFINITE, QS_SENDMESSAGE);
			if (result != WAIT_OBJECT_0 + count) {
				return result;
			}
			MSG message;
			PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
		}
	}

	int MapServerError(int error)
	{
		switch (error) {
		case FG_SERVER_ERROR_BONJOUR: return AP_SERVER_ERROR_BONJOUR;
		case FG_SERVER_ERROR_PORT_IN_USE: return AP_SERVER_ERROR_PORT_IN_USE;
		default: return AP_SERVER_ERROR_OTHER;
		}
	}

	// Every plane has to hold its rows at the stated pitch, and the planes
	// have to fit the buffer. Tight packing satisfies this with equality.
	bool IsVideoFrameUsable(const SFgVideoFrame& frame)
	{
		if (frame.data == NULL || frame.width == 0 || frame.height == 0 ||
			frame.width > MAX_VIDEO_DIMENSION || frame.height > MAX_VIDEO_DIMENSION) {
			return false;
		}
		const unsigned int chromaWidth = (frame.width + 1) / 2;
		const unsigned int chromaHeight = (frame.height + 1) / 2;
		if (frame.pitch[0] < frame.width || frame.pitch[1] < chromaWidth || frame.pitch[2] < chromaWidth) {
			return false;
		}
		const unsigned long long lumaBytes =
			(unsigned long long)frame.pitch[0] * (frame.height - 1) + frame.width;
		const unsigned long long uBytes =
			(unsigned long long)frame.pitch[1] * (chromaHeight - 1) + chromaWidth;
		const unsigned long long vBytes =
			(unsigned long long)frame.pitch[2] * (chromaHeight - 1) + chromaWidth;
		if (frame.dataLen[0] < lumaBytes || frame.dataLen[1] < uBytes || frame.dataLen[2] < vBytes) {
			return false;
		}
		return (unsigned long long)frame.dataLen[0] + frame.dataLen[1] + frame.dataLen[2] <=
			frame.dataTotalLen;
	}

	// The destination is tightly packed: its pitch is the plane's width.
	void CopyPlane(uint8_t* destination, const uint8_t* source, unsigned int sourcePitch,
		int width, int rows)
	{
		if (sourcePitch == (unsigned int)width) {
			memcpy(destination, source, (size_t)width * rows);
			return;
		}
		for (int row = 0; row < rows; row++) {
			memcpy(destination, source, width);
			source += sourcePitch;
			destination += width;
		}
	}

	SAudioFrame* AllocAudioFrame(unsigned int bytes)
	{
		SAudioFrame* frame = new (std::nothrow) SAudioFrame();
		if (frame == NULL) {
			return NULL;
		}
		frame->data = new (std::nothrow) unsigned char[bytes];
		if (frame->data == NULL) {
			delete frame;
			return NULL;
		}
		frame->dataTotal = bytes;
		frame->dataLeft = bytes;
		return frame;
	}

	void FreeAudioFrame(SAudioFrame* frame)
	{
		delete[] frame->data;
		delete frame;
	}

	void FreeAudioFrames(SAudioFrameQueue& frames)
	{
		for (; !frames.empty(); frames.pop()) {
			FreeAudioFrame(frames.front());
		}
	}
}

// Query the Windows default audio device's sample rate using WASAPI
// Returns 0 on failure, otherwise the sample rate (e.g., 44100, 48000, 96000)
static DWORD GetSystemAudioSampleRate()
{
	DWORD sampleRate = 0;
	HRESULT hr;

	// Initialize COM (required for WASAPI)
	HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);
	bool comInitialized = SUCCEEDED(hrInit) || hrInit == RPC_E_CHANGED_MODE;

	if (!comInitialized) {
		return 0;
	}

	IMMDeviceEnumerator* pEnumerator = NULL;
	IMMDevice* pDevice = NULL;
	IAudioClient* pAudioClient = NULL;
	WAVEFORMATEX* pwfx = NULL;

	// Create device enumerator
	hr = CoCreateInstance(
		__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
		__uuidof(IMMDeviceEnumerator), (void**)&pEnumerator);

	if (FAILED(hr)) {
		goto cleanup;
	}

	// Get default audio endpoint (speakers)
	hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
	if (FAILED(hr)) {
		goto cleanup;
	}

	// Activate audio client
	hr = pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&pAudioClient);
	if (FAILED(hr)) {
		goto cleanup;
	}

	// Get the device's mix format (native format)
	hr = pAudioClient->GetMixFormat(&pwfx);
	if (FAILED(hr)) {
		goto cleanup;
	}

	sampleRate = pwfx->nSamplesPerSec;

cleanup:
	if (pwfx) CoTaskMemFree(pwfx);
	if (pAudioClient) pAudioClient->Release();
	if (pDevice) pDevice->Release();
	if (pEnumerator) pEnumerator->Release();

	// Only uninitialize COM if we successfully initialized it (not if it was already initialized)
	if (SUCCEEDED(hrInit)) {
		CoUninitialize();
	}

	return sampleRate;
}

CSDLPlayer::CSDLPlayer()
{
	QueryPerformanceFrequency(&m_qpcFreq);
	m_mutexAudio = CreateMutex(NULL, FALSE, NULL);
	m_mutexAudioDevice = CreateMutex(NULL, FALSE, NULL);
	m_mutexVideo = CreateMutex(NULL, FALSE, NULL);
	m_mutexConfig = CreateMutex(NULL, FALSE, NULL);
	m_mutexStats = CreateMutex(NULL, FALSE, NULL);
	m_mutexServer = CreateMutex(NULL, FALSE, NULL);
	m_mutexPinApproval = CreateMutex(NULL, FALSE, NULL);
	m_eventPinApproval = CreateEvent(NULL, TRUE, FALSE, NULL);
	m_eventPinRevokeDone = CreateEvent(NULL, TRUE, TRUE, NULL);
	m_renderReady = CreateEvent(NULL, TRUE, FALSE, NULL);
	m_renderWake = CreateEvent(NULL, FALSE, FALSE, NULL);
	m_serverWake = CreateEvent(NULL, FALSE, FALSE, NULL);
	resetSenderVolume();
}

CSDLPlayer::~CSDLPlayer()
{
	stop();

	const HANDLE handles[] = {
		m_renderReady, m_renderWake, m_serverWake, m_eventPinApproval, m_eventPinRevokeDone,
		m_mutexServer, m_mutexAudio, m_mutexAudioDevice, m_mutexVideo, m_mutexConfig,
		m_mutexStats, m_mutexPinApproval,
	};
	for (HANDLE handle : handles) {
		if (handle != NULL) CloseHandle(handle);
	}
}

bool CSDLPlayer::start(HWND topLevel, const ApCallbacks& callbacks, const ApConfig& config)
{
	if (m_renderThread != NULL || m_serverThread != NULL || topLevel == NULL) {
		return false;
	}
	if (m_mutexAudio == NULL || m_mutexAudioDevice == NULL || m_mutexVideo == NULL ||
		m_mutexConfig == NULL || m_mutexStats == NULL || m_mutexServer == NULL ||
		m_mutexPinApproval == NULL || m_eventPinApproval == NULL || m_eventPinRevokeDone == NULL ||
		m_renderReady == NULL || m_renderWake == NULL || m_serverWake == NULL) {
		return false;
	}

	m_topLevel = topLevel;
	m_callbacks = callbacks;
	if (!m_videoStream.start(topLevel, callbacks)) {
		return false;
	}
	setConfig(config);

	m_serverThread = CreateThread(NULL, 0, serverThreadProc, this, 0, NULL);
	if (m_serverThread == NULL) {
		return false;
	}
	m_renderThread = CreateThread(NULL, 0, renderThreadProc, this, 0, NULL);
	if (m_renderThread == NULL) {
		return false;
	}

	HANDLE handles[2] = { m_renderReady, m_renderThread };
	if (WaitServicingSentMessages(2, handles) == WAIT_OBJECT_0) {
		return true;
	}

	// The render thread only exits before signaling when initialization failed.
	CloseHandle(m_renderThread);
	m_renderThread = NULL;
	return false;
}

void CSDLPlayer::stop()
{
	InterlockedExchange(&m_shuttingDown, 1);
	cancelPinApproval(true);
	if (m_renderThread != NULL) {
		InterlockedExchange(&m_quitRequested, 1);
		SetEvent(m_renderWake);
		WaitServicingSentMessages(1, &m_renderThread);
		CloseHandle(m_renderThread);
		m_renderThread = NULL;
	}
	stopServerThread();
	m_videoStream.shutdown();
}

DWORD WINAPI CSDLPlayer::serverThreadProc(LPVOID parameter)
{
	((CSDLPlayer*)parameter)->serverThread();
	return 0;
}

// Starting and stopping the receiver talks to the Bonjour service, which can
// block for a long time when it is hung. Doing it here keeps the render thread
// pumping messages; the UI thread waits on that thread through the child window.
void CSDLPlayer::serverThread()
{
	ULONGLONG lastHealthCheck = GetTickCount64();
	for (;;) {
		WaitForSingleObject(m_serverWake, SERVER_HEALTH_INTERVAL_MS);

		// A remote command can block for seconds, so only one is sent per
		// pass: a stop or a disconnect is never kept waiting behind the rest.
		bool stopRequested;
		bool revokeRequested = false;
		bool disconnectRequested = false;
		bool startRequested = false;
		bool commandsLeft = false;
		std::string remoteCommand;
		SServerRequest request = {};
		{
			CAutoLock oLock(m_mutexServer, "serverRequest");
			stopRequested = m_serverStopRequested;
			if (!stopRequested) {
				revokeRequested = m_pinRevokeRequested;
				disconnectRequested = m_disconnectRequested;
				m_disconnectRequested = false;
				startRequested = m_serverStartRequested;
				m_serverStartRequested = false;
				request = m_serverRequest;
				if (!m_remoteCommands.empty()) {
					remoteCommand = m_remoteCommands.front();
					m_remoteCommands.pop();
					commandsLeft = !m_remoteCommands.empty();
				}
			}
		}
		if (stopRequested) {
			break;
		}
		if (revokeRequested) {
			performPinRevoke();
		}
		if (disconnectRequested) {
			m_server.disconnectSender();
		}
		if (startRequested) {
			startServer(request);
		}
		if (!remoteCommand.empty()) {
			bool sent = m_server.sendRemoteCommand(remoteCommand.c_str());
			DebugLogger::Write("audio", "remote command %s %s", remoteCommand.c_str(),
				sent ? "accepted" : "failed");
		}
		if (commandsLeft) {
			SetEvent(m_serverWake);
		}

		ULONGLONG tick = GetTickCount64();
		if (tick - lastHealthCheck >= SERVER_HEALTH_INTERVAL_MS) {
			lastHealthCheck = tick;
			checkServerHealth();
		}
	}

	// Nothing is withdrawn from here on; a network thread waiting for that
	// must not hold up the stop.
	SetEvent(m_eventPinRevokeDone);
	m_server.stop();
	setServerStatus(AP_SERVER_OFFLINE, AP_SERVER_ERROR_NONE);
}

void CSDLPlayer::startServer(const SServerRequest& request)
{
	// A request arriving from here on would only hold up stopping the running
	// receiver while it waits for an answer, so requests are refused until
	// that receiver is gone.
	cancelPinApproval(true);
	performPinRevoke();
	m_server.stop();
	allowPinRequests();

	int error = FG_SERVER_ERROR_OTHER;
	// The PIN is short-lived and memory-only; settings only remember
	// whether it is required at all.
	if (request.pinEnabled && !generateSessionAirPlayPin()) {
		DebugLogger::Write("startup", "could not generate the AirPlay session PIN");
	} else {
		if (!request.pinEnabled) {
			SecureZeroMemory(m_sessionAirPlayPin, sizeof(m_sessionAirPlayPin));
		}
		error = m_server.start(this, request.name[0] != '\0' ? request.name : NULL,
			request.pinEnabled ? m_sessionAirPlayPin : NULL,
			request.displayWidth, request.displayHeight, request.videoStreaming);
		if (error != FG_SERVER_OK) {
			DebugLogger::Write("startup", "the receiver did not start (error %d)", error);
		}
	}

	// Another request may have arrived meanwhile; it keeps the state at
	// "starting" until it has been handled too.
	CAutoLock oLock(m_mutexServer, "serverState");
	if (!m_serverStartRequested) {
		if (m_server.isRunning()) {
			setServerStatus(AP_SERVER_RUNNING, AP_SERVER_ERROR_NONE);
		} else {
			setServerStatus(AP_SERVER_OFFLINE, MapServerError(error));
		}
	}
}

// A receiver that lost its registration or its listening socket looks fine
// from here. Marking it offline lets the render thread's retry restart it.
void CSDLPlayer::checkServerHealth()
{
	if (!m_server.isRunning()) {
		return;
	}
	int health = m_server.health();
	if (health == FG_SERVER_OK) {
		return;
	}

	// A session that is still running is left alone; the restart would end it.
	bool sessionOpen;
	{
		CAutoLock oLock(m_mutexVideo, "healthSession");
		sessionOpen = m_netConnected;
	}
	if (sessionOpen) {
		return;
	}

	bool wentOffline = false;
	{
		CAutoLock oLock(m_mutexServer, "serverHealth");
		if (!m_serverStartRequested &&
			(InterlockedCompareExchange(&m_serverStatus, 0, 0) & 0xFF) == AP_SERVER_RUNNING) {
			setServerStatus(AP_SERVER_OFFLINE, MapServerError(health));
			wentOffline = true;
		}
	}
	if (wentOffline) {
		DebugLogger::Write("startup", "the receiver is no longer reachable (error %d)", health);
	}
}

void CSDLPlayer::setServerStatus(int state, int error)
{
	InterlockedExchange(&m_serverStatus, (LONG)(state | (error << 8)));
}

void CSDLPlayer::requestServerStart(bool pinEnabled, unsigned int displayWidth, unsigned int displayHeight,
	bool videoStreaming)
{
	{
		CAutoLock oLock(m_mutexServer, "requestServerStart");
		strncpy_s(m_serverRequest.name, sizeof(m_serverRequest.name), m_serverName, _TRUNCATE);
		m_serverRequest.pinEnabled = pinEnabled;
		m_serverRequest.displayWidth = displayWidth;
		m_serverRequest.displayHeight = displayHeight;
		m_serverRequest.videoStreaming = videoStreaming;
		m_serverStartRequested = true;
		m_remoteCommands = std::queue<std::string>();
		setServerStatus(AP_SERVER_STARTING, AP_SERVER_ERROR_NONE);
	}
	m_activePinEnabled = pinEnabled;
	m_activeDisplayWidth = displayWidth;
	m_activeDisplayHeight = displayHeight;
	m_activeVideoStreaming = videoStreaming;
	m_serverStartRequestTick = GetTickCount64();
	SetEvent(m_serverWake);
}

void CSDLPlayer::requestRemoteCommand(const char* command)
{
	{
		CAutoLock oLock(m_mutexServer, "requestRemoteCommand");
		// Each command can wait seconds for an unreachable sender; drop
		// presses beyond a few instead of queueing them all.
		if (m_remoteCommands.size() >= 4) {
			return;
		}
		m_remoteCommands.push(command);
	}
	SetEvent(m_serverWake);
}

void CSDLPlayer::setRemoteControlAvailable(bool available)
{
	InterlockedExchange(&m_remoteControlAvailable, available ? 1 : 0);
}

void CSDLPlayer::requestDisconnect()
{
	{
		CAutoLock oLock(m_mutexServer, "requestDisconnect");
		m_disconnectRequested = true;
		// Commands still queued for the sender would only delay it.
		m_remoteCommands = std::queue<std::string>();
	}
	SetEvent(m_serverWake);
}

void CSDLPlayer::stopServerThread()
{
	if (m_serverThread == NULL || m_serverStopTimedOut) {
		return;
	}
	{
		CAutoLock oLock(m_mutexServer, "stopServerThread");
		m_serverStopRequested = true;
		m_remoteCommands = std::queue<std::string>();
	}
	SetEvent(m_serverWake);

	// A hung Bonjour service can keep the thread inside a call indefinitely.
	// Give up after a while instead of hanging the exit; the owner then leaks
	// this object rather than freeing memory the thread still uses.
	if (WaitForSingleObject(m_serverThread, SERVER_STOP_TIMEOUT_MS) != WAIT_OBJECT_0) {
		DebugLogger::Write("shutdown", "the receiver did not stop in time");
		m_serverStopTimedOut = true;
		return;
	}
	CloseHandle(m_serverThread);
	m_serverThread = NULL;
}

bool CSDLPlayer::canDestroy() const
{
	return m_serverThread == NULL;
}

bool CSDLPlayer::isShuttingDown()
{
	return InterlockedCompareExchange(&m_shuttingDown, 0, 0) != 0;
}

double CSDLPlayer::qpcToMs(LONGLONG ticks) const
{
	return (double)ticks * 1000.0 / (double)m_qpcFreq.QuadPart;
}

void CSDLPlayer::requestRedraw()
{
	InterlockedExchange(&m_redrawRequested, 1);
}

DWORD WINAPI CSDLPlayer::renderThreadProc(LPVOID parameter)
{
	((CSDLPlayer*)parameter)->renderThread();
	return 0;
}

void CSDLPlayer::renderThread()
{
	if (!initRenderer()) {
		shutdownRenderer();
		return;
	}
	SetEvent(m_renderReady);
	loopEvents();
	shutdownRenderer();
}

// SDL subclasses this window and passes every message on to this procedure
// after its own handling.
LRESULT CALLBACK CSDLPlayer::videoWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_NCCREATE) {
		CREATESTRUCTW* create = (CREATESTRUCTW*)lParam;
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)create->lpCreateParams);
	}
	CSDLPlayer* player = (CSDLPlayer*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

	switch (message) {
	case WM_SETCURSOR:
		// SDL has already applied its cursor. DefWindowProc would ask the WPF
		// parent next, which resets it to the arrow.
		if (LOWORD(lParam) == HTCLIENT) {
			return TRUE;
		}
		break;
	case WM_KEYDOWN:
		// SDL only tracks keyboard focus for foreground windows, which a child
		// never is. Shortcuts are handled by the WPF window. Bit 30 is set
		// for the repeats of a key that is held down.
		if ((lParam & (1 << 30)) == 0 && player != NULL &&
			player->m_callbacks.keyDown != NULL && !player->isShuttingDown()) {
			int modifiers = (GetKeyState(VK_CONTROL) < 0 ? AP_MOD_CTRL : 0) |
				(GetKeyState(VK_SHIFT) < 0 ? AP_MOD_SHIFT : 0) |
				((GetKeyState(VK_MENU) < 0 || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)
					? AP_MOD_ALT : 0);
			player->m_callbacks.keyDown((int)wParam, modifiers);
		}
		return 0;
	case WM_LBUTTONDOWN:
		// SDL captures the mouse only for its keyboard focus window. Without
		// the capture a button released outside the view is never seen, and
		// the drag it belongs to would not end.
		SetCapture(hwnd);
		break;
	case WM_LBUTTONUP:
		if (player != NULL && GetCapture() == hwnd) {
			player->m_releasingCapture = true;
			ReleaseCapture();
			player->m_releasingCapture = false;
		}
		break;
	case WM_CAPTURECHANGED:
		// Something else took the mouse while the button was still down.
		if (player != NULL && !player->m_releasingCapture) {
			player->m_gestureCancelPending = true;
		}
		break;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool CSDLPlayer::initRenderer()
{
	// The child must match the DPI awareness of its WPF parent, otherwise
	// Windows refuses mixed-mode parenting.
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	// By default SDL keeps the display awake and the system timer at 1 ms for
	// as long as it is loaded. Both are only wanted during a session; see
	// updateScreenSaver and beginSession.
	SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
	SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER))
	{
		DebugLogger::Write("startup", "could not initialize SDL: %s", SDL_GetError());
		return false;
	}
	// Nothing takes dropped files or text.
	SDL_EventState(SDL_DROPFILE, SDL_DISABLE);
	SDL_EventState(SDL_DROPTEXT, SDL_DISABLE);
	m_panCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_SIZEALL);

	// Applies to every texture created from here on. The Direct3D renderers
	// only know nearest and linear filtering.
	SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");

	// Use JPEG/full-range color matrix for GPU YUV to RGB conversion
	// AirPlay sends full-range YUV (0-255); BT.709 mode assumes limited-range (16-235) causing oversaturation
	SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_JPEG);

	HINSTANCE instance = (HINSTANCE)&__ImageBase;
	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = videoWindowProc;
	windowClass.hInstance = instance;
	windowClass.hCursor = LoadCursorW(NULL, IDC_ARROW);
	windowClass.lpszClassName = VIDEO_WINDOW_CLASS;
	if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
		DebugLogger::Write("startup", "could not register the video window class (error %lu)", GetLastError());
		return false;
	}

	// Hidden until the WPF HwndHost shows it. WS_EX_NOPARENTNOTIFY keeps
	// creation and destruction from sending synchronous messages to the parent.
	m_hwnd = CreateWindowExW(WS_EX_NOPARENTNOTIFY, VIDEO_WINDOW_CLASS, L"",
		WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, 1, 1,
		m_topLevel, NULL, instance, this);
	if (m_hwnd == NULL) {
		DebugLogger::Write("startup", "could not create the video window (error %lu)", GetLastError());
		return false;
	}

	m_window = SDL_CreateWindowFrom(m_hwnd);
	if (m_window == NULL) {
		DebugLogger::Write("startup", "could not wrap the video window: %s", SDL_GetError());
		return false;
	}

	// Create GPU-accelerated renderer (no VSync - minimizes frame latency).
	// Prefer Direct3D 11: SDL's default Direct3D 9 renderer resets the device on
	// every resize, which drops the video texture and flashes black.
	SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
	m_renderer = SDL_CreateRenderer(m_window, -1, SDL_RENDERER_ACCELERATED);
	if (m_renderer == NULL) {
		DebugLogger::Write("startup", "Direct3D 11 renderer unavailable (%s); using the default", SDL_GetError());
		SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
		m_renderer = SDL_CreateRenderer(m_window, -1, SDL_RENDERER_ACCELERATED);
	}
	if (m_renderer == NULL) {
		DebugLogger::Write("startup", "could not create a renderer: %s", SDL_GetError());
		return false;
	}
	SDL_RendererInfo rendererInfo = {};
	if (SDL_GetRendererInfo(m_renderer, &rendererInfo) == 0 && rendererInfo.name != NULL) {
		strncpy_s(m_rendererName, sizeof(m_rendererName), rendererInfo.name, _TRUNCATE);
	}

	RECT client = {};
	GetClientRect(m_hwnd, &client);
	m_windowWidth = client.right - client.left;
	m_windowHeight = client.bottom - client.top;
	calculateDisplayRect();

	m_cleanFeed.Init(m_window, m_hwnd, m_topLevel);

	ApConfig config;
	{
		CAutoLock oLock(m_mutexConfig, "initConfig");
		config = m_config;
	}
	m_frameConfig = config;
	setServerName(config.deviceName);
	strncpy_s(m_pendingServerName, sizeof(m_pendingServerName), m_serverName, _TRUNCATE);
	m_activePinEnabled = m_pendingPinEnabled = config.pinEnabled != 0;
	m_activeVideoStreaming = m_pendingVideoStreaming = config.videoStreaming != 0;
	getAdvertisedDisplaySize(config, m_activeDisplayWidth, m_activeDisplayHeight);
	m_pendingDisplayWidth = m_activeDisplayWidth;
	m_pendingDisplayHeight = m_activeDisplayHeight;

	requestServerStart(m_activePinEnabled, m_activeDisplayWidth, m_activeDisplayHeight,
		m_activeVideoStreaming);
	// The UI reads the statistics as soon as start() returns.
	updateStatsSnapshot();
	return true;
}

void CSDLPlayer::shutdownRenderer()
{
	// Not set yet when initialization failed.
	InterlockedExchange(&m_shuttingDown, 1);

	// Stops the callback producers. If that timed out they can still call in:
	// every entry point checks m_shuttingDown under the lock that is taken
	// below before what it guards is released.
	stopServerThread();

	LONG audioEpoch;
	{
		CAutoLock oLock(m_mutexAudioDevice, "shutdownAudio");
		m_audioSessionOpen = false;
		audioEpoch = ++m_audioEpoch;
		closeAudioDevice();
	}
	discardQueuedAudio(audioEpoch, false);
	{
		CAutoLock oLock(m_mutexVideo, "shutdownVideo");
		m_netConnected = false;
		freeStagingBuffer();
	}

	stopPanning();
	closePerfLog();
	destroyVideoTexture();
	m_videoWidth = 0;
	m_videoHeight = 0;

	m_cleanFeed.Shutdown();

	if (m_renderer != NULL) {
		SDL_DestroyRenderer(m_renderer);
		m_renderer = NULL;
	}
	if (m_window != NULL) {
		SDL_DestroyWindow(m_window);
		m_window = NULL;
	}
	if (m_hwnd != NULL) {
		DestroyWindow(m_hwnd);
		m_hwnd = NULL;
	}

	if (m_panCursor != NULL) {
		SDL_FreeCursor(m_panCursor);
		m_panCursor = NULL;
	}
	if (m_bConnected) {
		m_bConnected = false;
		timeEndPeriod(1);
	}
	SDL_Quit();
}

void CSDLPlayer::setConfig(const ApConfig& config)
{
	{
		CAutoLock oLock(m_mutexConfig, "setConfig");
		m_config = config;
		m_config.deviceName[sizeof(m_config.deviceName) - 1] = '\0';
	}
	m_videoStream.setLocalVolume(config.localVolume);
	requestRedraw();
	SetEvent(m_renderWake);
}

int CSDLPlayer::rotate()
{
	LONG current;
	LONG next;
	do {
		current = InterlockedCompareExchange(&m_rotationAngle, 0, 0);
		next = (current + 90) % 360;
	} while (InterlockedCompareExchange(&m_rotationAngle, next, current) != current);
	SetEvent(m_renderWake);
	return (int)next;
}

void CSDLPlayer::resetView()
{
	InterlockedExchange(&m_zoomResetPending, 1);
	SetEvent(m_renderWake);
}

void CSDLPlayer::setCapturePrivacy(bool enabled)
{
	InterlockedExchange(&m_capturePrivacyActive, enabled ? 1 : 0);
	requestRedraw();
	SetEvent(m_renderWake);
}

void CSDLPlayer::getStats(ApStats* stats)
{
	CAutoLock oLock(m_mutexStats, "getStats");
	*stats = m_stats;
}

void CSDLPlayer::getMonitorSize(HWND window, unsigned int& width, unsigned int& height)
{
	HMONITOR monitor = window != NULL
		? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
		: MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFOEXW monitorInfo = {};
	monitorInfo.cbSize = sizeof(monitorInfo);
	DEVMODEW displayMode = {};
	displayMode.dmSize = sizeof(displayMode);
	if (monitor != NULL && GetMonitorInfoW(monitor, &monitorInfo) &&
		EnumDisplaySettingsW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &displayMode) &&
		displayMode.dmPelsWidth > 0 && displayMode.dmPelsHeight > 0) {
		width = displayMode.dmPelsWidth;
		height = displayMode.dmPelsHeight;
		return;
	}

	int systemWidth = GetSystemMetrics(SM_CXSCREEN);
	int systemHeight = GetSystemMetrics(SM_CYSCREEN);
	width = systemWidth > 0 ? (unsigned int)systemWidth : 1920U;
	height = systemHeight > 0 ? (unsigned int)systemHeight : 1080U;
}

bool CSDLPlayer::generateSessionAirPlayPin()
{
	unsigned int randomValue = 0;
	if (BCryptGenRandom(NULL, (PUCHAR)&randomValue, sizeof(randomValue),
		BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		SecureZeroMemory(m_sessionAirPlayPin, sizeof(m_sessionAirPlayPin));
		return false;
	}

	unsigned int pin = (randomValue % 9999U) + 1U;
	sprintf_s(m_sessionAirPlayPin, sizeof(m_sessionAirPlayPin), "%04u", pin);
	return true;
}

bool CSDLPlayer::requestPinApproval(const char* remoteAddress, const char* pin)
{
	if (m_callbacks.pinRequest == NULL || pin == NULL || strlen(pin) != 4) {
		return false;
	}

	LONG generation;
	LONG replacedGeneration = 0;
	bool replaced = false;
	{
		CAutoLock oLock(m_mutexPinApproval, "requestPinApproval");
		// A request that is still waiting for its answer keeps the prompt.
		if (m_pinRequestsBlocked || isShuttingDown() ||
			m_pinApprovalState == PIN_APPROVAL_WAITING) {
			return false;
		}
		if (m_pinApprovalState == PIN_APPROVAL_SHOWING_CODE) {
			replaced = true;
			replacedGeneration = m_pinApprovalGeneration;
		}
		m_pinApprovalState = PIN_APPROVAL_WAITING;
		generation = ++m_pinApprovalGeneration;
		m_pinAnnouncingGeneration = generation;
		ResetEvent(m_eventPinApproval);
	}

	if (replaced) {
		// The PIN on screen was allowed for an earlier request. That approval
		// ends here, before the user is asked about this one.
		if (m_callbacks.pinClosed != NULL && !isShuttingDown()) {
			m_callbacks.pinClosed((int)replacedGeneration);
		}
		requestPinRevoke();
	}

	if (!isShuttingDown()) {
		m_callbacks.pinRequest((int)generation,
			(remoteAddress != NULL && remoteAddress[0] != '\0') ? remoteAddress : "Unknown device",
			pin);
	}

	// Whoever ends a request leaves pinClosed to this thread until pinRequest
	// has returned, so the UI never gets the two in the wrong order.
	bool ended;
	{
		CAutoLock oLock(m_mutexPinApproval, "pinRequestAnnounced");
		if (m_pinAnnouncingGeneration == generation) {
			m_pinAnnouncingGeneration = 0;
		}
		ended = m_pinApprovalGeneration != generation ||
			m_pinApprovalState == PIN_APPROVAL_IDLE;
	}
	if (ended) {
		if (m_callbacks.pinClosed != NULL && !isShuttingDown()) {
			m_callbacks.pinClosed((int)generation);
		}
		return false;
	}

	WaitForSingleObject(m_eventPinApproval, PIN_APPROVAL_TIMEOUT_MS);

	bool approved = false;
	bool timedOut = false;
	{
		CAutoLock oLock(m_mutexPinApproval, "pinApprovalResult");
		if (m_pinApprovalGeneration == generation) {
			// The state decides, not how the wait ended: an Allow that arrived
			// just as the wait gave up still counts.
			approved = m_pinApprovalState == PIN_APPROVAL_SHOWING_CODE;
			if (m_pinApprovalState == PIN_APPROVAL_WAITING) {
				m_pinApprovalState = PIN_APPROVAL_IDLE;
				timedOut = true;
			}
		}
	}

	if (timedOut && m_callbacks.pinClosed != NULL && !isShuttingDown()) {
		m_callbacks.pinClosed((int)generation);
	}
	if (approved) {
		// The receiver records the approval when this returns. A withdrawal
		// that is still queued for an earlier PIN must be carried out first,
		// or it would take this approval with it.
		WaitForSingleObject(m_eventPinRevokeDone, PIN_REVOKE_WAIT_MS);

		// The PIN may have been closed again meanwhile; whoever closed it has
		// withdrawn the approval already, so it must not be recorded now.
		CAutoLock oLock(m_mutexPinApproval, "pinApprovalConfirmed");
		approved = m_pinApprovalGeneration == generation &&
			m_pinApprovalState == PIN_APPROVAL_SHOWING_CODE;
	}
	return approved;
}

bool CSDLPlayer::answerPinApproval(LONG generation, bool allow)
{
	CAutoLock oLock(m_mutexPinApproval, "answerPinApproval");
	if (m_pinApprovalState != PIN_APPROVAL_WAITING || m_pinApprovalGeneration != generation) {
		return false;
	}
	if (allow) {
		m_pinApprovalState = PIN_APPROVAL_SHOWING_CODE;
		m_pinShownTick = GetTickCount64();
	} else {
		m_pinApprovalState = PIN_APPROVAL_IDLE;
	}
	SetEvent(m_eventPinApproval);
	return true;
}

void CSDLPlayer::dismissPinApproval(LONG generation)
{
	bool wasShown;
	{
		CAutoLock oLock(m_mutexPinApproval, "dismissPinApproval");
		if (m_pinApprovalState == PIN_APPROVAL_IDLE || m_pinApprovalGeneration != generation) {
			return;
		}
		wasShown = m_pinApprovalState == PIN_APPROVAL_SHOWING_CODE;
		m_pinApprovalState = PIN_APPROVAL_IDLE;
		SetEvent(m_eventPinApproval);
	}
	if (wasShown) {
		requestPinRevoke();
	}
}

// Ends the current request or shown PIN because a sender connected or the
// receiver stops. With blockRequests further requests are refused until
// allowPinRequests(). Withdrawing the approval is left to the caller.
void CSDLPlayer::cancelPinApproval(bool blockRequests)
{
	LONG generation;
	bool closePrompt;
	{
		CAutoLock oLock(m_mutexPinApproval, "cancelPinApproval");
		if (blockRequests) {
			m_pinRequestsBlocked = true;
		}
		generation = m_pinApprovalGeneration;
		// A prompt that is still being announced is closed by its requester.
		closePrompt = m_pinApprovalState != PIN_APPROVAL_IDLE &&
			m_pinAnnouncingGeneration != generation;
		m_pinApprovalState = PIN_APPROVAL_IDLE;
		++m_pinApprovalGeneration;
		SetEvent(m_eventPinApproval);
	}

	if (closePrompt && m_callbacks.pinClosed != NULL && !isShuttingDown()) {
		m_callbacks.pinClosed((int)generation);
	}
}

void CSDLPlayer::allowPinRequests()
{
	CAutoLock oLock(m_mutexPinApproval, "allowPinRequests");
	m_pinRequestsBlocked = false;
}

bool CSDLPlayer::isPinApprovalActive()
{
	CAutoLock oLock(m_mutexPinApproval, "isPinApprovalActive");
	return m_pinApprovalState != PIN_APPROVAL_IDLE;
}

// The render thread (and then WPF) can still be catching up with a connection.
// Commit shutdown under the same lock that admits both sessions and PINs.
bool CSDLPlayer::updateIfIdle(DWORD idleMs, bool beginShutdown)
{
	CAutoLock oLock(m_mutexPinApproval, "updateIfIdle");
	if (isShuttingDown() || m_videoStream.isActive() || m_pinApprovalState != PIN_APPROVAL_IDLE ||
		m_idleSince == 0 || GetTickCount64() - m_idleSince < idleMs) {
		return false;
	}
	if (beginShutdown) {
		InterlockedExchange(&m_shuttingDown, 1);
	}
	return true;
}

// Render thread. A PIN nobody entered does not stay valid for good.
void CSDLPlayer::expirePinApproval()
{
	LONG generation;
	{
		CAutoLock oLock(m_mutexPinApproval, "expirePinApproval");
		if (m_pinApprovalState != PIN_APPROVAL_SHOWING_CODE ||
			GetTickCount64() - m_pinShownTick < PIN_SHOWN_TIMEOUT_MS) {
			return;
		}
		m_pinApprovalState = PIN_APPROVAL_IDLE;
		generation = m_pinApprovalGeneration;
	}
	if (m_callbacks.pinClosed != NULL && !isShuttingDown()) {
		m_callbacks.pinClosed((int)generation);
	}
	requestPinRevoke();
}

// The receiver belongs to the server thread, which withdraws the approvals.
void CSDLPlayer::requestPinRevoke()
{
	{
		CAutoLock oLock(m_mutexServer, "requestPinRevoke");
		m_pinRevokeRequested = true;
		ResetEvent(m_eventPinRevokeDone);
	}
	SetEvent(m_serverWake);
}

void CSDLPlayer::performPinRevoke()
{
	{
		CAutoLock oLock(m_mutexServer, "pinRevoke");
		m_pinRevokeRequested = false;
	}
	m_server.revokePinApproval();

	CAutoLock oLock(m_mutexServer, "pinRevokeDone");
	if (!m_pinRevokeRequested) {
		SetEvent(m_eventPinRevokeDone);
	}
}

void CSDLPlayer::setServerName(const char* serverName)
{
	if (serverName != NULL && strlen(serverName) > 0) {
		if (!CFgUtf8Utils::IsReceiverNameValid(serverName)) {
			serverName = "AirPlay Receiver";
		}
		strncpy_s(m_serverName, sizeof(m_serverName), serverName, _TRUNCATE);
	} else {
		m_serverName[0] = '\0';
	}
}

void CSDLPlayer::resetSenderVolume()
{
	// Until the sender reports its volume, play at the middle of its slider
	// (-15 dB) rather than half amplitude, which is close to full loudness.
	m_senderGain = powf(10.0f, AIRPLAY_MIN_DB / 2.0f / 20.0f);
	m_deviceVolumeNormalized = 0.5f;
}

// Network thread. The session is opened and closed here, at once, for
// everything the media callbacks touch; the render thread follows the record
// left under m_mutexVideo when it gets to it.
void CSDLPlayer::setConnected(bool connected, const char* deviceName)
{
	{
		CAutoLock oLock(m_mutexPinApproval, "sessionIdle");
		if (isShuttingDown()) {
			return;
		}
		m_idleSince = connected ? 0 : GetTickCount64();
	}
	if (connected) {
		// The sender is in; a prompt that is still up has served its purpose.
		cancelPinApproval(false);
	}

	LONG audioEpoch;
	{
		CAutoLock oLock(m_mutexAudioDevice, "audioSession");
		m_audioSessionOpen = connected;
		audioEpoch = ++m_audioEpoch;
		closeAudioDevice();
		m_audioOpenRetryTick = 0;
	}
	discardQueuedAudio(audioEpoch, true);
	if (!connected) {
		resetSenderVolume();
	}

	{
		CAutoLock oLock(m_mutexVideo, "videoSession");
		m_netConnected = connected;
		m_netVideoPaused = false;
		if (connected) {
			m_netSessionSerial++;
			strncpy_s(m_netDeviceName, sizeof(m_netDeviceName),
				deviceName != NULL ? deviceName : "", _TRUNCATE);
		}
		// Nothing staged for one session may reach the screen in another.
		freeStagingBuffer();
		m_qpcFrameLate = 0;
		m_totalFrames = 0;
		m_droppedFrames = 0;
		m_totalBytes = 0;
	}
	InterlockedExchange(&m_badFrameLogged, 0);
	SetEvent(m_renderWake);
}

void CSDLPlayer::setSenderPaused(bool paused)
{
	if (isShuttingDown()) {
		return;
	}
	{
		CAutoLock oLock(m_mutexVideo, "senderPaused");
		if (!m_netConnected || m_netVideoPaused == paused) {
			return;
		}
		m_netVideoPaused = paused;
		if (paused) {
			// The picture from before the pause must not come back on resume.
			m_yuvHasFrame = false;
			InterlockedExchange(&m_yuvReady, 0);
			m_qpcFrameArrival = 0;
			m_qpcFrameLate = 0;
		}
	}
	SetEvent(m_renderWake);
}

// Render thread. Brings the session this thread works with in line with what
// the network threads published. A session that came and went, or a pause
// that was resumed, between two passes is skipped.
void CSDLPlayer::applySessionState()
{
	bool connected;
	bool paused;
	LONG serial;
	char deviceName[sizeof(m_netDeviceName)];
	{
		CAutoLock oLock(m_mutexVideo, "sessionState");
		connected = m_netConnected;
		paused = m_netVideoPaused;
		serial = m_netSessionSerial;
		memcpy(deviceName, m_netDeviceName, sizeof(deviceName));
		m_statTotalFrames = m_totalFrames;
		m_statDroppedFrames = m_droppedFrames;
		m_statTotalBytes = m_totalBytes;
	}

	if (m_bConnected && (!connected || serial != m_sessionSerial)) {
		endSession();
	}
	if (connected && !m_bConnected) {
		m_sessionSerial = serial;
		beginSession(deviceName);
	}
	if (m_bConnected && paused != m_senderPaused) {
		applySenderPaused(paused);
	}
}

void CSDLPlayer::beginSession(const char* deviceName)
{
	m_bConnected = true;
	m_senderPaused = false;
	m_videoShown = false;
	m_videoReadyPending = true;
	m_videoTextureHasFrame = false;
	m_videoRetryTick = 0;
	m_cleanFeed.InvalidateVideoTexture();
	strncpy_s(m_connectedDeviceName, sizeof(m_connectedDeviceName), deviceName, _TRUNCATE);
	m_connectionStartTick = GetTickCount64();
	InterlockedExchange(&m_zoomResetPending, 1);
	resetSessionStatistics();
	// Frame pacing needs finer waits than the default 15.6 ms timer tick.
	timeBeginPeriod(1);
	openPerfLog();
	// The first frame can be staged before this thread learns of the session.
	rearmStagedFrame();
	requestRedraw();

	if (m_callbacks.connectionChanged != NULL && !isShuttingDown()) {
		m_callbacks.connectionChanged(1, m_connectedDeviceName);
	}
}

void CSDLPlayer::endSession()
{
	m_bConnected = false;
	m_senderPaused = false;
	m_videoShown = false;
	m_videoReadyPending = false;
	destroyVideoTexture();
	m_videoWidth = 0;
	m_videoHeight = 0;
	m_cleanFeed.InvalidateVideoTexture();
	m_cleanFeed.Hide();
	closePerfLog();
	m_connectionStartTick = 0;
	InterlockedExchange(&m_zoomResetPending, 1);
	resetSessionStatistics();
	timeEndPeriod(1);
	requestRedraw();

	// The last sender name is kept after a disconnect for the UI's notice.
	if (m_callbacks.connectionChanged != NULL && !isShuttingDown()) {
		m_callbacks.connectionChanged(0, m_connectedDeviceName);
	}
}

// The session stays as it is: audio, statistics, zoom and rotation go on.
void CSDLPlayer::applySenderPaused(bool paused)
{
	m_senderPaused = paused;
	m_videoShown = false;
	m_videoReadyPending = true;
	if (paused) {
		m_videoTextureHasFrame = false;
		m_cleanFeed.InvalidateVideoTexture();
		m_cleanFeed.Hide();
	} else {
		rearmStagedFrame();
	}
	requestRedraw();

	if (m_callbacks.senderPausedChanged != NULL && !isShuttingDown()) {
		m_callbacks.senderPausedChanged(paused ? 1 : 0);
	}
}

// The display may sleep unless video is on screen.
void CSDLPlayer::updateScreenSaver()
{
	const bool videoOnScreen = m_bConnected && !m_senderPaused && m_videoShown &&
		IsWindowVisible(m_hwnd) && !IsIconic(m_topLevel);
	if (videoOnScreen == m_screenSaverDisabled) {
		return;
	}
	m_screenSaverDisabled = videoOnScreen;
	if (videoOnScreen) {
		SDL_DisableScreenSaver();
	} else {
		SDL_EnableScreenSaver();
	}
}

void CSDLPlayer::resetSessionStatistics()
{
	m_currentFPS = 0.0f;
	m_currentBitrateMbps = 0.0f;
	m_displayFPS = 0.0f;
	m_displayFrameCount = 0;
	m_frameTimeMs = 0.0f;
	m_latencyMs = 0.0f;
	memset(m_perfFps, 0, sizeof(m_perfFps));
	memset(m_perfDisplayFps, 0, sizeof(m_perfDisplayFps));
	memset(m_perfFrameTime, 0, sizeof(m_perfFrameTime));
	memset(m_perfLatency, 0, sizeof(m_perfLatency));
	memset(m_perfBitrate, 0, sizeof(m_perfBitrate));
	memset(m_perfAudioQueue, 0, sizeof(m_perfAudioQueue));
	m_perfIdx = 0;
	m_perfAccumFrameTime = 0.0f;
	m_perfAccumLatency = 0.0f;
	m_perfAccumLatencyCount = 0;
	m_perfAccumCount = 0;
	m_qpcPerfLastUpdate.QuadPart = 0;
	m_qpcPerfLogStart.QuadPart = 0;
	m_qpcLastNewFrame.QuadPart = 0;
}

// A row per rendered frame is only useful for diagnosis, so each session's CSV
// sits next to the --debug log.
void CSDLPlayer::openPerfLog()
{
	if (!DebugLogger::Enabled()) {
		return;
	}
	std::wstring perfPath = DebugLogger::WidePath();
	size_t extension = perfPath.rfind(L".log");
	if (extension != std::wstring::npos) {
		perfPath.erase(extension);
	}
	wchar_t suffix[32];
	swprintf_s(suffix, L"-perf-%u.csv", ++m_perfLogSession);
	perfPath += suffix;
	m_filePerfLog = _wfopen(perfPath.c_str(), L"w");
	if (m_filePerfLog) {
		fprintf(m_filePerfLog,
			"time_ms,frame_time_ms,source_fps,latency_ms,new_frame,video_w,video_h,bitrate_mbps,total_frames,dropped_frames,audio_queue,audio_underruns\n");
		fflush(m_filePerfLog);
	}
}

void CSDLPlayer::closePerfLog()
{
	if (m_filePerfLog != NULL) {
		fclose(m_filePerfLog);
		m_filePerfLog = NULL;
	}
}

void CSDLPlayer::applyReceiverSettings()
{
	// Apply receiver identity/security changes together. The PIN itself is
	// generated in memory on every restart and is never persisted.
	const char* desiredName = CFgUtf8Utils::IsReceiverNameValid(m_frameConfig.deviceName)
		? m_frameConfig.deviceName : m_serverName;
	bool desiredPinEnabled = m_frameConfig.pinEnabled != 0;
	bool desiredVideoStreaming = m_frameConfig.videoStreaming != 0;
	unsigned int desiredDisplayWidth = 0;
	unsigned int desiredDisplayHeight = 0;
	getAdvertisedDisplaySize(m_frameConfig, desiredDisplayWidth, desiredDisplayHeight);
	bool settingsDiffer = strcmp(desiredName, m_serverName) != 0 ||
		desiredPinEnabled != m_activePinEnabled ||
		desiredDisplayWidth != m_activeDisplayWidth ||
		desiredDisplayHeight != m_activeDisplayHeight ||
		desiredVideoStreaming != m_activeVideoStreaming;
	// A restart ends whatever is playing.
	const bool inUse = m_bConnected || m_videoStream.isActive();
	ULONGLONG tick = GetTickCount64();

	if (!settingsDiffer) {
		m_receiverSettingsPendingRestart = false;
	} else if (!m_receiverSettingsPendingRestart ||
		strcmp(desiredName, m_pendingServerName) != 0 ||
		desiredPinEnabled != m_pendingPinEnabled ||
		desiredDisplayWidth != m_pendingDisplayWidth ||
		desiredDisplayHeight != m_pendingDisplayHeight ||
		desiredVideoStreaming != m_pendingVideoStreaming) {
		strncpy_s(m_pendingServerName, sizeof(m_pendingServerName), desiredName, _TRUNCATE);
		m_pendingPinEnabled = desiredPinEnabled;
		m_pendingDisplayWidth = desiredDisplayWidth;
		m_pendingDisplayHeight = desiredDisplayHeight;
		m_pendingVideoStreaming = desiredVideoStreaming;
		m_receiverSettingsChangeTick = tick;
		m_receiverSettingsPendingRestart = true;
	}

	// A restart would take the PIN prompt away from a sender that is about to
	// connect, so it waits until the prompt is gone.
	if (m_receiverSettingsPendingRestart && !inUse &&
		tick - m_receiverSettingsChangeTick >= RECEIVER_SETTINGS_DEBOUNCE_MS &&
		!isPinApprovalActive()) {
		setServerName(m_pendingServerName);
		requestServerStart(m_pendingPinEnabled, m_pendingDisplayWidth, m_pendingDisplayHeight,
			m_pendingVideoStreaming);
		m_receiverSettingsPendingRestart = false;
		InterlockedExchange(&m_restartRequested, 0);
	}

	// An explicit restart (after Bonjour restarts) re-registers the receiver
	// with its current settings.
	if (!inUse && InterlockedExchange(&m_restartRequested, 0) == 1) {
		requestServerStart(m_activePinEnabled, m_activeDisplayWidth, m_activeDisplayHeight,
			m_activeVideoStreaming);
	}

	// A registration that failed while Bonjour was busy or restarting, or
	// that was lost since, is retried on its own instead of leaving the
	// receiver offline.
	if (!inUse &&
		(InterlockedCompareExchange(&m_serverStatus, 0, 0) & 0xFF) == AP_SERVER_OFFLINE &&
		tick - m_serverStartRequestTick >= SERVER_RETRY_INTERVAL_MS) {
		requestServerStart(m_activePinEnabled, m_activeDisplayWidth, m_activeDisplayHeight,
			m_activeVideoStreaming);
	}
}

void CSDLPlayer::requestRestart()
{
	InterlockedExchange(&m_restartRequested, 1);
	SetEvent(m_renderWake);
}

void CSDLPlayer::applyQualityPreset(int preset)
{
	if (preset == m_appliedQualityPreset) {
		return;
	}
	m_appliedQualityPreset = preset;
	switch (preset) {
	case QUALITY_GOOD:
		m_frameIntervalMs = 1000.0 / 30.0;
		m_targetFps = 30.0f;
		break;
	case QUALITY_FAST:
		m_frameIntervalMs = 0.0;
		m_targetFps = 60.0f;
		break;
	case QUALITY_BALANCED:
	default:
		m_frameIntervalMs = 1000.0 / 60.0;
		m_targetFps = 60.0f;
		break;
	}
}

void CSDLPlayer::resetGesture()
{
	stopPanning();
	m_bLeftButtonDown = false;
	m_bPanMoved = false;
	m_leftClickCount = 0;
}

bool CSDLPlayer::isCursorOverView() const
{
	if (m_hwnd == NULL || !IsWindowVisible(m_hwnd)) {
		return false;
	}
	POINT cursor = {};
	RECT bounds = {};
	return GetCursorPos(&cursor) && GetWindowRect(m_hwnd, &bounds) &&
		PtInRect(&bounds, cursor);
}

// How often the picture is redrawn without a new frame; 0 for never.
double CSDLPlayer::refreshIntervalMs() const
{
	if (!m_bConnected || m_senderPaused || !m_videoShown) {
		return 0.0;
	}
	return m_cleanFeed.IsEnabled() ? CLEAN_FEED_REFRESH_MS : VIDEO_REFRESH_MS;
}

void CSDLPlayer::loopEvents()
{
	SDL_Event event;
	bool redrawPending = true;
	LONGLONG qpcLastRender = 0;

	// Initialize cursor hide timer
	m_lastMouseMoveTime = GetTickCount64();

	while (InterlockedCompareExchange(&m_quitRequested, 0, 0) == 0) {
		QueryPerformanceCounter(&m_qpcFrameStart);

		{
			CAutoLock oLock(m_mutexConfig, "frameConfig");
			m_frameConfig = m_config;
		}
		int localVolume = m_frameConfig.localVolume;
		if (localVolume < 0) localVolume = 0;
		if (localVolume > 100) localVolume = 100;
		m_localVolume = (int)(localVolume / 100.0f * SDL_MIX_MAXVOLUME);

		// The clean-feed target is intentionally a separate SDL window. It
		// must never feed input or resize notifications into the video view.
		const Uint32 mainWindowId = m_window != NULL ? SDL_GetWindowID(m_window) : 0;
		while (SDL_PollEvent(&event)) {
			if (!IsEventForDifferentWindow(event, mainWindowId)) {
				handleEvent(event);
			}
		}
		if (m_gestureCancelPending) {
			m_gestureCancelPending = false;
			resetGesture();
		}

		applySessionState();

		// Connection changes and the UI request view resets; geometry is only
		// touched by the render thread.
		if (InterlockedExchange(&m_zoomResetPending, 0) == 1) {
			InterlockedExchange(&m_rotationAngle, 0);
			resetZoom();
			m_appliedRotation = 0;
			calculateDisplayRect();
		}
		LONG requestedRotation = InterlockedCompareExchange(&m_rotationAngle, 0, 0);
		if (requestedRotation != m_appliedRotation) {
			m_appliedRotation = requestedRotation;
			calculateDisplayRect();
		}

		m_cleanFeed.ApplySettings(m_frameConfig.screenCast != 0);
		applyQualityPreset(m_frameConfig.quality);

		ULONGLONG tick = GetTickCount64();
		if (tick - m_housekeepingTick >= HOUSEKEEPING_INTERVAL_MS) {
			m_housekeepingTick = tick;
			applyReceiverSettings();
			expirePinApproval();
			uploadCleanFeedFrame();
		}

		// Draw when a staged frame may go on screen, when the view asked for
		// it, or when the regular refresh is due. Nothing is drawn otherwise.
		LARGE_INTEGER qpcNow;
		QueryPerformanceCounter(&qpcNow);
		const bool videoActive = m_bConnected && !m_senderPaused;
		double sinceRenderMs = qpcLastRender != 0
			? qpcToMs(qpcNow.QuadPart - qpcLastRender) : MIN_REDRAW_INTERVAL_MS;
		if (InterlockedExchange(&m_redrawRequested, 0) != 0) {
			redrawPending = true;
		}
		double refreshMs = refreshIntervalMs();
		double frameWaitMs = 0.0;
		const bool frameDue = videoActive &&
			InterlockedCompareExchange(&m_yuvReady, 0, 0) == 1 &&
			isStagedFrameDue(qpcNow, frameWaitMs);
		if (frameDue ||
			(redrawPending && sinceRenderMs >= MIN_REDRAW_INTERVAL_MS) ||
			(refreshMs > 0.0 && sinceRenderMs >= refreshMs)) {
			renderFrame(frameDue);
			redrawPending = false;
			QueryPerformanceCounter(&qpcNow);
			qpcLastRender = qpcNow.QuadPart;
			sinceRenderMs = 0.0;
			refreshMs = refreshIntervalMs();
		}

		updateScreenSaver();

		// Hide the pointer only over an idle, unobstructed cast.
		bool allowCursorHide = m_bConnected && !m_bPanning && isCursorOverView();
		if (allowCursorHide && !m_bCursorHidden &&
			GetTickCount64() - m_lastMouseMoveTime >= CURSOR_HIDE_DELAY_MS) {
			m_bCursorHidden = true;
			SDL_ShowCursor(SDL_DISABLE);
		} else if (!allowCursorHide && m_bCursorHidden) {
			m_bCursorHidden = false;
			SDL_ShowCursor(SDL_ENABLE);
		}
		if (m_bPanning && m_panCursor != NULL) {
			SDL_SetCursor(m_panCursor);
		}

		samplePerformance();
		updateStatsSnapshot();

		// Sleep until the next thing is due. A staged frame, a change of the
		// session, a UI command or a window message ends the wait early.
		double waitMs = refreshMs > 0.0 ? refreshMs - sinceRenderMs
			: (m_bConnected ? SESSION_IDLE_WAIT_MS : IDLE_WAIT_MS);
		if (redrawPending && MIN_REDRAW_INTERVAL_MS - sinceRenderMs < waitMs) {
			waitMs = MIN_REDRAW_INTERVAL_MS - sinceRenderMs;
		}
		if (videoActive && InterlockedCompareExchange(&m_yuvReady, 0, 0) == 1) {
			QueryPerformanceCounter(&qpcNow);
			frameWaitMs = 0.0;
			if (isStagedFrameDue(qpcNow, frameWaitMs)) {
				frameWaitMs = 0.0;
			}
			if (frameWaitMs < waitMs) {
				waitMs = frameWaitMs;
			}
		}
		// Raised by the renderers while drawing; they should not wait.
		if (SDL_HasEvent(SDL_RENDER_TARGETS_RESET) || SDL_HasEvent(SDL_RENDER_DEVICE_RESET)) {
			waitMs = 0.0;
		}
		// The input queue is shared with the UI thread (see
		// WaitServicingSentMessages). Waiting with MWMO_INPUTAVAILABLE would
		// return at once for as long as input that only the UI thread can take
		// sits in it. So this thread's own messages are looked for first, and
		// the wait then only ends on input that arrives after that.
		MSG pending;
		if (waitMs > 0.0 && !PeekMessageW(&pending, NULL, 0, 0, PM_NOREMOVE)) {
			MsgWaitForMultipleObjectsEx(1, &m_renderWake, (DWORD)ceil(waitMs), QS_ALLINPUT, 0);
		}
	}
}

void CSDLPlayer::handleEvent(const SDL_Event& event)
{
	// Track pointer activity for cursor auto-hide.
	if (event.type == SDL_MOUSEMOTION || event.type == SDL_MOUSEWHEEL ||
		event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) {
		m_lastMouseMoveTime = GetTickCount64();
		if (m_bCursorHidden) {
			m_bCursorHidden = false;
			SDL_ShowCursor(SDL_ENABLE);
		}
	}

	switch (event.type) {
	case SDL_WINDOWEVENT: {
		if (event.window.event == SDL_WINDOWEVENT_RESIZED ||
			event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
			int newW = event.window.data1;
			int newH = event.window.data2;
			if (newW >= 100 && newH >= 100) {
				// Renderer scaling can change across resize/DPI transitions. End
				// the gesture so its next delta cannot mix coordinate spaces.
				resetGesture();
				m_windowWidth = newW;
				m_windowHeight = newH;
				calculateDisplayRect();
			}
			requestRedraw();
		}
		else if (event.window.event == SDL_WINDOWEVENT_EXPOSED ||
			event.window.event == SDL_WINDOWEVENT_SHOWN) {
			requestRedraw();
		}
		break;
	}
	case SDL_MOUSEBUTTONDOWN: {
		if (event.button.button != SDL_BUTTON_LEFT) {
			break;
		}

		// A child window only receives wheel and key input while focused.
		SetFocus(m_hwnd);

		float rendererX = 0.0f;
		float rendererY = 0.0f;
		windowToRendererCoordinates((float)event.button.x, (float)event.button.y,
			rendererX, rendererY);

		stopPanning();
		m_bLeftButtonDown = true;
		m_bPanMoved = false;
		m_leftClickCount = event.button.clicks;
		m_panStartX = rendererX;
		m_panStartY = rendererY;
		m_panLastX = rendererX;
		m_panLastY = rendererY;

		SDL_Rect videoBounds = calculateZoomedVideoBounds();
		bool overVideo = rendererX >= (float)videoBounds.x &&
			rendererX < (float)(videoBounds.x + videoBounds.w) &&
			rendererY >= (float)videoBounds.y &&
			rendererY < (float)(videoBounds.y + videoBounds.h);
		if (overVideo && m_bConnected && m_videoTexture != NULL &&
			m_videoWidth > 0 && m_videoHeight > 0 &&
			m_zoomLevel > MIN_VIDEO_ZOOM + 0.0001f) {
			m_bPanning = true;
			if (m_panCursor != NULL) SDL_SetCursor(m_panCursor);
		}
		break;
	}
	case SDL_MOUSEMOTION: {
		if (!m_bLeftButtonDown) {
			break;
		}

		float rendererX = 0.0f;
		float rendererY = 0.0f;
		windowToRendererCoordinates((float)event.motion.x, (float)event.motion.y,
			rendererX, rendererY);

		float totalX = rendererX - m_panStartX;
		float totalY = rendererY - m_panStartY;
		if (m_bPanning) {
			if ((event.motion.state & SDL_BUTTON_LMASK) == 0) {
				stopPanning();
				m_bLeftButtonDown = false;
				m_leftClickCount = 0;
				break;
			}
		}

		bool crossedDragThreshold = totalX * totalX + totalY * totalY >=
			VIDEO_PAN_DRAG_THRESHOLD * VIDEO_PAN_DRAG_THRESHOLD;
		if (!m_bPanMoved && crossedDragThreshold) {
			m_bPanMoved = true;
			if (m_bPanning) {
				// Apply the full displacement once the gesture is intentional,
				// avoiding click jitter without losing the first drag pixels.
				applyDragPan(totalX, totalY);
				m_panLastX = rendererX;
				m_panLastY = rendererY;
			}
		} else if (m_bPanning && m_bPanMoved) {
			float deltaX = rendererX - m_panLastX;
			float deltaY = rendererY - m_panLastY;
			m_panLastX = rendererX;
			m_panLastY = rendererY;
			applyDragPan(deltaX, deltaY);
		}
		break;
	}
	case SDL_MOUSEBUTTONUP: {
		if (event.button.button != SDL_BUTTON_LEFT) {
			break;
		}

		if (m_bLeftButtonDown) {
			float rendererX = 0.0f;
			float rendererY = 0.0f;
			windowToRendererCoordinates((float)event.button.x, (float)event.button.y,
				rendererX, rendererY);
			float totalX = rendererX - m_panStartX;
			float totalY = rendererY - m_panStartY;
			if (totalX * totalX + totalY * totalY >=
				VIDEO_PAN_DRAG_THRESHOLD * VIDEO_PAN_DRAG_THRESHOLD) {
				m_bPanMoved = true;
			}
		}

		// Every second click of a run toggles again, not just the first pair.
		bool doubleClicked = m_bLeftButtonDown && !m_bPanMoved &&
			m_leftClickCount >= 2 && m_leftClickCount % 2 == 0;
		resetGesture();

		if (doubleClicked && m_callbacks.doubleClick != NULL && !isShuttingDown()) {
			m_callbacks.doubleClick();
		}
		break;
	}
	case SDL_RENDER_TARGETS_RESET: {
		// D3D9 reports this after a resize reset. Re-upload the latest CPU
		// frame so all three YUV planes and the cached draw state are current.
		if (m_videoTexture != NULL && m_videoTextureHasFrame) {
			m_videoTextureHasFrame = false;
			rearmStagedFrame();
		}
		m_cleanFeed.HandleRendererReset();
		requestRedraw();
		break;
	}
	case SDL_RENDER_DEVICE_RESET: {
		// Every texture is gone; the next upload creates the video texture again.
		destroyVideoTexture();
		rearmStagedFrame();
		m_cleanFeed.HandleRendererReset();
		requestRedraw();
		break;
	}
	case SDL_MOUSEWHEEL: {
		if (m_bConnected && m_videoTexture != NULL && m_videoWidth > 0 && m_videoHeight > 0) {
			float wheelDelta = event.wheel.preciseY;
			if (wheelDelta == 0.0f) {
				wheelDelta = (float)event.wheel.y;
			}
			if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
				wheelDelta = -wheelDelta;
			}

			// Keep pointer anchoring correct when window and renderer pixels differ.
			float mouseX = 0.0f;
			float mouseY = 0.0f;
			windowToRendererCoordinates((float)event.wheel.mouseX,
				(float)event.wheel.mouseY, mouseX, mouseY);

			applyWheelZoom(wheelDelta, mouseX, mouseY);
		}
		break;
	}
	case SDL_AUDIODEVICEREMOVED: {
		if (event.adevice.iscapture == 0) {
			closeRemovedAudioDevice(event.adevice.which);
		}
		break;
	}
	}
}

// Whether the staged frame may go on screen now. If not, waitMs is the time
// until it may.
bool CSDLPlayer::isStagedFrameDue(const LARGE_INTEGER& now, double& waitMs)
{
	ULONGLONG tick = GetTickCount64();
	if (tick < m_videoRetryTick) {
		waitMs = (double)(m_videoRetryTick - tick);
		return false;
	}
	// The first frame is never held back, and neither is any frame when the
	// preset does not pace them.
	if (m_frameIntervalMs <= 0.0 || !m_videoTextureHasFrame || m_qpcLastNewFrame.QuadPart == 0) {
		return true;
	}
	double remainingMs = m_frameIntervalMs * FRAME_INTERVAL_TOLERANCE -
		qpcToMs(now.QuadPart - m_qpcLastNewFrame.QuadPart);
	if (remainingMs <= 0.0) {
		return true;
	}
	waitMs = remainingMs;
	return false;
}

void CSDLPlayer::renderFrame(bool uploadDue)
{
	bool announceVideoReady = false;
	LONGLONG frameArrivalQpc = 0;  // For latency measurement

	// 1. Clear renderer to black
	SDL_SetRenderDrawColor(m_renderer, 0, 0, 0, 255);
	SDL_RenderClear(m_renderer);

	// 2. Take over the staged frame. Pacing happened before: frames that
	// arrive faster than the preset shows them replace each other while
	// staged, and the latest one is uploaded here.
	if (uploadDue && uploadStagedFrame(frameArrivalQpc)) {
		m_videoShown = true;
		if (m_videoReadyPending) {
			m_videoReadyPending = false;
			announceVideoReady = true;
		}
	}

	// 3. Render video texture (GPU handles scaling)
	const bool showVideo = m_bConnected && !m_senderPaused;
	if (showVideo && m_videoTexture != NULL && m_videoTextureHasFrame) {
		if (SDL_RenderCopyEx(m_renderer, m_videoTexture, NULL, &m_displayRect,
			(double)m_appliedRotation, NULL, SDL_FLIP_NONE) != 0) {
			DebugLogger::Write("video", "SDL_RenderCopyEx failed: %s", SDL_GetError());
			m_videoTextureHasFrame = false;
			m_videoRetryTick = GetTickCount64() + VIDEO_RETRY_MS;
			rearmStagedFrame();
		}
	}

	// Capture-only privacy keeps the local receiver visible while forcing the
	// separate clean-feed capture target to a safe black frame.
	if (m_cleanFeed.IsEnabled()) {
		int renderWidth = m_windowWidth;
		int renderHeight = m_windowHeight;
		int outputWidth = 0;
		int outputHeight = 0;
		if (SDL_GetRendererOutputSize(m_renderer, &outputWidth, &outputHeight) == 0 &&
			outputWidth > 0 && outputHeight > 0) {
			renderWidth = outputWidth;
			renderHeight = outputHeight;
		}
		bool viewVisible = IsWindowVisible(m_hwnd) != FALSE;
		bool minimized = IsIconic(m_topLevel) != FALSE;
		m_cleanFeed.Render(m_displayRect,
			calculateScreenCastCaptureBounds(m_frameConfig.screenCastCrop != 0),
			renderWidth, renderHeight, (int)m_appliedRotation,
			showVideo, viewVisible, minimized,
			InterlockedCompareExchange(&m_capturePrivacyActive, 0, 0) != 0);
	}

	// 4. Present (no VSync - immediate display for lowest latency)
	SDL_RenderPresent(m_renderer);

	// The UI keeps its connecting screen up until this first frame is shown.
	if (announceVideoReady && m_callbacks.videoSizeChanged != NULL && !isShuttingDown()) {
		m_callbacks.videoSizeChanged(m_videoWidth, m_videoHeight);
	}

	// 5. Accumulate performance metrics; samplePerformance averages them
	LARGE_INTEGER qpcNow;
	QueryPerformanceCounter(&qpcNow);

	double frameTimeMs = qpcToMs(qpcNow.QuadPart - m_qpcFrameStart.QuadPart);
	m_perfAccumFrameTime += (float)frameTimeMs;

	// Decode-to-display latency this frame
	double latencyMs = 0.0;
	if (frameArrivalQpc > 0) {
		latencyMs = qpcToMs(qpcNow.QuadPart - frameArrivalQpc);
		if (latencyMs >= 0.0 && latencyMs < 1000.0) {
			m_perfAccumLatency += (float)latencyMs;
			m_perfAccumLatencyCount++;
		} else {
			latencyMs = 0.0;
		}
	}
	m_perfAccumCount++;

	// 6. Write per-frame CSV log (every render frame while connected)
	if (m_filePerfLog != NULL && m_bConnected) {
		if (m_qpcPerfLogStart.QuadPart == 0) {
			m_qpcPerfLogStart = qpcNow;
		}
		double timeSinceStartMs = qpcToMs(qpcNow.QuadPart - m_qpcPerfLogStart.QuadPart);

		int audioQueueSize = 0;
		int audioUnderruns = 0;
		{
			CAutoLock oLock(m_mutexAudio, "perfLog");
			audioQueueSize = (int)m_queueAudio.size();
			audioUnderruns = m_audioUnderrunCount;
		}

		fprintf(m_filePerfLog,
			"%.3f,%.3f,%.1f,%.3f,%d,%d,%d,%.2f,%llu,%llu,%d,%d\n",
			timeSinceStartMs,
			frameTimeMs,
			m_currentFPS,
			latencyMs,
			(frameArrivalQpc > 0) ? 1 : 0,
			m_videoWidth, m_videoHeight,
			m_currentBitrateMbps,
			m_statTotalFrames, m_statDroppedFrames,
			audioQueueSize,
			audioUnderruns);
	}
}

// Once a second: rates from the counters, and one sample for each graph. This
// runs whether or not frames arrive, so a stalled stream reads as zero.
void CSDLPlayer::samplePerformance()
{
	LARGE_INTEGER qpcNow;
	QueryPerformanceCounter(&qpcNow);
	if (m_qpcPerfLastUpdate.QuadPart == 0) {
		m_qpcPerfLastUpdate = qpcNow;
		m_lastSampleFrames = m_statTotalFrames;
		m_lastSampleBytes = m_statTotalBytes;
		m_displayFrameCount = 0;
		return;
	}
	double elapsedSec = qpcToMs(qpcNow.QuadPart - m_qpcPerfLastUpdate.QuadPart) / 1000.0;
	if (elapsedSec < 1.0) {
		return;
	}

	// The counters start again with every session.
	unsigned long long frames = m_statTotalFrames >= m_lastSampleFrames
		? m_statTotalFrames - m_lastSampleFrames : m_statTotalFrames;
	unsigned long long bytes = m_statTotalBytes >= m_lastSampleBytes
		? m_statTotalBytes - m_lastSampleBytes : m_statTotalBytes;
	m_lastSampleFrames = m_statTotalFrames;
	m_lastSampleBytes = m_statTotalBytes;
	m_currentFPS = (float)((double)frames / elapsedSec);
	m_currentBitrateMbps = (float)((double)bytes * 8.0 / (elapsedSec * 1000000.0));
	m_displayFPS = (float)((double)m_displayFrameCount / elapsedSec);
	m_displayFrameCount = 0;
	m_frameTimeMs = m_perfAccumCount > 0 ? m_perfAccumFrameTime / (float)m_perfAccumCount : 0.0f;
	m_latencyMs = m_perfAccumLatencyCount > 0
		? m_perfAccumLatency / (float)m_perfAccumLatencyCount : 0.0f;

	int audioQueueSize = 0;
	{
		CAutoLock oLock(m_mutexAudio, "perfAudioQueue");
		audioQueueSize = (int)m_queueAudio.size();
	}

	m_perfFps[m_perfIdx] = m_currentFPS;
	m_perfDisplayFps[m_perfIdx] = m_displayFPS;
	m_perfFrameTime[m_perfIdx] = m_frameTimeMs;
	m_perfLatency[m_perfIdx] = m_latencyMs;
	m_perfBitrate[m_perfIdx] = m_currentBitrateMbps;
	m_perfAudioQueue[m_perfIdx] = (float)audioQueueSize;
	m_perfIdx = (m_perfIdx + 1) % PERF_HISTORY;
	m_perfAccumFrameTime = 0.0f;
	m_perfAccumLatency = 0.0f;
	m_perfAccumLatencyCount = 0;
	m_perfAccumCount = 0;
	m_qpcPerfLastUpdate = qpcNow;

	// Flush CSV log every second so data isn't lost on crash
	if (m_filePerfLog != NULL) {
		fflush(m_filePerfLog);
	}
}

void CSDLPlayer::updateStatsSnapshot()
{
	int audioQueueNow = 0;
	int audioUnderruns = 0;
	int audioDropped = 0;
	float peakLevel = 0.0f;
	{
		CAutoLock oLock(m_mutexAudio, "statsAudioQueue");
		audioQueueNow = (int)m_queueAudio.size();
		audioUnderruns = m_audioUnderrunCount;
		audioDropped = m_audioDroppedFrames;
		peakLevel = m_peakLevel;
	}
	const LONG serverStatus = InterlockedCompareExchange(&m_serverStatus, 0, 0);

	CAutoLock oLock(m_mutexStats, "updateStats");
	ApStats& stats = m_stats;
	stats.totalFrames = m_statTotalFrames;
	stats.droppedFrames = m_statDroppedFrames;
	stats.totalBytes = m_statTotalBytes;
	memcpy(stats.sourceFpsHistory, m_perfFps, sizeof(stats.sourceFpsHistory));
	memcpy(stats.displayFpsHistory, m_perfDisplayFps, sizeof(stats.displayFpsHistory));
	memcpy(stats.frameTimeHistory, m_perfFrameTime, sizeof(stats.frameTimeHistory));
	memcpy(stats.latencyHistory, m_perfLatency, sizeof(stats.latencyHistory));
	memcpy(stats.bitrateHistory, m_perfBitrate, sizeof(stats.bitrateHistory));
	memcpy(stats.audioQueueHistory, m_perfAudioQueue, sizeof(stats.audioQueueHistory));
	stats.historyIndex = m_perfIdx;
	stats.sourceFps = m_currentFPS;
	stats.displayFps = m_displayFPS;
	stats.frameTimeMs = m_frameTimeMs;
	stats.latencyMs = m_latencyMs;
	stats.bitrateMbps = m_currentBitrateMbps;
	stats.targetFps = m_targetFps;
	stats.videoWidth = m_videoWidth;
	stats.videoHeight = m_videoHeight;
	stats.audioUnderruns = audioUnderruns;
	stats.audioDropped = audioDropped;
	stats.audioQueueSize = audioQueueNow;
	stats.connectionSeconds = m_bConnected
		? (float)(GetTickCount64() - m_connectionStartTick) / 1000.0f : 0.0f;
	stats.zoom = m_zoomLevel;
	stats.rotation = (int)m_appliedRotation;
	stats.cleanFeedReady = m_cleanFeed.IsReady() ? 1 : 0;
	stats.serverState = (int)(serverStatus & 0xFF);
	stats.senderVolume = m_deviceVolumeNormalized;
	stats.inputLevel = peakLevel;
	stats.audioStreamRate = (int)InterlockedCompareExchange(&m_statAudioStreamRate, 0, 0);
	stats.audioDeviceRate = (int)InterlockedCompareExchange(&m_statAudioDeviceRate, 0, 0);
	strncpy_s(stats.renderer, sizeof(stats.renderer), m_rendererName, _TRUNCATE);
	stats.remoteControl = (int)InterlockedCompareExchange(&m_remoteControlAvailable, 0, 0);
	stats.serverError = (int)(serverStatus >> 8);
}

// m_mutexVideo held.
bool CSDLPlayer::allocateStagingBuffer(int width, int height)
{
	freeStagingBuffer();

	const int chromaWidth = (width + 1) / 2;
	const int chromaHeight = (height + 1) / 2;
	m_yuvPlane[0] = (uint8_t*)_aligned_malloc((size_t)width * height, 32);
	m_yuvPlane[1] = (uint8_t*)_aligned_malloc((size_t)chromaWidth * chromaHeight, 32);
	m_yuvPlane[2] = (uint8_t*)_aligned_malloc((size_t)chromaWidth * chromaHeight, 32);
	if (m_yuvPlane[0] == NULL || m_yuvPlane[1] == NULL || m_yuvPlane[2] == NULL) {
		freeStagingBuffer();
		return false;
	}
	m_yuvWidth = width;
	m_yuvHeight = height;
	return true;
}

// m_mutexVideo held.
void CSDLPlayer::freeStagingBuffer()
{
	for (int p = 0; p < 3; p++) {
		if (m_yuvPlane[p] != NULL) {
			_aligned_free(m_yuvPlane[p]);
			m_yuvPlane[p] = NULL;
		}
	}
	m_yuvWidth = 0;
	m_yuvHeight = 0;
	m_yuvHasFrame = false;
	InterlockedExchange(&m_yuvReady, 0);
	m_qpcFrameArrival = 0;
}

void CSDLPlayer::outputVideo(SFgVideoFrame* data)
{
	if (data == NULL) {
		return;
	}
	if (!IsVideoFrameUsable(*data)) {
		if (InterlockedExchange(&m_badFrameLogged, 1) == 0) {
			DebugLogger::Write("video", "malformed frame %ux%u pitch=%u/%u/%u length=%u/%u/%u of %u",
				data->width, data->height, data->pitch[0], data->pitch[1], data->pitch[2],
				data->dataLen[0], data->dataLen[1], data->dataLen[2], data->dataTotalLen);
		}
		return;
	}

	const int width = (int)data->width;
	const int height = (int)data->height;
	const int chromaWidth = (width + 1) / 2;
	const int chromaHeight = (height + 1) / 2;
	{
		CAutoLock oLock(m_mutexVideo, "outputVideo");
		if (!m_netConnected || isShuttingDown()) {
			return;
		}
		// Video that arrives means the sender resumed, announced or not.
		m_netVideoPaused = false;

		// The buffer follows the stream; the render thread makes its texture
		// follow the buffer when it uploads.
		if ((width != m_yuvWidth || height != m_yuvHeight) &&
			!allocateStagingBuffer(width, height)) {
			if (InterlockedExchange(&m_badFrameLogged, 1) == 0) {
				DebugLogger::Write("video", "no memory for a %dx%d frame", width, height);
			}
			return;
		}

		const uint8_t* source = data->data;
		CopyPlane(m_yuvPlane[0], source, data->pitch[0], width, height);
		source += data->dataLen[0];
		CopyPlane(m_yuvPlane[1], source, data->pitch[1], chromaWidth, chromaHeight);
		source += data->dataLen[1];
		CopyPlane(m_yuvPlane[2], source, data->pitch[2], chromaWidth, chromaHeight);

		LARGE_INTEGER qpcNow;
		QueryPerformanceCounter(&qpcNow);
		m_qpcFrameArrival = qpcNow.QuadPart;
		m_yuvHasFrame = true;
		m_totalFrames++;
		// dataTotalLen is post-decode YUV memory (roughly 1.5 bytes per pixel),
		// not what crossed the network. Report the compressed H.264 payload instead.
		m_totalBytes += data->encodedDataLen;
		// A replaced frame only counts as dropped if the renderer had its
		// chance: one the preset was still holding back was never due.
		if (InterlockedExchange(&m_yuvReady, 1) == 1 &&
			(m_qpcFrameLate == 0 || qpcNow.QuadPart >= m_qpcFrameLate)) {
			m_droppedFrames++;
		}
	}
	SetEvent(m_renderWake);
}

void CSDLPlayer::destroyVideoTexture()
{
	if (m_videoTexture != NULL) {
		SDL_DestroyTexture(m_videoTexture);
		m_videoTexture = NULL;
	}
	m_videoTextureHasFrame = false;
}

bool CSDLPlayer::createVideoTexture(int width, int height)
{
	const bool sizeChanged = width != m_videoWidth || height != m_videoHeight;
	destroyVideoTexture();

	// A device reset can make creation fail transiently. Flush the queued clear
	// so SDL activates/resets the renderer first.
	if (SDL_RenderFlush(m_renderer) != 0) {
		DebugLogger::Write("video", "SDL_RenderFlush failed: %s", SDL_GetError());
	}
	m_videoTexture = SDL_CreateTexture(m_renderer,
		SDL_PIXELFORMAT_IYUV,
		SDL_TEXTUREACCESS_STREAMING,
		width, height);
	if (m_videoTexture == NULL) {
		DebugLogger::Write("video", "SDL_CreateTexture %dx%d failed: %s", width, height, SDL_GetError());
		return false;
	}

	m_videoWidth = width;
	m_videoHeight = height;
	if (sizeChanged) {
		resetZoom();
		calculateDisplayRect();
		m_videoReadyPending = true;
	}
	return true;
}

// Moves the staged frame into the video texture, which is created here when
// the stream's size changed or the old texture was lost. The texture gets its
// first frame before it can be drawn; D3D9 shows a texture that was bound
// without one as green.
bool CSDLPlayer::uploadStagedFrame(LONGLONG& arrivalQpc)
{
	// Frames are paced from start to start, so that the time an upload takes
	// does not slow the pace down.
	LARGE_INTEGER qpcStart;
	QueryPerformanceCounter(&qpcStart);

	CAutoLock oLock(m_mutexVideo, "uploadVideoTexture");
	if (!m_yuvHasFrame) {
		InterlockedExchange(&m_yuvReady, 0);
		return false;
	}

	if ((m_videoTexture == NULL || m_videoWidth != m_yuvWidth || m_videoHeight != m_yuvHeight) &&
		!createVideoTexture(m_yuvWidth, m_yuvHeight)) {
		m_videoRetryTick = GetTickCount64() + VIDEO_RETRY_MS;
		return false;
	}

	// Upload raw YUV planes to GPU (GPU shader does colorspace conversion + scaling)
	const int chromaPitch = (m_yuvWidth + 1) / 2;
	if (SDL_UpdateYUVTexture(m_videoTexture, NULL,
		m_yuvPlane[0], m_yuvWidth,
		m_yuvPlane[1], chromaPitch,
		m_yuvPlane[2], chromaPitch) != 0) {
		// The frame stays staged and is tried again after a pause.
		DebugLogger::Write("video", "SDL_UpdateYUVTexture failed: %s", SDL_GetError());
		m_videoRetryTick = GetTickCount64() + VIDEO_RETRY_MS;
		return false;
	}
	m_videoTextureHasFrame = true;
	InterlockedExchange(&m_yuvReady, 0);

	// Clean-feed failures are deliberately isolated: the receiver must
	// keep playing even if OBS output needs to recreate a texture.
	if (m_cleanFeed.IsEnabled()) {
		m_cleanFeed.UploadYUV(m_yuvWidth, m_yuvHeight,
			m_yuvPlane[0], m_yuvWidth,
			m_yuvPlane[1], chromaPitch,
			m_yuvPlane[2], chromaPitch);
	}

	// A frame uploaded again after a reset is neither new nor late.
	arrivalQpc = m_qpcFrameArrival;
	m_qpcFrameArrival = 0;
	if (arrivalQpc != 0) {
		m_displayFrameCount++;
	}

	m_qpcLastNewFrame = qpcStart;
	if (m_frameIntervalMs > 0.0) {
		double slackMs = m_frameIntervalMs * FRAME_LATE_SLACK;
		if (slackMs < FRAME_LATE_SLACK_MIN_MS) {
			slackMs = FRAME_LATE_SLACK_MIN_MS;
		}
		double lateMs = m_frameIntervalMs * FRAME_INTERVAL_TOLERANCE + slackMs;
		m_qpcFrameLate = m_qpcLastNewFrame.QuadPart +
			(LONGLONG)(lateMs * (double)m_qpcFreq.QuadPart / 1000.0);
	} else {
		m_qpcFrameLate = 0;
	}
	return true;
}

// Makes the next pass upload the staged frame again, if there is one.
void CSDLPlayer::rearmStagedFrame()
{
	CAutoLock oLock(m_mutexVideo, "rearmStagedFrame");
	if (m_yuvHasFrame) {
		InterlockedExchange(&m_yuvReady, 1);
	}
}

// A clean feed that was switched on or lost its texture mid-session gets the
// frame that is on screen.
void CSDLPlayer::uploadCleanFeedFrame()
{
	if (!m_cleanFeed.IsEnabled() || m_cleanFeed.HasVideoFrame() || !m_videoTextureHasFrame) {
		return;
	}

	CAutoLock oLock(m_mutexVideo, "uploadCleanFeedFrame");
	if (!m_yuvHasFrame || m_yuvWidth != m_videoWidth || m_yuvHeight != m_videoHeight) {
		return;
	}
	const int chromaPitch = (m_yuvWidth + 1) / 2;
	if (m_cleanFeed.UploadYUV(m_yuvWidth, m_yuvHeight,
		m_yuvPlane[0], m_yuvWidth,
		m_yuvPlane[1], chromaPitch,
		m_yuvPlane[2], chromaPitch)) {
		requestRedraw();
	}
}

void CSDLPlayer::outputAudio(SFgAudioFrame* data)
{
	if (data == NULL || data->data == NULL || data->channels == 0 || data->channels > 2 ||
		data->bitsPerSample != 16 || data->sampleRate < 8000 || data->sampleRate > 192000 ||
		data->dataLen > MAX_AUDIO_PACKET_BYTES) {
		return;
	}
	// A sample here is one 16-bit value per channel.
	const unsigned int sampleBytes = data->channels * 2U;
	const int inSamples = (int)(data->dataLen / sampleBytes);
	if (inSamples <= 0) {
		return;
	}

	int queueDepth = 0;
	{
		CAutoLock oLock(m_mutexAudio, "audioQueueDepth");
		queueDepth = (int)m_queueAudio.size();
	}

	SAudioFrame* frame = NULL;
	LONG epoch = 0;
	{
		CAutoLock oLock(m_mutexAudioDevice, "outputAudio");
		if (!m_audioSessionOpen || isShuttingDown()) {
			return;
		}
		if (m_audioDeviceID != 0 &&
			(data->sampleRate != m_streamSampleRate || data->channels != m_audioChannels)) {
			// What is queued in the old format cannot be played in the new one.
			closeAudioDevice();
			m_audioEpoch++;
		}
		if (m_audioDeviceID == 0 && !openAudioDevice(data->sampleRate, data->channels)) {
			return;
		}
		epoch = m_audioEpoch;
		if (m_needsResampling) {
			frame = resampleAudio(data, inSamples, queueDepth);
		} else {
			frame = AllocAudioFrame((unsigned int)inSamples * sampleBytes);
			if (frame != NULL) {
				memcpy(frame->data, data->data, frame->dataTotal);
			}
		}
	}
	if (frame == NULL) {
		return;
	}

	SAudioFrameQueue discarded;
	{
		CAutoLock oLock(m_mutexAudio, "outputAudio");
		if (epoch < m_audioQueueEpoch) {
			// A flush or the end of the session overtook this packet.
			discarded.push(frame);
		} else {
			if (epoch > m_audioQueueEpoch) {
				std::swap(discarded, m_queueAudio);
				m_audioQueueEpoch = epoch;
				m_audioBuffering = true;
			}
			// AUDIO QUEUE LIMITING: Prevent unbounded growth
			while (m_queueAudio.size() >= AUDIO_QUEUE_MAX_FRAMES) {
				discarded.push(m_queueAudio.front());
				m_queueAudio.pop();
				m_audioDroppedFrames++;
			}
			m_queueAudio.push(frame);
		}
	}
	FreeAudioFrames(discarded);
}

// m_mutexAudioDevice held. Opens the default output device for this stream.
bool CSDLPlayer::openAudioDevice(unsigned int sampleRate, unsigned int channels)
{
	ULONGLONG tick = GetTickCount64();
	if (tick < m_audioOpenRetryTick) {
		return false;
	}

	// Asked for on every open: the default device may be another one by now.
	DWORD deviceRate = GetSystemAudioSampleRate();
	if (deviceRate == 0) {
		// Fallback to 48kHz if query fails
		deviceRate = 48000;
	}

	// The stream is resampled here to the device's rate, which also keeps the
	// queue level steady; see resampleAudio.
	SDL_AudioSpec wanted_spec = {};
	SDL_AudioSpec obtained_spec = {};
	wanted_spec.freq = (int)deviceRate;
	wanted_spec.format = AUDIO_S16SYS;
	wanted_spec.channels = (Uint8)channels;
	wanted_spec.silence = 0;
	wanted_spec.samples = AUDIO_BUFFER_SAMPLES;
	wanted_spec.callback = sdlAudioCallback;
	wanted_spec.userdata = this;

	// SDL2: use SDL_OpenAudioDevice for device selection support
	SDL_AudioDeviceID device = SDL_OpenAudioDevice(NULL, 0, &wanted_spec, &obtained_spec, 0);
	if (device == 0) {
		DebugLogger::Write("audio", "cannot open the audio device: %s", SDL_GetError());
		m_audioOpenRetryTick = tick + AUDIO_OPEN_RETRY_MS;
		return false;
	}

	m_audioDeviceID = device;
	m_streamSampleRate = sampleRate;
	m_audioChannels = channels;
	m_deviceSampleRate = deviceRate;
	m_needsResampling = sampleRate != deviceRate;
	m_resamplePhase = 0.0;
	m_resampleLast[0] = 0;
	m_resampleLast[1] = 0;
	m_resampleCorrection = 0.0;
	InterlockedExchange(&m_statAudioStreamRate, (LONG)sampleRate);
	InterlockedExchange(&m_statAudioDeviceRate, (LONG)deviceRate);

	// The device runs from here on. sdlAudioCallback plays silence until
	// enough audio is queued.
	SDL_PauseAudioDevice(device, 0);
	return true;
}

// m_mutexAudioDevice held.
void CSDLPlayer::closeAudioDevice()
{
	if (m_audioDeviceID != 0) {
		SDL_CloseAudioDevice(m_audioDeviceID);
		m_audioDeviceID = 0;
	}
	m_streamSampleRate = 0;
	m_audioChannels = 0;
	m_deviceSampleRate = 0;
	m_needsResampling = false;
	InterlockedExchange(&m_statAudioStreamRate, 0);
	InterlockedExchange(&m_statAudioDeviceRate, 0);
}

// m_mutexAudioDevice held. Converts one packet to the device's rate by linear
// interpolation. The read position and the last input sample carry over from
// packet to packet, so the output has no step where two packets meet.
SAudioFrame* CSDLPlayer::resampleAudio(const SFgAudioFrame* data, int inSamples, int queueDepth)
{
	const int channels = (int)m_audioChannels;

	// Keep the producer clock locked to the device clock. A fixed nominal
	// ratio eventually drains or fills the queue because the two clocks are
	// never exactly equal. Producing slightly more audio at low queue depths
	// (and slightly less at high depths) keeps the queue near its target.
	double queueError = (double)(AUDIO_QUEUE_TARGET_FRAMES - queueDepth);
	m_resampleCorrection += queueError * AUDIO_RESAMPLE_INTEGRAL_GAIN;
	if (m_resampleCorrection > AUDIO_RESAMPLE_MAX_CORRECTION) {
		m_resampleCorrection = AUDIO_RESAMPLE_MAX_CORRECTION;
	} else if (m_resampleCorrection < -AUDIO_RESAMPLE_MAX_CORRECTION) {
		m_resampleCorrection = -AUDIO_RESAMPLE_MAX_CORRECTION;
	}
	double correction = m_resampleCorrection +
		queueError * AUDIO_RESAMPLE_PROPORTIONAL_GAIN;
	if (correction > AUDIO_RESAMPLE_MAX_CORRECTION) {
		correction = AUDIO_RESAMPLE_MAX_CORRECTION;
	} else if (correction < -AUDIO_RESAMPLE_MAX_CORRECTION) {
		correction = -AUDIO_RESAMPLE_MAX_CORRECTION;
	}
	const double ratio = ((double)m_deviceSampleRate / (double)m_streamSampleRate) *
		(1.0 + correction);
	const double step = 1.0 / ratio;

	// Output sample k reads the input at m_resamplePhase + k * step, where -1
	// is the last sample of the previous packet. Both neighbours of that
	// position have to be known, so this packet covers what lies below its
	// own last sample and leaves the rest to the next one.
	const double span = (double)(inSamples - 1) - m_resamplePhase;
	const int outSamples = span > 0.0 ? (int)ceil(span / step) : 0;

	SAudioFrame* frame = NULL;
	const Sint16* input = (const Sint16*)data->data;
	if (outSamples > 0) {
		frame = AllocAudioFrame((unsigned int)(outSamples * channels) * 2U);
	}
	if (frame != NULL) {
		Sint16* output = (Sint16*)frame->data;
		for (int k = 0; k < outSamples; k++) {
			double position = m_resamplePhase + k * step;
			int index = (int)floor(position);
			double fraction = position - index;
			// Rounding can put the last position a hair past the range.
			if (index > inSamples - 2) {
				index = inSamples - 2;
				fraction = 1.0;
			} else if (index < -1) {
				index = -1;
				fraction = 0.0;
			}
			for (int ch = 0; ch < channels; ch++) {
				int s1 = index >= 0 ? input[index * channels + ch] : m_resampleLast[ch];
				int s2 = input[(index + 1) * channels + ch];
				output[k * channels + ch] = (Sint16)lrint(s1 + (s2 - s1) * fraction);
			}
		}
	}

	// Without memory for the output the packet is lost, but the position
	// still moves on so the next one lines up.
	m_resamplePhase += outSamples * step - inSamples;
	if (m_resamplePhase < -1.0) {
		m_resamplePhase = -1.0;
	}
	for (int ch = 0; ch < channels; ch++) {
		m_resampleLast[ch] = input[(inSamples - 1) * channels + ch];
	}
	return frame;
}

// Drops the queued audio if it belongs to an epoch before this one.
void CSDLPlayer::discardQueuedAudio(LONG epoch, bool newSession)
{
	SAudioFrameQueue discarded;
	{
		CAutoLock oLock(m_mutexAudio, "discardQueuedAudio");
		if (epoch > m_audioQueueEpoch) {
			std::swap(discarded, m_queueAudio);
			m_audioQueueEpoch = epoch;
			m_audioBuffering = true;
		}
		if (newSession) {
			m_audioUnderrunCount = 0;
			m_audioDroppedFrames = 0;
			m_peakLevel = 0.0f;
		}
	}
	FreeAudioFrames(discarded);
}

void CSDLPlayer::flushAudio()
{
	LONG epoch;
	{
		CAutoLock oLock(m_mutexAudioDevice, "flushAudio");
		if (!m_audioSessionOpen || isShuttingDown()) {
			return;
		}
		epoch = ++m_audioEpoch;
		// What follows does not continue what was playing.
		m_resamplePhase = 0.0;
		m_resampleLast[0] = 0;
		m_resampleLast[1] = 0;
	}
	discardQueuedAudio(epoch, false);
}

// Render thread. SDL stops feeding a device that went away but leaves it
// open; closing it lets the next packet open the new default device.
void CSDLPlayer::closeRemovedAudioDevice(SDL_AudioDeviceID device)
{
	LONG epoch;
	{
		CAutoLock oLock(m_mutexAudioDevice, "audioDeviceRemoved");
		if (m_audioDeviceID == 0 || m_audioDeviceID != device) {
			return;
		}
		closeAudioDevice();
		m_audioOpenRetryTick = 0;
		epoch = ++m_audioEpoch;
	}
	DebugLogger::Write("audio", "the audio device was removed");
	discardQueuedAudio(epoch, false);
}

void CSDLPlayer::getAdvertisedDisplaySize(const ApConfig& config, unsigned int& width,
	unsigned int& height)
{
	if (!config.matchMonitor) {
		int customWidth = config.customWidth;
		int customHeight = config.customHeight;
		if (customWidth < (int)MIN_ADVERTISED_WIDTH) customWidth = MIN_ADVERTISED_WIDTH;
		if (customWidth > (int)MAX_ADVERTISED_WIDTH) customWidth = MAX_ADVERTISED_WIDTH;
		if (customHeight < (int)MIN_ADVERTISED_HEIGHT) customHeight = MIN_ADVERTISED_HEIGHT;
		if (customHeight > (int)MAX_ADVERTISED_HEIGHT) customHeight = MAX_ADVERTISED_HEIGHT;
		width = (unsigned int)(customWidth & ~1);
		height = (unsigned int)(customHeight & ~1);
		return;
	}

	// Asking the display driver is too slow to do on every pass.
	ULONGLONG tick = GetTickCount64();
	if (m_monitorWidth == 0 || tick - m_monitorSizeTick >= MONITOR_SIZE_REFRESH_MS) {
		getMonitorSize(m_topLevel, m_monitorWidth, m_monitorHeight);
		m_monitorSizeTick = tick;
	}
	width = m_monitorWidth;
	height = m_monitorHeight;
}

SDL_Rect CSDLPlayer::calculateFittedVideoBounds() const
{
	SDL_Rect bounds = {};
	int renderWidth = m_windowWidth;
	int renderHeight = m_windowHeight;
	if (m_renderer != NULL) {
		int outputWidth = 0;
		int outputHeight = 0;
		if (SDL_GetRendererOutputSize(m_renderer, &outputWidth, &outputHeight) == 0 &&
			outputWidth > 0 && outputHeight > 0) {
			renderWidth = outputWidth;
			renderHeight = outputHeight;
		}
	}

	if (m_videoWidth <= 0 || m_videoHeight <= 0) {
		bounds.w = renderWidth;
		bounds.h = renderHeight;
		return bounds;
	}

	// For 90/270 rotation, the effective video dimensions are swapped
	bool rotated = (m_appliedRotation == 90 || m_appliedRotation == 270);
	int effectiveW = rotated ? m_videoHeight : m_videoWidth;
	int effectiveH = rotated ? m_videoWidth : m_videoHeight;

	// Use cross-multiplication to compare aspect ratios without float rounding
	long long videoCross = (long long)effectiveW * renderHeight;
	long long windowCross = (long long)renderWidth * effectiveH;

	// If the aspect ratios are very close (within 1%), just fill the entire window
	long long diff = videoCross - windowCross;
	if (diff < 0) diff = -diff;
	long long threshold = windowCross / 100;
	if (diff <= threshold) {
		bounds.w = renderWidth;
		bounds.h = renderHeight;
		return bounds;
	}

	int displayWidth, displayHeight;

	if (videoCross > windowCross) {
		// Video is wider than window - fit to width (letterbox top/bottom)
		displayWidth = renderWidth;
		displayHeight = (int)(((long long)renderWidth * effectiveH + effectiveW / 2) / effectiveW);
	} else {
		// Video is taller than window - fit to height (pillarbox left/right)
		displayHeight = renderHeight;
		displayWidth = (int)(((long long)renderHeight * effectiveW + effectiveH / 2) / effectiveH);
	}

	bounds.x = (renderWidth - displayWidth) / 2;
	bounds.y = (renderHeight - displayHeight) / 2;
	bounds.w = displayWidth;
	bounds.h = displayHeight;
	return bounds;
}

SDL_Rect CSDLPlayer::calculateZoomedVideoBounds() const
{
	SDL_Rect fitted = calculateFittedVideoBounds();
	if (m_videoWidth <= 0 || m_videoHeight <= 0) {
		return fitted;
	}

	float zoom = ClampFloat(m_zoomLevel, MIN_VIDEO_ZOOM, MAX_VIDEO_ZOOM);
	int zoomedWidth = (int)lroundf((float)fitted.w * zoom);
	int zoomedHeight = (int)lroundf((float)fitted.h * zoom);
	if (zoomedWidth < 1) zoomedWidth = 1;
	if (zoomedHeight < 1) zoomedHeight = 1;

	float extraWidth = (float)(zoomedWidth - fitted.w);
	float extraHeight = (float)(zoomedHeight - fitted.h);
	float centerX = (float)fitted.x + (float)fitted.w * 0.5f +
		ClampFloat(m_zoomPanX, -1.0f, 1.0f) * extraWidth * 0.5f;
	float centerY = (float)fitted.y + (float)fitted.h * 0.5f +
		ClampFloat(m_zoomPanY, -1.0f, 1.0f) * extraHeight * 0.5f;

	SDL_Rect zoomed = {};
	zoomed.x = (int)lroundf(centerX - (float)zoomedWidth * 0.5f);
	zoomed.y = (int)lroundf(centerY - (float)zoomedHeight * 0.5f);
	zoomed.w = zoomedWidth;
	zoomed.h = zoomedHeight;
	return zoomed;
}

void CSDLPlayer::calculateDisplayRect()
{
	SDL_Rect visibleBounds = calculateZoomedVideoBounds();
	bool rotated = (m_appliedRotation == 90 || m_appliedRotation == 270);

	// SDL_RenderCopyEx rotates around the destination center. For quarter-turns,
	// convert the desired visible bounds back to the pre-rotation destination.
	m_displayRect.w = rotated ? visibleBounds.h : visibleBounds.w;
	m_displayRect.h = rotated ? visibleBounds.w : visibleBounds.h;
	m_displayRect.x = visibleBounds.x + (visibleBounds.w - m_displayRect.w) / 2;
	m_displayRect.y = visibleBounds.y + (visibleBounds.h - m_displayRect.h) / 2;
	requestRedraw();
}

SDL_Rect CSDLPlayer::calculateScreenCastCaptureBounds(bool cropToVideo) const
{
	SDL_Rect bounds = {};
	int renderWidth = m_windowWidth;
	int renderHeight = m_windowHeight;
	if (m_renderer != NULL) {
		int outputWidth = 0;
		int outputHeight = 0;
		if (SDL_GetRendererOutputSize(m_renderer, &outputWidth, &outputHeight) == 0 &&
			outputWidth > 0 && outputHeight > 0) {
			renderWidth = outputWidth;
			renderHeight = outputHeight;
		}
	}
	if (renderWidth <= 0 || renderHeight <= 0) {
		return bounds;
	}

	if (!cropToVideo || m_videoWidth <= 0 || m_videoHeight <= 0) {
		bounds.w = renderWidth;
		bounds.h = renderHeight;
		return bounds;
	}

	SDL_Rect visible = calculateZoomedVideoBounds();
	int left = visible.x > 0 ? visible.x : 0;
	int top = visible.y > 0 ? visible.y : 0;
	int right = visible.x + visible.w;
	int bottom = visible.y + visible.h;
	if (right > renderWidth) right = renderWidth;
	if (bottom > renderHeight) bottom = renderHeight;
	if (right <= left || bottom <= top) {
		return bounds;
	}
	bounds.x = left;
	bounds.y = top;
	bounds.w = right - left;
	bounds.h = bottom - top;
	return bounds;
}

void CSDLPlayer::windowToRendererCoordinates(float windowX, float windowY,
	float& rendererX, float& rendererY) const
{
	rendererX = windowX;
	rendererY = windowY;
	if (m_window == NULL || m_renderer == NULL) {
		return;
	}

	int windowW = 0;
	int windowH = 0;
	int renderW = 0;
	int renderH = 0;
	SDL_GetWindowSize(m_window, &windowW, &windowH);
	if (SDL_GetRendererOutputSize(m_renderer, &renderW, &renderH) == 0 &&
		windowW > 0 && windowH > 0 && renderW > 0 && renderH > 0) {
		rendererX *= (float)renderW / (float)windowW;
		rendererY *= (float)renderH / (float)windowH;
	}
}

void CSDLPlayer::applyWheelZoom(float wheelDelta, float mouseX, float mouseY)
{
	if (wheelDelta == 0.0f || m_videoWidth <= 0 || m_videoHeight <= 0) {
		return;
	}

	float oldZoom = ClampFloat(m_zoomLevel, MIN_VIDEO_ZOOM, MAX_VIDEO_ZOOM);
	float newZoom = ClampFloat(oldZoom * powf(VIDEO_ZOOM_STEP, wheelDelta),
		MIN_VIDEO_ZOOM, MAX_VIDEO_ZOOM);
	if (fabsf(newZoom - oldZoom) < 0.0001f) {
		return;
	}

	SDL_Rect fitted = calculateFittedVideoBounds();
	SDL_Rect current = calculateZoomedVideoBounds();
	float anchorX = ClampFloat(mouseX, (float)current.x, (float)(current.x + current.w));
	float anchorY = ClampFloat(mouseY, (float)current.y, (float)(current.y + current.h));
	float relativeX = current.w > 0 ? (anchorX - (float)current.x) / (float)current.w : 0.5f;
	float relativeY = current.h > 0 ? (anchorY - (float)current.y) / (float)current.h : 0.5f;

	int targetWidth = (int)lroundf((float)fitted.w * newZoom);
	int targetHeight = (int)lroundf((float)fitted.h * newZoom);
	float targetCenterX = anchorX + (0.5f - relativeX) * (float)targetWidth;
	float targetCenterY = anchorY + (0.5f - relativeY) * (float)targetHeight;
	float fittedCenterX = (float)fitted.x + (float)fitted.w * 0.5f;
	float fittedCenterY = (float)fitted.y + (float)fitted.h * 0.5f;
	float maxOffsetX = (float)(targetWidth - fitted.w) * 0.5f;
	float maxOffsetY = (float)(targetHeight - fitted.h) * 0.5f;

	m_zoomLevel = newZoom;
	m_zoomPanX = maxOffsetX > 0.0f
		? ClampFloat((targetCenterX - fittedCenterX) / maxOffsetX, -1.0f, 1.0f)
		: 0.0f;
	m_zoomPanY = maxOffsetY > 0.0f
		? ClampFloat((targetCenterY - fittedCenterY) / maxOffsetY, -1.0f, 1.0f)
		: 0.0f;

	if (m_zoomLevel <= MIN_VIDEO_ZOOM) {
		resetZoom();
	}
	calculateDisplayRect();
}

void CSDLPlayer::applyDragPan(float deltaX, float deltaY)
{
	if (m_zoomLevel <= MIN_VIDEO_ZOOM + 0.0001f ||
		m_videoWidth <= 0 || m_videoHeight <= 0) {
		return;
	}

	SDL_Rect fitted = calculateFittedVideoBounds();
	SDL_Rect current = calculateZoomedVideoBounds();
	float maxOffsetX = (float)(current.w - fitted.w) * 0.5f;
	float maxOffsetY = (float)(current.h - fitted.h) * 0.5f;

	m_zoomPanX = maxOffsetX > 0.0f
		? ClampFloat(m_zoomPanX + deltaX / maxOffsetX, -1.0f, 1.0f)
		: 0.0f;
	m_zoomPanY = maxOffsetY > 0.0f
		? ClampFloat(m_zoomPanY + deltaY / maxOffsetY, -1.0f, 1.0f)
		: 0.0f;
	calculateDisplayRect();
}

void CSDLPlayer::stopPanning()
{
	if (!m_bPanning) {
		return;
	}

	m_bPanning = false;
	SDL_SetCursor(SDL_GetDefaultCursor());
}

void CSDLPlayer::resetZoom()
{
	resetGesture();
	m_zoomLevel = MIN_VIDEO_ZOOM;
	m_zoomPanX = 0.0f;
	m_zoomPanY = 0.0f;
}

void CSDLPlayer::sdlAudioCallback(void* userdata, Uint8* stream, int len)
{
	CSDLPlayer* pThis = (CSDLPlayer*)userdata;
	int needLen = len;
	int streamPos = 0;

	// Initialize output buffer to silence
	memset(stream, 0, len);

	CAutoLock oLock(pThis->m_mutexAudio, "sdlAudioCallback");

	// Playback starts, and starts again after it ran dry or was flushed, only
	// once enough audio is queued to ride out uneven delivery.
	if (pThis->m_audioBuffering) {
		if (pThis->m_queueAudio.size() < (size_t)AUDIO_QUEUE_START_THRESHOLD) {
			pThis->m_peakLevel *= 0.95f;
			return;
		}
		pThis->m_audioBuffering = false;
	}

	// Track peak level for this buffer
	float bufferPeak = 0.0f;
	const float gain = pThis->m_senderGain * (float)pThis->m_localVolume / (float)SDL_MIX_MAXVOLUME;

	// Process audio frames from queue
	while (!pThis->m_queueAudio.empty() && needLen > 0)
	{
		SAudioFrame* pAudioFrame = pThis->m_queueAudio.front();
		int pos = pAudioFrame->dataTotal - pAudioFrame->dataLeft;
		int readLen = min((int)pAudioFrame->dataLeft, needLen);

		Sint16* src = (Sint16*)(pAudioFrame->data + pos);
		Sint16* dst = (Sint16*)(stream + streamPos);
		int numSamples = readLen / 2;

		for (int i = 0; i < numSamples; i++) {
			int absSrc = (src[i] < 0) ? -src[i] : src[i];
			float level = absSrc / 32768.0f;
			if (level > bufferPeak) {
				bufferPeak = level;
			}

			int sample = (int)lrintf((float)src[i] * gain);
			if (sample > 32767) sample = 32767;
			else if (sample < -32768) sample = -32768;

			dst[i] = (Sint16)sample;
		}

		pAudioFrame->dataLeft -= readLen;
		needLen -= readLen;
		streamPos += readLen;

		if (pAudioFrame->dataLeft <= 0) {
			pThis->m_queueAudio.pop();
			FreeAudioFrame(pAudioFrame);
		}
	}

	// Update peak level for UI display (with smoothing)
	if (bufferPeak > pThis->m_peakLevel) {
		pThis->m_peakLevel = bufferPeak;
	} else {
		pThis->m_peakLevel = pThis->m_peakLevel * 0.95f + bufferPeak * 0.05f;
	}

	// Ran dry while playing. The silence until playback starts again is not
	// counted.
	if (needLen > 0) {
		pThis->m_audioUnderrunCount++;
		pThis->m_audioBuffering = true;
	}
}

void CSDLPlayer::trackInfoChanged(const char* title, const char* artist, const char* album)
{
	if (m_callbacks.trackInfoChanged != NULL && !isShuttingDown()) {
		m_callbacks.trackInfoChanged(title, artist, album);
	}
}

void CSDLPlayer::coverArtChanged(const unsigned char* data, int size)
{
	if (data == NULL || size <= 0 || size > AP_COVER_ART_MAX_BYTES) {
		return;
	}
	if (m_callbacks.coverArtChanged != NULL && !isShuttingDown()) {
		m_callbacks.coverArtChanged(data, size);
	}
}

void CSDLPlayer::setVolume(float dbVolume)
{
	// The sender reports its volume slider as attenuation: 0 dB is full,
	// AIRPLAY_MIN_DB the bottom of the slider and -144 dB muted. Apply it as
	// real attenuation; treating the dB value as a linear amplitude made most
	// of the slider almost as loud as full volume.
	if (dbVolume < AIRPLAY_MIN_DB) {
		m_senderGain = 0.0f;
		m_deviceVolumeNormalized = 0.0f;
		return;
	}
	if (dbVolume > 0.0f) {
		dbVolume = 0.0f;
	}
	m_senderGain = powf(10.0f, dbVolume / 20.0f);
	m_deviceVolumeNormalized = (dbVolume - AIRPLAY_MIN_DB) / -AIRPLAY_MIN_DB;
}

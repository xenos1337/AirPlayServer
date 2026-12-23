#include "CVideoStream.h"
#include "DebugLogger.h"
#include <d3d11.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <cmath>
#include <new>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

namespace {
	const wchar_t VIEW_CLASS[] = L"AirPlayCoreStream";
	// How often the position and the size of the view are followed.
	const DWORD UPDATE_INTERVAL_MS = 50;
	const UINT CURSOR_HIDE_DELAY_MS = 5000;
	const UINT_PTR CURSOR_TIMER = 1;

	template <typename T>
	void ReleaseAndClear(T*& object)
	{
		if (object != NULL) {
			object->Release();
			object = NULL;
		}
	}

	// Lets the engine decode and draw on the GPU. NULL if that is not possible.
	IMFDXGIDeviceManager* CreateDeviceManager()
	{
		ID3D11Device* device = NULL;
		if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
			D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			NULL, 0, D3D11_SDK_VERSION, &device, NULL, NULL))) {
			return NULL;
		}
		// The engine uses the device from threads of its own.
		ID3D10Multithread* multithread = NULL;
		if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&multithread)))) {
			multithread->SetMultithreadProtected(TRUE);
			multithread->Release();
		}
		UINT token = 0;
		IMFDXGIDeviceManager* manager = NULL;
		if (SUCCEEDED(MFCreateDXGIDeviceManager(&token, &manager)) &&
			FAILED(manager->ResetDevice(device, token))) {
			ReleaseAndClear(manager);
		}
		device->Release();
		return manager;
	}
}

// Receives the engine's events, on threads of the engine.
class CVideoStreamNotify : public IMFMediaEngineNotify
{
public:
	explicit CVideoStreamNotify(HANDLE wake) : m_wake(wake) {}

	STDMETHODIMP QueryInterface(REFIID iid, void** object)
	{
		if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaEngineNotify)) {
			*object = static_cast<IMFMediaEngineNotify*>(this);
			AddRef();
			return S_OK;
		}
		*object = NULL;
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&m_references); }
	STDMETHODIMP_(ULONG) Release()
	{
		const ULONG references = InterlockedDecrement(&m_references);
		if (references == 0) {
			delete this;
		}
		return references;
	}
	STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD param2)
	{
		switch (event) {
		case MF_MEDIA_ENGINE_EVENT_ERROR:
			DebugLogger::Write("video", "playback error %lu, 0x%08lx", (unsigned long)param1, (unsigned long)param2);
			InterlockedExchange(&m_over, 1);
			break;
		case MF_MEDIA_ENGINE_EVENT_ENDED:
			DebugLogger::Write("video", "reached the end");
			InterlockedExchange(&m_over, 1);
			break;
		case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
			break;
		default:
			return S_OK;
		}
		SetEvent(m_wake);
		return S_OK;
	}
	bool isOver() { return InterlockedCompareExchange(&m_over, 0, 0) != 0; }

private:
	volatile LONG m_references = 1;
	volatile LONG m_over = 0;
	HANDLE m_wake;
};

CVideoStream::CVideoStream()
{
	InitializeSRWLock(&m_lock);
	m_wake = CreateEvent(NULL, FALSE, FALSE, NULL);
}

CVideoStream::~CVideoStream()
{
	shutdown();
	if (m_wake != NULL) {
		CloseHandle(m_wake);
	}
}

bool CVideoStream::start(HWND topLevel, const ApCallbacks& callbacks)
{
	if (m_view != NULL || m_wake == NULL) {
		return false;
	}
	m_callbacks = callbacks;

	HINSTANCE instance = GetModuleHandleW(NULL);
	WNDCLASSEXW windowClass = { sizeof(windowClass) };
	windowClass.style = CS_DBLCLKS;
	windowClass.lpfnWndProc = viewProc;
	windowClass.hInstance = instance;
	windowClass.hCursor = LoadCursor(NULL, IDC_ARROW);
	windowClass.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	windowClass.lpszClassName = VIEW_CLASS;
	if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
		return false;
	}
	m_view = CreateWindowExW(0, VIEW_CLASS, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
		0, 0, 1, 1, topLevel, NULL, instance, this);
	if (m_view == NULL) {
		return false;
	}
	m_thread = CreateThread(NULL, 0, threadProc, this, 0, NULL);
	return m_thread != NULL;
}

void CVideoStream::shutdown()
{
	AcquireSRWLockExclusive(&m_lock);
	m_quit = true;
	ReleaseSRWLockExclusive(&m_lock);
	if (m_thread != NULL) {
		SetEvent(m_wake);
		// The engine draws into a window of this thread and may send it
		// messages while it closes.
		while (MsgWaitForMultipleObjects(1, &m_thread, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
			MSG message;
			PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
		}
		CloseHandle(m_thread);
		m_thread = NULL;
	}
	if (m_view != NULL) {
		DestroyWindow(m_view);
		m_view = NULL;
	}
}

bool CVideoStream::play(const char* url, double startSeconds)
{
	// Missing on Windows N until the Media Feature Pack is installed.
	static const bool available =
		LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32) != NULL;
	if (!available) {
		DebugLogger::Write("video", "this Windows has no Media Foundation");
		return false;
	}

	AcquireSRWLockExclusive(&m_lock);
	const bool accepted = !m_quit;
	if (accepted) {
		m_request++;
		m_url = url;
		m_rate = 1.0;
		m_playback = {};
		m_playback.state = FG_VIDEO_LOADING;
		m_playback.position = startSeconds;
		m_seekPending = startSeconds > 0.0;
	}
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
	return accepted;
}

void CVideoStream::stop()
{
	AcquireSRWLockExclusive(&m_lock);
	m_request++;
	m_url.clear();
	m_playback = {};
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::close()
{
	AcquireSRWLockExclusive(&m_lock);
	if (m_playback.state != FG_VIDEO_IDLE) {
		m_request++;
		m_url.clear();
		m_playback = {};
		m_playback.state = FG_VIDEO_FINISHED;
	}
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::setRate(double rate)
{
	AcquireSRWLockExclusive(&m_lock);
	m_rate = rate;
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::seek(double seconds)
{
	AcquireSRWLockExclusive(&m_lock);
	if (m_playback.state == FG_VIDEO_LOADING || m_playback.state == FG_VIDEO_READY) {
		m_playback.position = seconds;
		m_seekPending = true;
	}
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::setSenderVolume(double volume)
{
	AcquireSRWLockExclusive(&m_lock);
	m_senderVolume = volume;
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::setLocalVolume(int percent)
{
	AcquireSRWLockExclusive(&m_lock);
	m_localVolume = percent <= 0 ? 0.0 : percent >= 100 ? 1.0 : percent / 100.0;
	ReleaseSRWLockExclusive(&m_lock);
	SetEvent(m_wake);
}

void CVideoStream::getPlayback(SFgVideoPlayback* playback)
{
	AcquireSRWLockShared(&m_lock);
	*playback = m_playback;
	ReleaseSRWLockShared(&m_lock);
}

bool CVideoStream::isActive()
{
	SFgVideoPlayback playback;
	getPlayback(&playback);
	return playback.state == FG_VIDEO_LOADING || playback.state == FG_VIDEO_READY;
}

DWORD WINAPI CVideoStream::threadProc(LPVOID parameter)
{
	((CVideoStream*)parameter)->run();
	return 0;
}

void CVideoStream::run()
{
	const bool comReady = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
	bool started = false;

	for (;;) {
		WaitForSingleObject(m_wake, m_engine != NULL ? UPDATE_INTERVAL_MS : INFINITE);

		AcquireSRWLockShared(&m_lock);
		const bool quit = m_quit;
		const LONG request = m_request;
		const std::string url = m_url;
		ReleaseSRWLockShared(&m_lock);

		if (quit) {
			break;
		}
		if (request != m_appliedRequest) {
			m_appliedRequest = request;
			closeEngine();
			if (url.empty()) {
				end(FG_VIDEO_IDLE);
			} else {
				if (!started) {
					started = SUCCEEDED(MFStartup(MF_VERSION));
					m_deviceManager = started ? CreateDeviceManager() : NULL;
				}
				if (started && openEngine(url)) {
					m_playing = true;
					m_callbacks.videoStreamChanged(1);
				} else {
					end(FG_VIDEO_FINISHED);
				}
			}
		}
		if (m_engine == NULL) {
			continue;
		}
		if (m_notify->isOver()) {
			closeEngine();
			end(FG_VIDEO_FINISHED);
			continue;
		}
		updateEngine();
	}

	closeEngine();
	ReleaseAndClear(m_deviceManager);
	if (started) {
		MFShutdown();
	}
	if (comReady) {
		CoUninitialize();
	}
}

// Reports that no video plays any more. An idle state was already recorded by
// whoever asked for the end.
void CVideoStream::end(int state)
{
	AcquireSRWLockExclusive(&m_lock);
	// Not if another video has been asked for meanwhile.
	if (state != FG_VIDEO_IDLE && m_request == m_appliedRequest) {
		m_playback = {};
		m_playback.state = state;
	}
	ReleaseSRWLockExclusive(&m_lock);
	if (m_playing) {
		m_playing = false;
		m_callbacks.videoStreamChanged(0);
	}
}

bool CVideoStream::openEngine(const std::string& url)
{
	IMFMediaEngineClassFactory* factory = NULL;
	IMFAttributes* attributes = NULL;
	wchar_t* wideUrl = new (std::nothrow) wchar_t[url.size() + 1];
	BSTR source = NULL;
	if (wideUrl != NULL && MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wideUrl, (int)url.size() + 1) > 0) {
		source = SysAllocString(wideUrl);
	}
	delete[] wideUrl;

	m_notify = new (std::nothrow) CVideoStreamNotify(m_wake);
	HRESULT result = m_notify != NULL && source != NULL ? S_OK : E_OUTOFMEMORY;
	if (SUCCEEDED(result)) {
		result = CoCreateInstance(CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&factory));
	}
	if (SUCCEEDED(result)) {
		result = MFCreateAttributes(&attributes, 3);
	}
	if (SUCCEEDED(result)) {
		result = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, m_notify);
	}
	if (SUCCEEDED(result)) {
		result = attributes->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND, (UINT64)m_view);
	}
	if (SUCCEEDED(result) && m_deviceManager != NULL) {
		result = attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_deviceManager);
	}
	if (SUCCEEDED(result)) {
		result = factory->CreateInstance(0, attributes, &m_engine);
	}
	if (SUCCEEDED(result)) {
		result = m_engine->SetSource(source);
	}
	SysFreeString(source);
	ReleaseAndClear(attributes);
	ReleaseAndClear(factory);
	if (FAILED(result)) {
		DebugLogger::Write("video", "could not open the video (0x%08lx)", (unsigned long)result);
		closeEngine();
		return false;
	}
	m_appliedRate = -1.0;
	m_viewSize = {};
	return true;
}

void CVideoStream::closeEngine()
{
	if (m_engine != NULL) {
		m_engine->Shutdown();
		ReleaseAndClear(m_engine);
	}
	ReleaseAndClear(m_notify);
	SetThreadExecutionState(ES_CONTINUOUS);
}

// Brings the engine in line with what was asked for, then publishes where it is.
void CVideoStream::updateEngine()
{
	AcquireSRWLockShared(&m_lock);
	const double rate = m_rate;
	const double volume = m_senderVolume * m_localVolume;
	ReleaseSRWLockShared(&m_lock);

	m_engine->SetVolume(volume);
	if (rate != m_appliedRate) {
		m_appliedRate = rate;
		if (rate > 0.0) {
			m_engine->SetDefaultPlaybackRate(rate);
			m_engine->SetPlaybackRate(rate);
			m_engine->Play();
		} else {
			m_engine->Pause();
		}
		// The display stays on while the video runs.
		SetThreadExecutionState(rate > 0.0
			? ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
	}
	if (m_engine->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_METADATA) {
		return;
	}
	updateVideoRect();

	const double duration = m_engine->GetDuration();
	const double position = m_engine->GetCurrentTime();
	bool seekNow = false;
	double target = 0.0;
	AcquireSRWLockExclusive(&m_lock);
	if (m_request == m_appliedRequest) {
		m_playback.state = FG_VIDEO_READY;
		// A live stream has no end.
		m_playback.duration = std::isfinite(duration) ? duration : 0.0;
		m_playback.rate = rate;
		seekNow = m_seekPending;
		target = m_playback.position;
		m_seekPending = false;
		// The old position would make the sender's slider jump back.
		if (!seekNow && !m_engine->IsSeeking()) {
			m_playback.position = position;
		}
	}
	ReleaseSRWLockExclusive(&m_lock);
	if (seekNow) {
		m_engine->SetCurrentTime(target);
	}
}

// Fits the video into the view with its own proportions.
void CVideoStream::updateVideoRect()
{
	RECT client = {};
	GetClientRect(m_view, &client);
	DWORD width = 0;
	DWORD height = 0;
	if (client.right <= 0 || client.bottom <= 0 ||
		FAILED(m_engine->GetVideoAspectRatio(&width, &height)) || width == 0 || height == 0) {
		return;
	}
	RECT target = client;
	const LONG fittedHeight = (LONG)MulDiv(client.right, (int)height, (int)width);
	if (fittedHeight <= client.bottom) {
		target.top = (client.bottom - fittedHeight) / 2;
		target.bottom = target.top + fittedHeight;
	} else {
		const LONG fittedWidth = (LONG)MulDiv(client.bottom, (int)width, (int)height);
		target.left = (client.right - fittedWidth) / 2;
		target.right = target.left + fittedWidth;
	}
	if (m_viewSize.cx == client.right && m_viewSize.cy == client.bottom && EqualRect(&target, &m_videoRect)) {
		return;
	}
	IMFMediaEngineEx* engine = NULL;
	if (SUCCEEDED(m_engine->QueryInterface(IID_PPV_ARGS(&engine)))) {
		const MFARGB black = { 0, 0, 0, 255 };
		if (SUCCEEDED(engine->UpdateVideoStream(NULL, &target, &black))) {
			m_viewSize = { client.right, client.bottom };
			m_videoRect = target;
		}
		engine->Release();
	}
}

LRESULT CALLBACK CVideoStream::viewProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	CVideoStream* stream = (CVideoStream*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
	if (message == WM_NCCREATE) {
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lParam)->lpCreateParams);
	}
	if (stream != NULL) {
		switch (message) {
		case WM_LBUTTONDBLCLK:
			stream->m_callbacks.doubleClick();
			return 0;
		case WM_MOUSEMOVE:
			// Windows also sends this without any movement.
			if (lParam != stream->m_cursorPosition) {
				stream->m_cursorPosition = lParam;
				stream->m_cursorHidden = false;
				SetCursor(LoadCursor(NULL, IDC_ARROW));
				SetTimer(hwnd, CURSOR_TIMER, CURSOR_HIDE_DELAY_MS, NULL);
			}
			return 0;
		case WM_TIMER: {
			KillTimer(hwnd, CURSOR_TIMER);
			POINT cursor;
			if (GetCursorPos(&cursor) && WindowFromPoint(cursor) == hwnd) {
				stream->m_cursorHidden = true;
				SetCursor(NULL);
			}
			return 0;
		}
		case WM_SETCURSOR:
			if (stream->m_cursorHidden && LOWORD(lParam) == HTCLIENT) {
				SetCursor(NULL);
				return TRUE;
			}
			break;
		}
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

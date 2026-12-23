#include "AirPlayCore.h"
#include "CSDLPlayer.h"
#include "DebugLogger.h"
#include "FgUtf8Utils.h"
#include <string.h>

// Every export except the callbacks' targets is called on the WPF UI thread.
static CSDLPlayer* g_player = NULL;

AP_API int __cdecl ap_debug_start(const char* commandLine, char* pathOut, int pathOutSize)
{
	if (pathOut != NULL && pathOutSize > 0) {
		pathOut[0] = '\0';
	}
	if (!DebugLogger::Start(commandLine)) {
		return 0;
	}
	if (pathOut != NULL && pathOutSize > 0) {
		strncpy_s(pathOut, (size_t)pathOutSize, DebugLogger::Path().c_str(), _TRUNCATE);
	}
	return 1;
}

AP_API void __cdecl ap_debug_write(const char* category, const char* text)
{
	DebugLogger::Write(category, "%s", text != NULL ? text : "");
}

// Reads the service status once it has left any pending state, waiting up to
// 5 seconds for that.
static bool QuerySettledServiceStatus(SC_HANDLE service, SERVICE_STATUS* status)
{
	for (int i = 0; ; i++) {
		if (!QueryServiceStatus(service, status)) {
			return false;
		}
		bool pending = status->dwCurrentState == SERVICE_START_PENDING ||
			status->dwCurrentState == SERVICE_STOP_PENDING ||
			status->dwCurrentState == SERVICE_CONTINUE_PENDING ||
			status->dwCurrentState == SERVICE_PAUSE_PENDING;
		if (!pending || i >= 50) {
			return true;
		}
		Sleep(100);
	}
}

AP_API int __cdecl ap_check_bonjour(unsigned long* error)
{
	if (error != NULL) {
		*error = 0;
	}
	SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
	if (manager == NULL) {
		return AP_BONJOUR_OK;
	}

	// Starting or resuming the service needs rights many accounts lack. Ask
	// for less each time, so that an account that may only start the service
	// can still do that.
	static const DWORD accessLevels[] = {
		SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_PAUSE_CONTINUE,
		SERVICE_QUERY_STATUS | SERVICE_START,
		SERVICE_QUERY_STATUS | SERVICE_PAUSE_CONTINUE,
		SERVICE_QUERY_STATUS,
	};
	SC_HANDLE service = NULL;
	DWORD access = 0;
	DWORD openError = ERROR_SUCCESS;
	for (DWORD level : accessLevels) {
		service = OpenServiceW(manager, L"Bonjour Service", level);
		if (service != NULL) {
			access = level;
			break;
		}
		openError = GetLastError();
		if (openError != ERROR_ACCESS_DENIED) {
			break;
		}
	}
	if (service == NULL) {
		CloseServiceHandle(manager);
		// Any other failure says nothing about Bonjour, so the receiver gets
		// to try; it reports a start failure of its own.
		return openError == ERROR_SERVICE_DOES_NOT_EXIST ? AP_BONJOUR_MISSING : AP_BONJOUR_OK;
	}

	int result = AP_BONJOUR_OK;
	SERVICE_STATUS status = {};
	if (QuerySettledServiceStatus(service, &status) &&
		(status.dwCurrentState == SERVICE_STOPPED || status.dwCurrentState == SERVICE_PAUSED)) {
		bool paused = status.dwCurrentState == SERVICE_PAUSED;
		if ((access & (paused ? SERVICE_PAUSE_CONTINUE : SERVICE_START)) == 0) {
			result = AP_BONJOUR_STOPPED;
		} else if (paused
			? !ControlService(service, SERVICE_CONTROL_CONTINUE, &status)
			: !StartServiceW(service, 0, NULL)) {
			DWORD startError = GetLastError();
			if (startError != ERROR_SERVICE_ALREADY_RUNNING) {
				result = AP_BONJOUR_START_FAILED;
				if (error != NULL) {
					*error = startError;
				}
			}
		} else if (QuerySettledServiceStatus(service, &status) &&
			(status.dwCurrentState == SERVICE_STOPPED || status.dwCurrentState == SERVICE_PAUSED)) {
			// It was started and gave up again. A service that is still
			// starting counts as available: the receiver retries on its own.
			result = AP_BONJOUR_START_FAILED;
			if (error != NULL) {
				*error = status.dwWin32ExitCode;
			}
		}
	}

	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	return result;
}

AP_API int __cdecl ap_is_receiver_name_valid(const char* name)
{
	return CFgUtf8Utils::IsReceiverNameValid(name) ? 1 : 0;
}

AP_API void __cdecl ap_get_monitor_size(HWND window, int* width, int* height)
{
	unsigned int monitorWidth = 0;
	unsigned int monitorHeight = 0;
	CSDLPlayer::getMonitorSize(window, monitorWidth, monitorHeight);
	if (width != NULL) {
		*width = (int)monitorWidth;
	}
	if (height != NULL) {
		*height = (int)monitorHeight;
	}
}

// A receiver thread stuck in a hung Bonjour call still references the player,
// which is then left allocated.
static void DestroyPlayer()
{
	g_player->stop();
	if (g_player->canDestroy()) {
		delete g_player;
	}
	g_player = NULL;
}

AP_API int __cdecl ap_start(HWND topLevel, const ApCallbacks* callbacks, const ApConfig* config)
{
	if (g_player != NULL || callbacks == NULL || config == NULL) {
		return 0;
	}
	DebugLogger::Write("startup", "AirPlayServer starting; pid=%lu", GetCurrentProcessId());

	g_player = new CSDLPlayer();
	if (!g_player->start(topLevel, *callbacks, *config)) {
		DebugLogger::Write("startup", "player initialization failed");
		DestroyPlayer();
		return 0;
	}
	return 1;
}

AP_API HWND __cdecl ap_get_view(void)
{
	return g_player != NULL ? g_player->viewWindow() : NULL;
}

AP_API HWND __cdecl ap_get_stream_view(void)
{
	return g_player != NULL ? g_player->videoStream().viewWindow() : NULL;
}

AP_API void __cdecl ap_set_config(const ApConfig* config)
{
	if (g_player != NULL && config != NULL) {
		g_player->setConfig(*config);
	}
}

AP_API int __cdecl ap_rotate(void)
{
	return g_player != NULL ? g_player->rotate() : 0;
}

AP_API void __cdecl ap_reset_view(void)
{
	if (g_player != NULL) {
		g_player->resetView();
	}
}

AP_API void __cdecl ap_restart_receiver(void)
{
	if (g_player != NULL) {
		g_player->requestRestart();
	}
}

AP_API void __cdecl ap_disconnect(void)
{
	if (g_player != NULL) {
		g_player->videoStream().close();
		g_player->requestDisconnect();
	}
}

AP_API void __cdecl ap_remote_command(const char* command)
{
	if (g_player != NULL && command != NULL) {
		g_player->requestRemoteCommand(command);
	}
}

AP_API void __cdecl ap_set_capture_privacy(int enabled)
{
	if (g_player != NULL) {
		g_player->setCapturePrivacy(enabled != 0);
	}
}

AP_API void __cdecl ap_get_stats(ApStats* stats)
{
	if (stats == NULL) {
		return;
	}
	if (g_player == NULL) {
		memset(stats, 0, sizeof(*stats));
		return;
	}
	g_player->getStats(stats);
}

AP_API int __cdecl ap_pin_answer(int generation, int allow)
{
	return g_player != NULL && g_player->answerPinApproval((LONG)generation, allow != 0) ? 1 : 0;
}

AP_API void __cdecl ap_pin_dismiss(int generation)
{
	if (g_player != NULL) {
		g_player->dismissPinApproval((LONG)generation);
	}
}

AP_API int __cdecl ap_update_if_idle(unsigned int idleMs, int beginShutdown)
{
	return g_player != NULL && g_player->updateIfIdle(idleMs, beginShutdown != 0) ? 1 : 0;
}

AP_API void __cdecl ap_stop(void)
{
	if (g_player != NULL) {
		DestroyPlayer();
	}
	DebugLogger::Stop();
}

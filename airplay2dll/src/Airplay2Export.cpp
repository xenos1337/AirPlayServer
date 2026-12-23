#include "Airplay2Head.h"
#include "FgAirplayServer.h"
#include <new>

// Why the latest start on this thread failed.
static thread_local int t_lastStartError = FG_SERVER_OK;

static void* startServer(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password,
	unsigned int displayWidth, unsigned int displayHeight, bool videoStreaming, bool compressedOnly)
{
	int error = FG_SERVER_ERROR_OTHER;
	try {
		FgAirplayServer* pServer = new (std::nothrow) FgAirplayServer();
		if (pServer != NULL) {
			error = callback != NULL
				? pServer->start(serverName, raopPort, airplayPort, callback, password,
					displayWidth, displayHeight, videoStreaming, compressedOnly)
				: FG_SERVER_ERROR_OTHER;
			if (error == FG_SERVER_OK) {
				t_lastStartError = FG_SERVER_OK;
				return pServer;
			}
			delete pServer;
		}
	} catch (...) {
		error = FG_SERVER_ERROR_OTHER;
	}
	t_lastStartError = error;
	return NULL;
}

void* fgServerStartWithDisplay(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback, const char* password,
	unsigned int displayWidth, unsigned int displayHeight, int videoStreaming)
{
	return startServer(serverName, raopPort, airplayPort, callback, password,
		displayWidth, displayHeight, videoStreaming != 0, false);
}

void* fgServerStartHeadless(const char* serverName,
	unsigned int raopPort, unsigned int airplayPort,
	IAirServerCallback* callback)
{
	return startServer(serverName, raopPort, airplayPort, callback, NULL, 1920, 1080, false, true);
}

int fgServerLastStartError(void)
{
	return t_lastStartError;
}

int fgServerGetHealth(void* handle)
{
	return handle != NULL ? ((FgAirplayServer*)handle)->health() : FG_SERVER_ERROR_OTHER;
}

void fgServerStop(void* handle) 
{
	if (handle != NULL) {
		FgAirplayServer* pServer = (FgAirplayServer*)handle;
		pServer->stop();

		delete pServer;
	}
}

void fgServerDisconnect(void* handle)
{
	if (handle != NULL) {
		((FgAirplayServer*)handle)->disconnect();
	}
}

void fgServerRevokePinApproval(void* handle)
{
	if (handle != NULL) {
		((FgAirplayServer*)handle)->revokePinApproval();
	}
}

int fgServerRemoteCommand(void* handle, const char* command)
{
	return handle != NULL && ((FgAirplayServer*)handle)->sendRemoteCommand(command) ? 1 : 0;
}

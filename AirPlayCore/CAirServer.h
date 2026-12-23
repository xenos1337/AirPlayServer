#pragma once
#include <cstddef>

class CSDLPlayer;
class CAirServerCallback;

// Owns the receiver instance. Every method must be called on one thread
// (CSDLPlayer's server thread).
class CAirServer
{
public:
	CAirServer();
	~CAirServer();

public:
	// Replaces a running receiver. Returns FG_SERVER_OK or the reason the
	// receiver could not be started.
	int start(CSDLPlayer* pPlayer, const char* serverName = NULL,
		const char* password = NULL, unsigned int displayWidth = 1920,
		unsigned int displayHeight = 1080, bool videoStreaming = false);
	void stop();
	bool isRunning() const { return m_pServer != NULL; }
	// FG_SERVER_OK while the receiver is listening and advertised.
	int health() const;
	void disconnectSender();
	void revokePinApproval();
	bool sendRemoteCommand(const char* command);

private:
	CAirServerCallback* m_pCallback;
	void* m_pServer;
};


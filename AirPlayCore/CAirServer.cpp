#include "CAirServer.h"
#include "CSDLPlayer.h"
#include "CAirServerCallback.h"
#include "FgUtf8Utils.h"

CAirServer::CAirServer()
	: m_pCallback(NULL)
    , m_pPlayer(NULL)
    , m_pServer(NULL)
{
    m_pCallback = new CAirServerCallback();
}

CAirServer::~CAirServer()
{
    delete m_pCallback;
    stop();
}

bool getHostName(char hostName[512]) 
{
	WSADATA wsaData;
	WSAStartup(MAKEWORD(2, 2), &wsaData);

	gethostname(hostName, 511);
	if (strlen(hostName) > 0)
	{
		return true;
	}
	else
	{
		DWORD n = 511;

		if (::GetComputerNameA(hostName, &n))
		{
			if (n > 2)
			{
				hostName[n] = '\0';
				return true;
			}
		}
	}
	return false;
}

void CAirServer::start(CSDLPlayer* pPlayer, const char* serverName,
	const char* password, unsigned int displayWidth, unsigned int displayHeight)
{
    stop();
    m_pPlayer = pPlayer;
    m_pCallback->setPlayer(pPlayer);
	char hostName[512];
	memset(hostName, 0, sizeof(hostName));
	getHostName(hostName);
	
	char finalServerName[1024] = { 0 };
	if (serverName != NULL && strlen(serverName) > 0) {
		sprintf_s(finalServerName, 1024, "%s", serverName);
	} else {
		sprintf_s(finalServerName, 1024, "%s", hostName);
	}
	if (!CFgUtf8Utils::IsReceiverNameValid(finalServerName)) {
		strcpy_s(finalServerName, "AirPlay Receiver");
	}
    m_pServer = fgServerStartWithDisplay(finalServerName, 5001, 7001,
		m_pCallback, password, displayWidth, displayHeight);
}

void CAirServer::stop()
{
    if (m_pServer != NULL) {
        fgServerStop(m_pServer);
        m_pServer = NULL;
    }
}

void CAirServer::restart(const char* serverName, const char* password,
	unsigned int displayWidth, unsigned int displayHeight)
{
    if (m_pPlayer != NULL) {
        start(m_pPlayer, serverName, password, displayWidth, displayHeight);
    }
}

void CAirServer::disconnectSender()
{
	fgServerDisconnect(m_pServer);
}

bool CAirServer::sendRemoteCommand(const char* command)
{
	return m_pServer != NULL && fgServerRemoteCommand(m_pServer, command) != 0;
}

float CAirServer::setVideoScale(float fRatio)
{
    return fgServerScale(m_pServer, fRatio);
}

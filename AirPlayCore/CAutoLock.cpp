#include "CAutoLock.h"
#include "DebugLogger.h"

CAutoLock::CAutoLock(HANDLE mutex, const char* name)
	: m_mutex(mutex)
	, m_owned(false)
{
	for (int attempt = 1; ; attempt++)
	{
		DWORD result = WaitForSingleObject(m_mutex, 10000);
		// An abandoned mutex is handed to the waiter just like a released one.
		if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED)
		{
			m_owned = true;
			return;
		}
		if (result == WAIT_FAILED)
		{
			DebugLogger::Write("lock", "cannot wait for mutex %s (error %lu)",
				name ? name : "?", GetLastError());
			return;
		}
		DebugLogger::Write("lock", "waiting for mutex %s for %d s", name ? name : "?", attempt * 10);
	}
}

CAutoLock::~CAutoLock()
{
	if (m_owned)
	{
		ReleaseMutex(m_mutex);
	}
}

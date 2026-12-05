#pragma once
#include <Windows.h>

// Holds a slim lock for the lifetime of the object. The lock is not
// recursive.
class CAutoLock
{
public:
	explicit CAutoLock(SRWLOCK& lock) : m_lock(lock) { AcquireSRWLockExclusive(&m_lock); }
	~CAutoLock() { ReleaseSRWLockExclusive(&m_lock); }

private:
	CAutoLock(const CAutoLock&);
	CAutoLock& operator=(const CAutoLock&);

	SRWLOCK& m_lock;
};

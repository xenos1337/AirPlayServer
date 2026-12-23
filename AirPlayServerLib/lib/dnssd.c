/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

/* These defines allow us to compile on iOS */
#ifndef __has_feature
# define __has_feature(x) 0
#endif
#ifndef __has_extension
# define __has_extension __has_feature
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <stdint.h>

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "dnssd.h"
#include "dnssdint.h"
#include "global.h"
#include "compat.h"
#include "utils.h"

#define MAX_DEVICEID 18
/* A DNS-SD instance name is one label: up to 63 bytes and the terminator */
#define MAX_SERVNAME 64

/* How often the monitor thread looks for news from the Bonjour service */
#define DNSSD_MONITOR_INTERVAL_MS 1000
/* Longest wait for the rest of a reply the service has started to send */
#define DNSSD_RECEIVE_TIMEOUT_MS 2000

#if defined(HAVE_LIBDL) && !defined(__APPLE__)
# define USE_LIBDL 1
#else
# define USE_LIBDL 0
#endif

#if defined(WIN32) || USE_LIBDL
# ifdef WIN32
#  include <stdint.h>
#  include <wchar.h>
#  if !defined(EFI32) && !defined(EFI64)
#   define DNSSD_STDCALL __stdcall
#  else
#   define DNSSD_STDCALL
#  endif
# else
#  include <dlfcn.h>
#  define DNSSD_STDCALL
# endif

typedef struct _DNSServiceRef_t *DNSServiceRef;
typedef union _TXTRecordRef_t { char PrivateData[16]; char *ForceNaturalAlignment; } TXTRecordRef;

typedef uint32_t DNSServiceFlags;
typedef int32_t  DNSServiceErrorType;

typedef void (DNSSD_STDCALL *DNSServiceRegisterReply)
    (
    DNSServiceRef                       sdRef,
    DNSServiceFlags                     flags,
    DNSServiceErrorType                 errorCode,
    const char                          *name,
    const char                          *regtype,
    const char                          *domain,
    void                                *context
    );
typedef void (DNSSD_STDCALL *DNSServiceResolveReply)
    (
    DNSServiceRef                       sdRef,
    DNSServiceFlags                     flags,
    uint32_t                            interfaceIndex,
    DNSServiceErrorType                 errorCode,
    const char                          *fullname,
    const char                          *hosttarget,
    uint16_t                            port,
    uint16_t                            txtLen,
    const unsigned char                 *txtRecord,
    void                                *context
    );

#else
# include <dns_sd.h>
# define DNSSD_STDCALL
#endif

typedef DNSServiceErrorType (DNSSD_STDCALL *DNSServiceRegister_t)
    (
    DNSServiceRef                       *sdRef,
    DNSServiceFlags                     flags,
    uint32_t                            interfaceIndex,
    const char                          *name,
    const char                          *regtype,
    const char                          *domain,
    const char                          *host,
    uint16_t                            port,
    uint16_t                            txtLen,
    const void                          *txtRecord,
    DNSServiceRegisterReply             callBack,
    void                                *context
    );
typedef void (DNSSD_STDCALL *DNSServiceRefDeallocate_t)(DNSServiceRef sdRef);
typedef DNSServiceErrorType (DNSSD_STDCALL *DNSServiceResolve_t)
    (
    DNSServiceRef                       *sdRef,
    DNSServiceFlags                     flags,
    uint32_t                            interfaceIndex,
    const char                          *name,
    const char                          *regtype,
    const char                          *domain,
    DNSServiceResolveReply              callBack,
    void                                *context
    );
typedef DNSServiceErrorType (DNSSD_STDCALL *DNSServiceProcessResult_t)(DNSServiceRef sdRef);
/* Apple's dnssd.dll returns the socket as an int, the one built with this
 * project as a SOCKET. Reading an int is right for both: only the low 32 bits
 * of a Windows handle are significant and "no socket" is -1 either way. */
typedef int (DNSSD_STDCALL *DNSServiceRefSockFD_t)(DNSServiceRef sdRef);
typedef void (DNSSD_STDCALL *TXTRecordCreate_t)
    (
    TXTRecordRef     *txtRecord,
    uint16_t         bufferLen,
    void             *buffer
    );
typedef void (DNSSD_STDCALL *TXTRecordDeallocate_t)(TXTRecordRef *txtRecord);
typedef DNSServiceErrorType (DNSSD_STDCALL *TXTRecordSetValue_t)
    (
    TXTRecordRef     *txtRecord,
    const char       *key,
    uint8_t          valueSize,
    const void       *value
    );
typedef uint16_t (DNSSD_STDCALL *TXTRecordGetLength_t)(const TXTRecordRef *txtRecord);
typedef const void * (DNSSD_STDCALL *TXTRecordGetBytesPtr_t)(const TXTRecordRef *txtRecord);


#define DNSSD_REGISTRATION_NONE 0 /* not registered */
#define DNSSD_REGISTRATION_HELD 1 /* accepted by the Bonjour service */
#define DNSSD_REGISTRATION_LOST 2 /* the service reported an error or went away */

/* One registration, protected by the mutex of its dnssd_t. Only the thread
 * that registers and unregisters writes ref, monitored and sock, so that
 * thread may read these three without the mutex. */
typedef struct {
	dnssd_t *dnssd;
	DNSServiceRef ref;
	/* Set when the monitor thread can watch the registration through sock */
	int monitored;
	socket_handle_t sock;
	int state;
	/* The instance name the service uses. It differs from the requested
	 * name when the service had to rename the instance after a conflict. */
	char name[MAX_SERVNAME];
} dnssd_registration_t;

struct dnssd_s {
#ifdef WIN32
	HMODULE module;
#elif USE_LIBDL
	void *module;
#endif

	DNSServiceRegister_t       DNSServiceRegister;
	DNSServiceRefDeallocate_t  DNSServiceRefDeallocate;
	TXTRecordCreate_t          TXTRecordCreate;
	TXTRecordSetValue_t        TXTRecordSetValue;
	TXTRecordGetLength_t       TXTRecordGetLength;
	TXTRecordGetBytesPtr_t     TXTRecordGetBytesPtr;
	TXTRecordDeallocate_t      TXTRecordDeallocate;
	/* Optional: needed to find a sender's remote control port and to notice
	 * a registration that fails later or that the service drops. */
	DNSServiceResolve_t        DNSServiceResolve;
	DNSServiceProcessResult_t  DNSServiceProcessResult;
	DNSServiceRefSockFD_t      DNSServiceRefSockFD;

	/* Protects the registrations and monitor_stop. It is never held during
	 * a call into the Bonjour library, so taking it never takes long. */
	mutex_handle_t mutex;
	cond_handle_t monitor_wake;
	int monitor_stop;
	/* Only touched by the thread that registers and unregisters */
	thread_handle_t monitor_thread;
	int monitor_running;

	dnssd_registration_t raop;
	dnssd_registration_t airplay;
};

#ifdef WIN32
/* Loads dnssd.dll from the directory of the module this code is part of, or
 * from the system directory when there is no copy next to the module. It is
 * never looked for in the current directory or on the PATH. */
static HMODULE
dnssd_load_library(void)
{
	static const wchar_t filename[] = L"dnssd.dll";
	/* Any address inside this module */
	static const char anchor = 0;
	/* Longest path Windows returns, with the terminator */
	const DWORD capacity = 32768;
	HMODULE self;
	HMODULE module = NULL;
	wchar_t *path;
	wchar_t *separator;
	DWORD length;
	DWORD attributes;
	int found = 0;

	path = malloc((capacity + sizeof(filename) / sizeof(filename[0])) * sizeof(wchar_t));
	if (path && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
		GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&anchor, &self)) {
		length = GetModuleFileNameW(self, path, capacity);
		separator = length > 0 && length < capacity ? wcsrchr(path, L'\\') : NULL;
		if (separator) {
			wcscpy(separator + 1, filename);
			attributes = GetFileAttributesW(path);
			if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
				found = 1;
				module = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
			}
		}
	}
	free(path);
	if (!found) {
		module = LoadLibraryExW(filename, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	}
	return module;
}
#endif


dnssd_t *
dnssd_init(int *error)
{
	dnssd_t *dnssd;

	if (error) *error = DNSSD_ERROR_NOERROR;

	dnssd = calloc(1, sizeof(dnssd_t));
	if (!dnssd) {
		if (error) *error = DNSSD_ERROR_OUTOFMEM;
		return NULL;
	}

#ifdef WIN32
	dnssd->module = dnssd_load_library();
	if (!dnssd->module) {
		if (error) *error = DNSSD_ERROR_LIBNOTFOUND;
		free(dnssd);
		return NULL;
	}
	dnssd->DNSServiceRegister = (DNSServiceRegister_t)GetProcAddress(dnssd->module, "DNSServiceRegister");
	dnssd->DNSServiceRefDeallocate = (DNSServiceRefDeallocate_t)GetProcAddress(dnssd->module, "DNSServiceRefDeallocate");
	dnssd->TXTRecordCreate = (TXTRecordCreate_t)GetProcAddress(dnssd->module, "TXTRecordCreate");
	dnssd->TXTRecordSetValue = (TXTRecordSetValue_t)GetProcAddress(dnssd->module, "TXTRecordSetValue");
	dnssd->TXTRecordGetLength = (TXTRecordGetLength_t)GetProcAddress(dnssd->module, "TXTRecordGetLength");
	dnssd->TXTRecordGetBytesPtr = (TXTRecordGetBytesPtr_t)GetProcAddress(dnssd->module, "TXTRecordGetBytesPtr");
	dnssd->TXTRecordDeallocate = (TXTRecordDeallocate_t)GetProcAddress(dnssd->module, "TXTRecordDeallocate");
	dnssd->DNSServiceResolve = (DNSServiceResolve_t)GetProcAddress(dnssd->module, "DNSServiceResolve");
	dnssd->DNSServiceProcessResult = (DNSServiceProcessResult_t)GetProcAddress(dnssd->module, "DNSServiceProcessResult");
	dnssd->DNSServiceRefSockFD = (DNSServiceRefSockFD_t)GetProcAddress(dnssd->module, "DNSServiceRefSockFD");

	if (!dnssd->DNSServiceRegister || !dnssd->DNSServiceRefDeallocate || !dnssd->TXTRecordCreate ||
	    !dnssd->TXTRecordSetValue || !dnssd->TXTRecordGetLength || !dnssd->TXTRecordGetBytesPtr ||
	    !dnssd->TXTRecordDeallocate) {
		if (error) *error = DNSSD_ERROR_PROCNOTFOUND;
		FreeLibrary(dnssd->module);
		free(dnssd);
		return NULL;
	}
#elif USE_LIBDL
	dnssd->module = dlopen("libdns_sd.so", RTLD_LAZY);
	if (!dnssd->module) {
		if (error) *error = DNSSD_ERROR_LIBNOTFOUND;
		free(dnssd);
		return NULL;
	}
	dnssd->DNSServiceRegister = (DNSServiceRegister_t)dlsym(dnssd->module, "DNSServiceRegister");
	dnssd->DNSServiceRefDeallocate = (DNSServiceRefDeallocate_t)dlsym(dnssd->module, "DNSServiceRefDeallocate");
	dnssd->TXTRecordCreate = (TXTRecordCreate_t)dlsym(dnssd->module, "TXTRecordCreate");
	dnssd->TXTRecordSetValue = (TXTRecordSetValue_t)dlsym(dnssd->module, "TXTRecordSetValue");
	dnssd->TXTRecordGetLength = (TXTRecordGetLength_t)dlsym(dnssd->module, "TXTRecordGetLength");
	dnssd->TXTRecordGetBytesPtr = (TXTRecordGetBytesPtr_t)dlsym(dnssd->module, "TXTRecordGetBytesPtr");
	dnssd->TXTRecordDeallocate = (TXTRecordDeallocate_t)dlsym(dnssd->module, "TXTRecordDeallocate");
	dnssd->DNSServiceResolve = (DNSServiceResolve_t)dlsym(dnssd->module, "DNSServiceResolve");
	dnssd->DNSServiceProcessResult = (DNSServiceProcessResult_t)dlsym(dnssd->module, "DNSServiceProcessResult");
	dnssd->DNSServiceRefSockFD = (DNSServiceRefSockFD_t)dlsym(dnssd->module, "DNSServiceRefSockFD");

	if (!dnssd->DNSServiceRegister || !dnssd->DNSServiceRefDeallocate || !dnssd->TXTRecordCreate ||
	    !dnssd->TXTRecordSetValue || !dnssd->TXTRecordGetLength || !dnssd->TXTRecordGetBytesPtr ||
	    !dnssd->TXTRecordDeallocate) {
		if (error) *error = DNSSD_ERROR_PROCNOTFOUND;
		dlclose(dnssd->module);
		free(dnssd);
		return NULL;
	}
#else
	dnssd->DNSServiceRegister = &DNSServiceRegister;
	dnssd->DNSServiceRefDeallocate = &DNSServiceRefDeallocate;
	dnssd->TXTRecordCreate = &TXTRecordCreate;
	dnssd->TXTRecordSetValue = &TXTRecordSetValue;
	dnssd->TXTRecordGetLength = &TXTRecordGetLength;
	dnssd->TXTRecordGetBytesPtr = &TXTRecordGetBytesPtr;
	dnssd->TXTRecordDeallocate = &TXTRecordDeallocate;
	dnssd->DNSServiceResolve = &DNSServiceResolve;
	dnssd->DNSServiceProcessResult = &DNSServiceProcessResult;
	dnssd->DNSServiceRefSockFD = &DNSServiceRefSockFD;
#endif

	MUTEX_CREATE(dnssd->mutex);
	COND_CREATE(dnssd->monitor_wake);
#ifdef WIN32
	if (!dnssd->mutex || !dnssd->monitor_wake) {
		if (error) *error = DNSSD_ERROR_OUTOFMEM;
		if (dnssd->mutex) {
			MUTEX_DESTROY(dnssd->mutex);
		}
		COND_DESTROY(dnssd->monitor_wake);
		FreeLibrary(dnssd->module);
		free(dnssd);
		return NULL;
	}
#endif
	dnssd->raop.dnssd = dnssd;
	dnssd->airplay.dnssd = dnssd;

	return dnssd;
}

/* Stores the socket of a service reference in sock. Returns 0 if it has none. */
static int
dnssd_ref_socket(dnssd_t *dnssd, DNSServiceRef ref, socket_handle_t *sock)
{
	int fd = dnssd->DNSServiceRefSockFD(ref);

	if (fd == -1) {
		return 0;
	}
	*sock = (socket_handle_t)fd;
	return 1;
}

/* DNSServiceProcessResult reads a whole reply with blocking calls. A service
 * that stops in the middle of one would keep the caller there for good, so
 * the wait for the rest of a reply gets a limit, after which the call returns
 * an error. Without the limit everything else still works, so a failure to
 * set it is ignored. */
static void
dnssd_limit_receive(socket_handle_t sock)
{
#ifdef WIN32
	DWORD timeout = DNSSD_RECEIVE_TIMEOUT_MS;

	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
#else
	struct timeval timeout;

	timeout.tv_sec = DNSSD_RECEIVE_TIMEOUT_MS / 1000;
	timeout.tv_usec = (DNSSD_RECEIVE_TIMEOUT_MS % 1000) * 1000;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
}

/* Called from DNSServiceProcessResult on the monitor thread. */
static void DNSSD_STDCALL
dnssd_register_reply(DNSServiceRef sdRef, DNSServiceFlags flags, DNSServiceErrorType errorCode,
	const char *name, const char *regtype, const char *domain, void *context)
{
	dnssd_registration_t *registration = context;
	dnssd_t *dnssd = registration->dnssd;

	MUTEX_LOCK(dnssd->mutex);
	if (errorCode != 0) {
		registration->state = DNSSD_REGISTRATION_LOST;
	} else if (name) {
		strncpy(registration->name, name, sizeof(registration->name) - 1);
		registration->name[sizeof(registration->name) - 1] = '\0';
	}
	MUTEX_UNLOCK(dnssd->mutex);
}

/* Reads what the service has sent about one registration, if anything. */
static void
dnssd_monitor_service(dnssd_t *dnssd, dnssd_registration_t *registration)
{
	DNSServiceRef ref = NULL;
	socket_handle_t sock = SOCKET_HANDLE_INVALID;
	struct timeval timeout = {0, 0};
	fd_set fds;
	int ready;

	MUTEX_LOCK(dnssd->mutex);
	if (registration->state == DNSSD_REGISTRATION_HELD && registration->monitored) {
		ref = registration->ref;
		sock = registration->sock;
	}
	MUTEX_UNLOCK(dnssd->mutex);
	if (!ref) {
		return;
	}

	FD_ZERO(&fds);
	FD_SET(sock, &fds);
	ready = select((int)sock + 1, &fds, NULL, NULL, &timeout);
	if (ready == 0 || (ready < 0 && SOCKET_GET_ERROR() == SOCKET_ERRORNAME(EINTR))) {
		return;
	}

	/* The socket is readable when a reply is waiting and also when the
	 * service has closed the connection, which DNSServiceProcessResult
	 * reports as an error. If select fails the socket itself is gone. Either
	 * way the registration is lost, and its state then keeps this thread
	 * from calling into the reference again. */
	if (ready < 0 || dnssd->DNSServiceProcessResult(ref) != 0) {
		MUTEX_LOCK(dnssd->mutex);
		registration->state = DNSSD_REGISTRATION_LOST;
		MUTEX_UNLOCK(dnssd->mutex);
	}
}

/* From dnssd_monitor_start until dnssd_monitor_stop returns, this thread is
 * the only one that calls into the registered service references. It looks at
 * them at an interval instead of waiting in select, so that it can be stopped
 * at once. */
static THREAD_RETVAL
dnssd_monitor_thread(void *arg)
{
	dnssd_t *dnssd = arg;

	MUTEX_LOCK(dnssd->mutex);
	while (!dnssd->monitor_stop) {
		MUTEX_UNLOCK(dnssd->mutex);
		dnssd_monitor_service(dnssd, &dnssd->raop);
		dnssd_monitor_service(dnssd, &dnssd->airplay);
		MUTEX_LOCK(dnssd->mutex);
		if (!dnssd->monitor_stop) {
			cond_wait_ms(&dnssd->monitor_wake, &dnssd->mutex, DNSSD_MONITOR_INTERVAL_MS);
		}
	}
	MUTEX_UNLOCK(dnssd->mutex);

	return 0;
}

/* Starts the monitor thread unless it is running or has nothing to watch. If
 * the thread cannot be created nothing can vouch for the registrations it
 * should watch, so they are marked as lost and -1 is returned. */
static int
dnssd_monitor_start(dnssd_t *dnssd)
{
	if (dnssd->monitor_running || (!dnssd->raop.monitored && !dnssd->airplay.monitored)) {
		return 0;
	}
	MUTEX_LOCK(dnssd->mutex);
	dnssd->monitor_stop = 0;
	MUTEX_UNLOCK(dnssd->mutex);
	THREAD_CREATE(dnssd->monitor_thread, dnssd_monitor_thread, dnssd);
	if (!dnssd->monitor_thread) {
		MUTEX_LOCK(dnssd->mutex);
		if (dnssd->raop.monitored) {
			dnssd->raop.state = DNSSD_REGISTRATION_LOST;
		}
		if (dnssd->airplay.monitored) {
			dnssd->airplay.state = DNSSD_REGISTRATION_LOST;
		}
		MUTEX_UNLOCK(dnssd->mutex);
		return -1;
	}
	dnssd->monitor_running = 1;
	return 0;
}

/* Stops the monitor thread and waits until it is gone. */
static void
dnssd_monitor_stop(dnssd_t *dnssd)
{
	if (!dnssd->monitor_running) {
		return;
	}
	MUTEX_LOCK(dnssd->mutex);
	dnssd->monitor_stop = 1;
	COND_SIGNAL(dnssd->monitor_wake);
	MUTEX_UNLOCK(dnssd->mutex);
	THREAD_JOIN(dnssd->monitor_thread);
	dnssd->monitor_running = 0;
}

/* Ends a registration. The monitor thread must not be running. */
static void
dnssd_registration_release(dnssd_t *dnssd, dnssd_registration_t *registration)
{
	DNSServiceRef ref = registration->ref;

	if (!ref) {
		return;
	}
	MUTEX_LOCK(dnssd->mutex);
	registration->ref = NULL;
	registration->monitored = 0;
	registration->state = DNSSD_REGISTRATION_NONE;
	MUTEX_UNLOCK(dnssd->mutex);
	dnssd->DNSServiceRefDeallocate(ref);
}

static void
dnssd_unregister_service(dnssd_t *dnssd, dnssd_registration_t *registration)
{
	if (!registration->ref) {
		return;
	}
	/* The monitor thread may be using the reference, so it has to be gone
	 * before the reference is. It then goes on watching the other one. */
	dnssd_monitor_stop(dnssd);
	dnssd_registration_release(dnssd, registration);
	dnssd_monitor_start(dnssd);
}

static int
dnssd_register_service(dnssd_t *dnssd, dnssd_registration_t *registration, const char *name,
	const char *regtype, unsigned short port, const TXTRecordRef *txtRecord)
{
	DNSServiceRef ref = NULL;
	socket_handle_t sock = SOCKET_HANDLE_INVALID;
	int monitored = 0;

	/* Registering again replaces the registration */
	dnssd_unregister_service(dnssd, registration);

	if (dnssd->DNSServiceRegister(&ref,
		0, 0, /* kDNSServiceInterfaceIndexAny */
		name, regtype,
		NULL, NULL,
		htons(port),
		dnssd->TXTRecordGetLength(txtRecord),
		dnssd->TXTRecordGetBytesPtr(txtRecord),
		dnssd_register_reply, registration) != 0 || !ref) {
		return -1;
	}

	/* A library without these two functions cannot tell what becomes of
	 * the registration, which then counts as held for as long as it exists. */
	if (dnssd->DNSServiceProcessResult && dnssd->DNSServiceRefSockFD &&
	    dnssd_ref_socket(dnssd, ref, &sock)) {
		dnssd_limit_receive(sock);
		monitored = 1;
	}

	/* The monitor thread may be running for the other registration. It only
	 * sees this one, and calls into its reference, once this is done. */
	MUTEX_LOCK(dnssd->mutex);
	registration->ref = ref;
	registration->monitored = monitored;
	registration->sock = sock;
	registration->state = DNSSD_REGISTRATION_HELD;
	strncpy(registration->name, name, sizeof(registration->name) - 1);
	registration->name[sizeof(registration->name) - 1] = '\0';
	MUTEX_UNLOCK(dnssd->mutex);

	if (dnssd_monitor_start(dnssd) < 0) {
		dnssd_registration_release(dnssd, registration);
		return -1;
	}
	return 0;
}

static int
dnssd_name_valid(const char *name)
{
	size_t length = strlen(name);

	return length > 0 && length <= DNSSD_MAX_NAME_BYTES;
}

/* Adds one "key=value" string to a TXT record. Returns 0 on success. */
static int
dnssd_txt_set(dnssd_t *dnssd, TXTRecordRef *txtRecord, const char *key, const char *value)
{
	size_t length = strlen(value);

	if (length > UINT8_MAX || dnssd->TXTRecordSetValue(txtRecord, key, (uint8_t)length, value) != 0) {
		return -1;
	}
	return 0;
}

void
dnssd_destroy(dnssd_t *dnssd)
{
	if (dnssd) {
		dnssd_monitor_stop(dnssd);
		dnssd_registration_release(dnssd, &dnssd->raop);
		dnssd_registration_release(dnssd, &dnssd->airplay);
		COND_DESTROY(dnssd->monitor_wake);
		MUTEX_DESTROY(dnssd->mutex);
#ifdef WIN32
		FreeLibrary(dnssd->module);
#elif USE_LIBDL
		dlclose(dnssd->module);
#endif
		free(dnssd);
	}
}

int
dnssd_is_registered(dnssd_t *dnssd)
{
	int registered;

	assert(dnssd);

	MUTEX_LOCK(dnssd->mutex);
	registered = dnssd->raop.state != DNSSD_REGISTRATION_LOST &&
	             dnssd->airplay.state != DNSSD_REGISTRATION_LOST;
	MUTEX_UNLOCK(dnssd->mutex);

	return registered;
}

int
dnssd_register_raop(dnssd_t *dnssd, const char *name, unsigned short port, const char *hwaddr, int hwaddrlen, int password, int video)
{
	TXTRecordRef txtRecord;
	char servname[MAX_SERVNAME];
	char features[32];
	int ret;

	assert(dnssd);
	assert(name);
	assert(hwaddr);

	if (!dnssd_name_valid(name)) {
		return -1;
	}
	ret = utils_hwaddr_raop(servname, sizeof(servname), hwaddr, hwaddrlen);
	if (ret < 0) {
		return -1;
	}
	if (sizeof(servname) < strlen(servname) + 1 + strlen(name) + 1) {
		return -1;
	}
	strncat(servname, "@", sizeof(servname) - strlen(servname) - 1);
	strncat(servname, name, sizeof(servname) - strlen(servname) - 1);

	snprintf(features, sizeof(features), "0x%X,0x%X",
		GLOBAL_FEATURES_1 | (video ? GLOBAL_FEATURES_VIDEO : 0U), GLOBAL_FEATURES_2);

	/* A record that lacks one of its strings is not advertised */
	dnssd->TXTRecordCreate(&txtRecord, 0, NULL);
	if (dnssd_txt_set(dnssd, &txtRecord, "txtvers", RAOP_TXTVERS) ||
	    dnssd_txt_set(dnssd, &txtRecord, "ch", RAOP_CH) ||
	    dnssd_txt_set(dnssd, &txtRecord, "cn", RAOP_CN) ||
	    dnssd_txt_set(dnssd, &txtRecord, "et", RAOP_ET) ||
	    dnssd_txt_set(dnssd, &txtRecord, "sv", RAOP_SV) ||
	    dnssd_txt_set(dnssd, &txtRecord, "da", RAOP_DA) ||
	    dnssd_txt_set(dnssd, &txtRecord, "sr", RAOP_SR) ||
	    dnssd_txt_set(dnssd, &txtRecord, "ss", RAOP_SS) ||
	    dnssd_txt_set(dnssd, &txtRecord, "pw", password ? "true" : "false") ||
	    dnssd_txt_set(dnssd, &txtRecord, "vn", RAOP_VN) ||
	    dnssd_txt_set(dnssd, &txtRecord, "tp", RAOP_TP) ||
	    dnssd_txt_set(dnssd, &txtRecord, "md", RAOP_MD) ||
	    dnssd_txt_set(dnssd, &txtRecord, "vs", GLOBAL_VERSION) ||
	    dnssd_txt_set(dnssd, &txtRecord, "sm", RAOP_SM) ||
	    dnssd_txt_set(dnssd, &txtRecord, "ek", RAOP_EK) ||
	    dnssd_txt_set(dnssd, &txtRecord, "sf", password ? "0x84" : RAOP_SF) ||
	    dnssd_txt_set(dnssd, &txtRecord, "ft", features) ||
	    dnssd_txt_set(dnssd, &txtRecord, "am", GLOBAL_MODEL)) {
		ret = -1;
	} else {
		ret = dnssd_register_service(dnssd, &dnssd->raop, servname, "_raop._tcp", port, &txtRecord);
	}
	dnssd->TXTRecordDeallocate(&txtRecord);

	return ret;
}

int
dnssd_register_airplay(dnssd_t *dnssd, const char *name, unsigned short port,
	const char *hwaddr, int hwaddrlen, int password, int video)
{
	TXTRecordRef txtRecord;
	char deviceid[3*MAX_HWADDR_LEN];
	char features[32];
	int ret;

	assert(dnssd);
	assert(name);
	assert(hwaddr);

	if (!dnssd_name_valid(name)) {
		return -1;
	}
	ret = utils_hwaddr_airplay(deviceid, sizeof(deviceid), hwaddr, hwaddrlen);
	if (ret < 0) {
		return -1;
	}

	snprintf(features, sizeof(features), "0x%X,0x%X",
		GLOBAL_FEATURES_1 | (video ? GLOBAL_FEATURES_VIDEO : 0U), GLOBAL_FEATURES_2);

	dnssd->TXTRecordCreate(&txtRecord, 0, NULL);
	if (dnssd_txt_set(dnssd, &txtRecord, "srcvers", GLOBAL_VERSION) ||
	    dnssd_txt_set(dnssd, &txtRecord, "deviceid", deviceid) ||
	    dnssd_txt_set(dnssd, &txtRecord, "features", features) ||
	    dnssd_txt_set(dnssd, &txtRecord, "model", GLOBAL_MODEL) ||
	    dnssd_txt_set(dnssd, &txtRecord, "flags", RAOP_SF) ||
	    dnssd_txt_set(dnssd, &txtRecord, "pw", password ? "true" : "false") ||
	    dnssd_txt_set(dnssd, &txtRecord, "vv", RAOP_VV)) {
		ret = -1;
	} else {
		ret = dnssd_register_service(dnssd, &dnssd->airplay, name, "_airplay._tcp", port, &txtRecord);
	}
	dnssd->TXTRecordDeallocate(&txtRecord);

	return ret;
}

void
dnssd_unregister_raop(dnssd_t *dnssd)
{
	assert(dnssd);

	dnssd_unregister_service(dnssd, &dnssd->raop);
}

typedef struct {
	int done;
	unsigned short port;
} dnssd_resolve_result_t;

static void DNSSD_STDCALL
dnssd_resolve_reply(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
	DNSServiceErrorType errorCode, const char *fullname, const char *hosttarget,
	uint16_t port, uint16_t txtLen, const unsigned char *txtRecord, void *context)
{
	dnssd_resolve_result_t *result = context;
	result->done = 1;
	if (errorCode == 0) {
		result->port = ntohs(port);
	}
}

int
dnssd_resolve_dacp(dnssd_t *dnssd, const char *dacp_id, unsigned short *port, int timeout_ms)
{
	char name[MAX_SERVNAME];
	DNSServiceRef service = NULL;
	dnssd_resolve_result_t result = {0, 0};
	struct timeval timeout;
	fd_set fds;
	socket_handle_t sock;
	int length;

	assert(dnssd);
	if (!dnssd->DNSServiceResolve || !dnssd->DNSServiceProcessResult || !dnssd->DNSServiceRefSockFD ||
		!dacp_id || !port) {
		return -1;
	}
	/* The id comes from the sender. Cut short, the name would be that of
	 * some other instance, so an id that does not fit is refused. */
	length = snprintf(name, sizeof(name), "iTunes_Ctrl_%s", dacp_id);
	if (length < 0 || length >= (int)sizeof(name)) {
		return -1;
	}
	if (dnssd->DNSServiceResolve(&service, 0, 0, name, "_dacp._tcp", "local.",
		dnssd_resolve_reply, &result) != 0) {
		return -1;
	}
	if (dnssd_ref_socket(dnssd, service, &sock)) {
		dnssd_limit_receive(sock);
		FD_ZERO(&fds);
		FD_SET(sock, &fds);
		timeout.tv_sec = timeout_ms / 1000;
		timeout.tv_usec = (timeout_ms % 1000) * 1000;
		if (select((int)sock + 1, &fds, NULL, NULL, &timeout) > 0) {
			dnssd->DNSServiceProcessResult(service);
		}
	}
	dnssd->DNSServiceRefDeallocate(service);
	if (!result.done || result.port == 0) {
		return -1;
	}
	*port = result.port;
	return 0;
}

void
dnssd_unregister_airplay(dnssd_t *dnssd)
{
	assert(dnssd);

	dnssd_unregister_service(dnssd, &dnssd->airplay);
}

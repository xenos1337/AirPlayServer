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
#define MAX_SERVNAME 256

#if defined(HAVE_LIBDL) && !defined(__APPLE__)
# define USE_LIBDL 1
#else
# define USE_LIBDL 0
#endif

#if defined(WIN32) || USE_LIBDL
# ifdef WIN32
#  include <stdint.h>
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
# ifdef WIN32
typedef SOCKET dnssd_sock_t;
# else
typedef int dnssd_sock_t;
# endif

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
typedef dnssd_sock_t (DNSSD_STDCALL *DNSServiceRefSockFD_t)(DNSServiceRef sdRef);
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
	/* Optional: only needed to find a sender's remote control port. */
	DNSServiceResolve_t        DNSServiceResolve;
	DNSServiceProcessResult_t  DNSServiceProcessResult;
	DNSServiceRefSockFD_t      DNSServiceRefSockFD;

	DNSServiceRef raopService;
	DNSServiceRef airplayService;
};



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
	dnssd->module = LoadLibraryA("dnssd.dll");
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

	return dnssd;
}

void
dnssd_destroy(dnssd_t *dnssd)
{
	if (dnssd) {
#ifdef WIN32
		FreeLibrary(dnssd->module);
#elif USE_LIBDL
		dlclose(dnssd->module);
#endif
		free(dnssd);
	}
}

static void __stdcall MyRegisterServiceReply
(
	DNSServiceRef                       sdRef,
	DNSServiceFlags                     flags,
	DNSServiceErrorType                 errorCode,
	const char* name,
	const char* regtype,
	const char* domain,
	void* context
)
{
}

int
dnssd_register_raop(dnssd_t *dnssd, const char *name, unsigned short port, const char *hwaddr, int hwaddrlen, int password)
{
	TXTRecordRef txtRecord;
	char servname[MAX_SERVNAME];
	char features[32];
	int ret;

	assert(dnssd);
	assert(name);
	assert(hwaddr);

	ret = utils_hwaddr_raop(servname, sizeof(servname), hwaddr, hwaddrlen);
	if (ret < 0) {
		return -1;
	}
	if (sizeof(servname) < strlen(servname) + 1 + strlen(name) + 1) {
		return -1;
	}
	strncat(servname, "@", sizeof(servname) - strlen(servname) - 1);
	strncat(servname, name, sizeof(servname) - strlen(servname) - 1);

	snprintf(features, sizeof(features), "0x%X,0x%X", GLOBAL_FEATURES_1, GLOBAL_FEATURES_2);

	dnssd->TXTRecordCreate(&txtRecord, 0, NULL);
	dnssd->TXTRecordSetValue(&txtRecord, "txtvers", strlen(RAOP_TXTVERS), RAOP_TXTVERS);
	dnssd->TXTRecordSetValue(&txtRecord, "ch", strlen(RAOP_CH), RAOP_CH);
	dnssd->TXTRecordSetValue(&txtRecord, "cn", strlen(RAOP_CN), RAOP_CN);
	dnssd->TXTRecordSetValue(&txtRecord, "et", strlen(RAOP_ET), RAOP_ET);
	dnssd->TXTRecordSetValue(&txtRecord, "sv", strlen(RAOP_SV), RAOP_SV);
	dnssd->TXTRecordSetValue(&txtRecord, "da", strlen(RAOP_DA), RAOP_DA);
	dnssd->TXTRecordSetValue(&txtRecord, "sr", strlen(RAOP_SR), RAOP_SR);
	dnssd->TXTRecordSetValue(&txtRecord, "ss", strlen(RAOP_SS), RAOP_SS);
	dnssd->TXTRecordSetValue(&txtRecord, "pw",
		password ? strlen("true") : strlen("false"),
		password ? "true" : "false");
	dnssd->TXTRecordSetValue(&txtRecord, "vn", strlen(RAOP_VN), RAOP_VN);
	dnssd->TXTRecordSetValue(&txtRecord, "tp", strlen(RAOP_TP), RAOP_TP);
	dnssd->TXTRecordSetValue(&txtRecord, "md", strlen(RAOP_MD), RAOP_MD);
	dnssd->TXTRecordSetValue(&txtRecord, "vs", strlen(GLOBAL_VERSION), GLOBAL_VERSION);
	dnssd->TXTRecordSetValue(&txtRecord, "sm", strlen(RAOP_SM), RAOP_SM);
	dnssd->TXTRecordSetValue(&txtRecord, "ek", strlen(RAOP_EK), RAOP_EK);
	dnssd->TXTRecordSetValue(&txtRecord, "sf",
		password ? strlen("0x84") : strlen(RAOP_SF),
		password ? "0x84" : RAOP_SF);
	dnssd->TXTRecordSetValue(&txtRecord, "ft", strlen(features), features);
	dnssd->TXTRecordSetValue(&txtRecord, "am", strlen(GLOBAL_MODEL), GLOBAL_MODEL);

	dnssd->raopService = NULL;
	ret = dnssd->DNSServiceRegister(&dnssd->raopService,
		0, 0, /* kDNSServiceInterfaceIndexAny */
		servname, "_raop._tcp",
		NULL, NULL,
		htons(port),
		dnssd->TXTRecordGetLength(&txtRecord),
		dnssd->TXTRecordGetBytesPtr(&txtRecord),
		MyRegisterServiceReply, NULL);
	dnssd->TXTRecordDeallocate(&txtRecord);

	if (ret != 0) {
		dnssd->raopService = NULL;
		return -1;
	}

	return 1;
}

int
dnssd_register_airplay(dnssd_t *dnssd, const char *name, unsigned short port,
	const char *hwaddr, int hwaddrlen, int password)
{
	TXTRecordRef txtRecord;
	char deviceid[3*MAX_HWADDR_LEN];
	char features[32];
	int ret;

	assert(dnssd);
	assert(name);
	assert(hwaddr);

	ret = utils_hwaddr_airplay(deviceid, sizeof(deviceid), hwaddr, hwaddrlen);
	if (ret < 0) {
		return -1;
	}

	snprintf(features, sizeof(features), "0x%X,0x%X", GLOBAL_FEATURES_1, GLOBAL_FEATURES_2);

	dnssd->TXTRecordCreate(&txtRecord, 0, NULL);
	dnssd->TXTRecordSetValue(&txtRecord, "srcvers", strlen(GLOBAL_VERSION), GLOBAL_VERSION);
	dnssd->TXTRecordSetValue(&txtRecord, "deviceid", strlen(deviceid), deviceid);
	dnssd->TXTRecordSetValue(&txtRecord, "features", strlen(features), features);
	dnssd->TXTRecordSetValue(&txtRecord, "model", strlen(GLOBAL_MODEL), GLOBAL_MODEL);
	dnssd->TXTRecordSetValue(&txtRecord, "flags", strlen(RAOP_SF), RAOP_SF);
	dnssd->TXTRecordSetValue(&txtRecord, "pw",
		password ? strlen("true") : strlen("false"),
		password ? "true" : "false");
	dnssd->TXTRecordSetValue(&txtRecord, "vv", strlen(RAOP_VV), RAOP_VV);

	dnssd->airplayService = NULL;
	ret = dnssd->DNSServiceRegister(&dnssd->airplayService,
		0, 0, /* kDNSServiceInterfaceIndexAny */
		name, "_airplay._tcp",
		NULL, NULL,
		htons(port),
		dnssd->TXTRecordGetLength(&txtRecord),
		dnssd->TXTRecordGetBytesPtr(&txtRecord),
		MyRegisterServiceReply, NULL);
	dnssd->TXTRecordDeallocate(&txtRecord);

	if (ret != 0) {
		dnssd->airplayService = NULL;
		return -1;
	}

	return 0;
}

void
dnssd_unregister_raop(dnssd_t *dnssd)
{
	assert(dnssd);

	if (dnssd->raopService) {
		dnssd->DNSServiceRefDeallocate(dnssd->raopService);
		dnssd->raopService = NULL;
	}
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
	char name[64];
	DNSServiceRef service = NULL;
	dnssd_resolve_result_t result = {0, 0};
	struct timeval timeout;
	fd_set fds;
	dnssd_sock_t socket;

	assert(dnssd);
	if (!dnssd->DNSServiceResolve || !dnssd->DNSServiceProcessResult || !dnssd->DNSServiceRefSockFD ||
		!dacp_id || !port) {
		return -1;
	}
	snprintf(name, sizeof(name), "iTunes_Ctrl_%s", dacp_id);
	if (dnssd->DNSServiceResolve(&service, 0, 0, name, "_dacp._tcp", "local.",
		dnssd_resolve_reply, &result) != 0) {
		return -1;
	}
	socket = dnssd->DNSServiceRefSockFD(service);
	FD_ZERO(&fds);
	FD_SET(socket, &fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	if (select((int)socket + 1, &fds, NULL, NULL, &timeout) > 0) {
		dnssd->DNSServiceProcessResult(service);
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

	if (dnssd->airplayService) {
		dnssd->DNSServiceRefDeallocate(dnssd->airplayService);
		dnssd->airplayService = NULL;
	}
}

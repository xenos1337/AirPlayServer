#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "Airplay2Head.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

// H264 data for decoding
typedef struct SFgH264Data {
	int pts;
	int size;
	int is_key;
	int width;
	int height;
	unsigned char* data;
}SFgH264Data;

// The H.264 decoder of one sender session.
class FgAirplayChannel
{
public:
	FgAirplayChannel(IAirServerCallback* pCallback);

public:
	long addRef();
	long release();

	// Decodes one access unit and passes the picture, if one comes out, to the
	// callback. Calls from several threads are served one at a time.
	int decodeH264Data(SFgH264Data* data, const char* remoteName, const char* remoteDeviceId);

protected:
	~FgAirplayChannel();

	int initFFmpeg(const void* privatedata, int privatedatalen);
	void unInitFFmpeg();
	bool copyFrame(const AVFrame* pFrame, unsigned int encodedSize);

	volatile long			m_nRef;

	IAirServerCallback*		m_pCallback;

	const AVCodec*			m_pCodec;
	AVCodecContext*			m_pCodecCtx;
	AVFrame*				m_pFrame;
	AVPacket*				m_pPacket;
	bool					m_bCodecOpened;

	// Guards the decoder and m_sVideoFrame.
	SRWLOCK					m_lockVideo;

	SFgVideoFrame			m_sVideoFrame;
	unsigned int			m_frameCapacity;
};

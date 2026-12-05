#include "FgAirplayChannel.h"
#include "CAutoLock.h"
#include <new>
#include <string.h>

// Mirrored screens are far smaller; a stream that claims more is not decoded.
static const int64_t kMaxFramePixels = 8192LL * 4320LL;

FgAirplayChannel::FgAirplayChannel(IAirServerCallback* pCallback)
: m_nRef(1)
, m_pCallback(pCallback)
, m_pCodec(NULL)
, m_pCodecCtx(NULL)
, m_pFrame(NULL)
, m_pPacket(NULL)
, m_bCodecOpened(false)
, m_frameCapacity(0)
{
	memset(&m_sVideoFrame, 0, sizeof(SFgVideoFrame));
	InitializeSRWLock(&m_lockVideo);
}

FgAirplayChannel::~FgAirplayChannel()
{
	m_pCallback = NULL;
	unInitFFmpeg();
	delete[] m_sVideoFrame.data;
	m_sVideoFrame.data = NULL;
}

long FgAirplayChannel::addRef()
{
	return InterlockedIncrement(&m_nRef);
}

long FgAirplayChannel::release()
{
	const long lRef = InterlockedDecrement(&m_nRef);
	if (0 == lRef)
	{
		delete this;
	}
	return lRef;
}

int FgAirplayChannel::initFFmpeg(const void* privatedata, int privatedatalen) {
	if (privatedata == NULL || privatedatalen <= 0) {
		return -1;
	}
	if (m_pCodec == NULL) {
		m_pCodec = avcodec_find_decoder(AV_CODEC_ID_H264);
		if (m_pCodec == NULL) {
			return -1;
		}
	}

	unInitFFmpeg();
	m_pCodecCtx = avcodec_alloc_context3(m_pCodec);
	m_pFrame = av_frame_alloc();
	m_pPacket = av_packet_alloc();
	if (m_pCodecCtx == NULL || m_pFrame == NULL || m_pPacket == NULL) {
		unInitFFmpeg();
		return -1;
	}

	m_pCodecCtx->extradata = (uint8_t*)av_mallocz(privatedatalen + AV_INPUT_BUFFER_PADDING_SIZE);
	if (m_pCodecCtx->extradata == NULL) {
		unInitFFmpeg();
		return -1;
	}
	m_pCodecCtx->extradata_size = privatedatalen;
	memcpy(m_pCodecCtx->extradata, privatedata, privatedatalen);
	m_pCodecCtx->pix_fmt = AV_PIX_FMT_YUV420P;
	m_pCodecCtx->max_pixels = kMaxFramePixels;

	// LOW LATENCY with good performance
	m_pCodecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;  // Low latency mode - output frames immediately
	// Note: NOT using AV_CODEC_FLAG2_FAST - keep full deblocking for clean video
	m_pCodecCtx->thread_count = 4;                   // Multi-threaded decoding
	m_pCodecCtx->thread_type = FF_THREAD_SLICE;     // Slice-based threading (lower latency than frame)

	int res = avcodec_open2(m_pCodecCtx, m_pCodec, NULL);
	if (res < 0)
	{
		if (m_pCallback != NULL) {
			m_pCallback->log(3, "Failed to initialize the H.264 decoder");
		}
		unInitFFmpeg();
		return -1;
	}

	m_bCodecOpened = true;

	return 0;
}

void FgAirplayChannel::unInitFFmpeg()
{
	m_bCodecOpened = false;
	// Frees the extradata as well.
	avcodec_free_context(&m_pCodecCtx);
	av_frame_free(&m_pFrame);
	av_packet_free(&m_pPacket);
}

static void copyPlane(unsigned char* dst, const unsigned char* src, int srcPitch,
	unsigned int rowBytes, unsigned int rows)
{
	for (unsigned int row = 0; row < rows; ++row) {
		memcpy(dst, src, rowBytes);
		dst += rowBytes;
		src += srcPitch;
	}
}

// Copies the picture into m_sVideoFrame without the decoder's line padding, so
// that its size depends on the picture's width and height alone.
bool FgAirplayChannel::copyFrame(const AVFrame* pFrame, unsigned int encodedSize)
{
	if (pFrame->format != AV_PIX_FMT_YUV420P && pFrame->format != AV_PIX_FMT_YUVJ420P) {
		return false;
	}
	if (pFrame->width <= 0 || pFrame->height <= 0 ||
		(int64_t)pFrame->width * pFrame->height > kMaxFramePixels) {
		return false;
	}
	const unsigned int width = (unsigned int)pFrame->width;
	const unsigned int height = (unsigned int)pFrame->height;
	const unsigned int chromaWidth = (width + 1) / 2;
	const unsigned int chromaHeight = (height + 1) / 2;
	if (pFrame->data[0] == NULL || pFrame->data[1] == NULL || pFrame->data[2] == NULL ||
		pFrame->linesize[0] < (int)width || pFrame->linesize[1] < (int)chromaWidth ||
		pFrame->linesize[2] < (int)chromaWidth) {
		return false;
	}

	const unsigned int ySize = width * height;
	const unsigned int chromaSize = chromaWidth * chromaHeight;
	const unsigned int totalSize = ySize + 2 * chromaSize;
	if (totalSize > m_frameCapacity) {
		unsigned char* buffer = new (std::nothrow) unsigned char[totalSize];
		if (buffer == NULL) {
			return false;
		}
		delete[] m_sVideoFrame.data;
		m_sVideoFrame.data = buffer;
		m_frameCapacity = totalSize;
	}

	m_sVideoFrame.width = width;
	m_sVideoFrame.height = height;
	m_sVideoFrame.pts = pFrame->pts;
	m_sVideoFrame.isKey = (pFrame->flags & AV_FRAME_FLAG_KEY) != 0;
	m_sVideoFrame.pitch[0] = width;
	m_sVideoFrame.pitch[1] = chromaWidth;
	m_sVideoFrame.pitch[2] = chromaWidth;
	m_sVideoFrame.dataLen[0] = ySize;
	m_sVideoFrame.dataLen[1] = chromaSize;
	m_sVideoFrame.dataLen[2] = chromaSize;
	m_sVideoFrame.dataTotalLen = totalSize;
	m_sVideoFrame.encodedDataLen = encodedSize;
	copyPlane(m_sVideoFrame.data, pFrame->data[0], pFrame->linesize[0], width, height);
	copyPlane(m_sVideoFrame.data + ySize, pFrame->data[1], pFrame->linesize[1], chromaWidth, chromaHeight);
	copyPlane(m_sVideoFrame.data + ySize + chromaSize, pFrame->data[2], pFrame->linesize[2], chromaWidth, chromaHeight);
	return true;
}

int FgAirplayChannel::decodeH264Data(SFgH264Data* data, const char* remoteName, const char* remoteDeviceId) {
	if (data == NULL || data->data == NULL || data->size <= 0) {
		return -1;
	}

	// One decoder and one frame buffer: serve one caller at a time.
	CAutoLock oLock(m_lockVideo);

	// ULTRA-LOW LATENCY: Initialize decoder on first keyframe, but don't drop P-frames
	// Note: This may cause brief visual artifacts until first I-frame, but eliminates 2-5s wait
	if (data->is_key && !m_bCodecOpened) {
		int ret = initFFmpeg(data->data, data->size);
		if (ret < 0) {
			return ret;
		}
	}
	if (!m_bCodecOpened) {
		return 0;  // Still need codec to be opened before any decoding
	}

	if (av_new_packet(m_pPacket, data->size) < 0) {
		return -1;
	}
	memcpy(m_pPacket->data, data->data, data->size);

	avcodec_send_packet(m_pCodecCtx, m_pPacket);
	av_packet_unref(m_pPacket);

	// Did we get a video frame?
	if (avcodec_receive_frame(m_pCodecCtx, m_pFrame) == 0)
	{
		if (copyFrame(m_pFrame, (unsigned int)data->size) && m_pCallback != NULL)
		{
			m_pCallback->outputVideo(&m_sVideoFrame, remoteName, remoteDeviceId);
		}
		av_frame_unref(m_pFrame);
	}

	return 0;
}

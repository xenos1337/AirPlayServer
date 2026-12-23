#pragma once

#define AIRPLAY_NAME_LEN 128

// Longest receiver name in UTF-8 bytes, without the terminator. The RAOP
// service instance is "<12 hex digits>@<name>" and a DNS-SD label holds 63.
#define AIRPLAY_NAME_MAX_BYTES 50

// Largest cover image passed to IAirServerCallback::coverArtChanged.
#define AIRPLAY_COVER_ART_MAX_BYTES (8 * 1024 * 1024)

// Results of fgServerLastStartError() and fgServerGetHealth().
#define FG_SERVER_OK 0
// dnssd.dll is missing, the Bonjour service does not answer, or it dropped
// the receiver's registration.
#define FG_SERVER_ERROR_BONJOUR 1
// Another program already listens on one of the receiver's TCP ports.
#define FG_SERVER_ERROR_PORT_IN_USE 2
// The receiver name is empty or longer than AIRPLAY_NAME_MAX_BYTES.
#define FG_SERVER_ERROR_INVALID_NAME 3
#define FG_SERVER_ERROR_OTHER 4

// IAirServerCallback::receiverEvent
// A sender started pair-setup or pair-verify.
#define FG_EVENT_PAIRING_STARTED 1
// Pairing data was malformed or its signature was wrong.
#define FG_EVENT_PAIRING_FAILED 2
// One audio packet could not be decoded and was dropped.
#define FG_EVENT_AUDIO_DECODE_ERROR 3
// The mirror data connection dropped; the receiver waits for the sender to
// reconnect it.
#define FG_EVENT_MIRROR_TRANSPORT_LOST 4

// SFgVideoPlayback::state
#define FG_VIDEO_IDLE 0
#define FG_VIDEO_LOADING 1
#define FG_VIDEO_READY 2
// Reached its end, failed or was closed by the receiver's user.
#define FG_VIDEO_FINISHED 3

// A video the receiver plays from a URL.
typedef struct SFgVideoPlayback {
	int state;
	double duration;  // Seconds, 0 if unknown
	double position;  // Seconds
	double rate;      // 0 while paused
} SFgVideoPlayback;

typedef struct SFgAudioFrame {
	unsigned long long pts;
	unsigned int sampleRate;
	unsigned short channels;
	unsigned short bitsPerSample;
	unsigned int dataLen;
	unsigned char* data;
} SFgAudioFrame;

typedef struct SFgH264AccessUnit {
	unsigned long long pts;
	unsigned long long dts;
	unsigned int duration;
	int isKey;
	unsigned int dataLen;
	unsigned char* data;
} SFgH264AccessUnit;

// Decoded video frame: planar YUV 4:2:0 in one buffer, Y then U then V.
// Every plane is tightly packed, so pitch[0] == width and pitch[1] ==
// pitch[2] == (width + 1) / 2. The chroma planes have (height + 1) / 2 rows.
typedef struct SFgVideoFrame {
	unsigned long long pts;
	int isKey;
	unsigned int width;
	unsigned int height;
	unsigned int pitch[3];
	unsigned int dataLen[3];
	unsigned int dataTotalLen;
	unsigned char* data;
	unsigned int encodedDataLen;  // H.264 payload bytes that produced this decoded frame
}SFgVideoFrame;

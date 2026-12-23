#pragma once
#include <Windows.h>
#include "Airplay2Head.h"
#include <queue>
#include <string>
#include "SDL.h"
#undef main
#include "AirPlayCore.h"
#include "CAirServer.h"
#include "CCleanFeedOutput.h"
#include "CVideoStream.h"

typedef struct SAudioFrame {
	unsigned int dataTotal;
	unsigned int dataLeft;
	unsigned char* data;
} SAudioFrame;

typedef std::queue<SAudioFrame*> SAudioFrameQueue;

// ApConfig.quality: when a new frame may replace the one on screen.
enum EQualityPreset
{
	QUALITY_GOOD = 0,      // At most 30 new frames per second
	QUALITY_BALANCED = 1,  // New frames spaced to 60 per second (default)
	QUALITY_FAST = 2       // Every frame as soon as it arrives
};

// Owns the receiver, audio output and the SDL renderer. SDL video runs entirely
// on a private render thread that draws into a child window of the WPF main
// window.
//
// Locks. No two of them are ever held together, and no ApCallbacks function
// is called with one held.
//   m_mutexConfig       m_config
//   m_mutexStats        m_stats
//   m_mutexServer       requests to the server thread
//   m_mutexPinApproval  the PIN prompt and receiver idle time
//   m_mutexVideo        the session record published by the network threads,
//                       the staged frame and the video counters
//   m_mutexAudioDevice  the audio device, the stream format and the resampler
//   m_mutexAudio        the audio queue and what sdlAudioCallback shares with
//                       the producers
//
// Audio ownership: whoever opens, closes or looks at the device, or runs the
// resampler, holds m_mutexAudioDevice; outputAudio holds it from its format
// check until the packet is converted. SDL's audio thread never takes it, so
// it may be held across SDL_OpenAudioDevice and SDL_CloseAudioDevice. The audio
// thread does take m_mutexAudio, which is therefore never held across an SDL
// call. A packet converted under one epoch is only queued while that epoch is
// still current, so closing the device or flushing never leaves a stale packet
// behind.
class CSDLPlayer
{
public:
	CSDLPlayer();
	~CSDLPlayer();

	bool start(HWND topLevel, const ApCallbacks& callbacks, const ApConfig& config);
	void stop();
	HWND viewWindow() const { return m_hwnd; }
	// Plays videos from a URL, next to and independent of the session.
	CVideoStream& videoStream() { return m_videoStream; }
	// False if the receiver thread could not be stopped; the object must then
	// be leaked because that thread, and the network threads it failed to
	// stop, may still use it.
	bool canDestroy() const;

	// UI thread commands
	void setConfig(const ApConfig& config);
	int rotate();
	void resetView();
	void setCapturePrivacy(bool enabled);
	void getStats(ApStats* stats);
	// False if the request was no longer waiting for an answer.
	bool answerPinApproval(LONG generation, bool allow);
	void dismissPinApproval(LONG generation);
	bool updateIfIdle(DWORD idleMs, bool beginShutdown);
	// Re-registers the receiver with Bonjour once no device is connected.
	void requestRestart();
	// Ends the connected sender's session.
	void requestDisconnect();
	void requestRemoteCommand(const char* command);

	static void getMonitorSize(HWND window, unsigned int& width, unsigned int& height);

	// Receiver callbacks (network threads)
	void setConnected(bool connected, const char* deviceName = NULL);
	// The sender stopped or resumed video while its session stays open.
	void setSenderPaused(bool paused);
	// Waits for the UI's allow/deny choice. An allowed PIN stays visible until
	// the UI dismisses it, a sender connects, another request replaces it or
	// it expires.
	bool requestPinApproval(const char* remoteAddress, const char* pin);
	void outputVideo(SFgVideoFrame* data);
	void outputAudio(SFgAudioFrame* data);
	// The sender dropped its queued audio; what is not played yet goes too.
	void flushAudio();
	// Audio volume control (volume in dB: 0.0 = max, -144.0 = mute)
	void setVolume(float dbVolume);
	void setRemoteControlAvailable(bool available);
	// Passed straight to the UI, which keeps the current track.
	void trackInfoChanged(const char* title, const char* artist, const char* album);
	void coverArtChanged(const unsigned char* data, int size);

private:
	struct SServerRequest
	{
		char name[256];
		bool pinEnabled;
		unsigned int displayWidth;
		unsigned int displayHeight;
		bool videoStreaming;
	};

	static DWORD WINAPI renderThreadProc(LPVOID parameter);
	static DWORD WINAPI serverThreadProc(LPVOID parameter);
	static LRESULT CALLBACK videoWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	static void sdlAudioCallback(void* userdata, Uint8* stream, int len);
	bool isShuttingDown();
	double qpcToMs(LONGLONG ticks) const;

	// Render thread
	void renderThread();
	bool initRenderer();
	void shutdownRenderer();
	void loopEvents();
	void handleEvent(const SDL_Event& event);
	void applySessionState();
	void beginSession(const char* deviceName);
	void endSession();
	void applySenderPaused(bool paused);
	void applyReceiverSettings();
	void applyQualityPreset(int preset);
	void updateScreenSaver();
	void expirePinApproval();
	double refreshIntervalMs() const;
	bool isStagedFrameDue(const LARGE_INTEGER& now, double& waitMs);
	void renderFrame(bool uploadDue);
	bool uploadStagedFrame(LONGLONG& arrivalQpc);
	bool createVideoTexture(int width, int height);
	void destroyVideoTexture();
	void rearmStagedFrame();
	void uploadCleanFeedFrame();
	void samplePerformance();
	void updateStatsSnapshot();
	void resetSessionStatistics();
	void openPerfLog();
	void closePerfLog();
	void requestRedraw();
	void closeRemovedAudioDevice(SDL_AudioDeviceID device);
	void requestServerStart(bool pinEnabled, unsigned int displayWidth, unsigned int displayHeight, bool videoStreaming);
	void stopServerThread();
	void setServerName(const char* serverName);
	void getAdvertisedDisplaySize(const ApConfig& config, unsigned int& width, unsigned int& height);

	void calculateDisplayRect();  // Calculate fitted, zoomed display rect
	SDL_Rect calculateFittedVideoBounds() const;  // Visible video bounds at 1x, after rotation
	SDL_Rect calculateZoomedVideoBounds() const;  // Visible video bounds after zoom/pan
	SDL_Rect calculateScreenCastCaptureBounds(bool cropToVideo) const;
	void windowToRendererCoordinates(float windowX, float windowY, float& rendererX, float& rendererY) const;
	void applyWheelZoom(float wheelDelta, float mouseX, float mouseY);
	void applyDragPan(float deltaX, float deltaY);
	void stopPanning();
	void resetZoom();
	void resetGesture();
	bool isCursorOverView() const;

	// Server thread
	void serverThread();
	void startServer(const SServerRequest& request);
	void checkServerHealth();
	void performPinRevoke();
	bool generateSessionAirPlayPin();
	void setServerStatus(int state, int error);

	// PIN prompt (any thread)
	void cancelPinApproval(bool blockRequests);
	void allowPinRequests();
	bool isPinApprovalActive();
	void requestPinRevoke();

	// Staged frame; m_mutexVideo held
	bool allocateStagingBuffer(int width, int height);
	void freeStagingBuffer();

	// Audio; m_mutexAudioDevice held
	bool openAudioDevice(unsigned int sampleRate, unsigned int channels);
	void closeAudioDevice();
	SAudioFrame* resampleAudio(const SFgAudioFrame* data, int inSamples, int queueDepth);
	// Audio; no lock held
	void discardQueuedAudio(LONG epoch, bool newSession);
	void resetSenderVolume();

	ApCallbacks m_callbacks = {};
	HWND m_topLevel = NULL;
	HWND m_hwnd = NULL;                 // Child window owned by the render thread
	HANDLE m_renderThread = NULL;
	HANDLE m_renderReady = NULL;        // Signaled once initRenderer() has succeeded
	HANDLE m_renderWake = NULL;         // Ends the render thread's wait: new frame, new state or a UI command
	volatile LONG m_quitRequested = 0;
	volatile LONG m_shuttingDown = 0;   // Receiver callbacks do nothing once teardown starts
	volatile LONG m_redrawRequested = 0;

	HANDLE m_mutexConfig = NULL;
	ApConfig m_config = {};
	ApConfig m_frameConfig = {};        // Render thread copy of m_config for the current pass

	HANDLE m_mutexStats = NULL;
	ApStats m_stats = {};

	// SDL2 window, renderer, and textures (GPU-accelerated); render thread only
	SDL_Window* m_window = NULL;
	SDL_Renderer* m_renderer = NULL;
	char m_rendererName[32] = {};       // For diagnostics
	SDL_Texture* m_videoTexture = NULL; // IYUV streaming texture (GPU does colorspace + scaling)
	bool m_videoTextureHasFrame = false;  // Never draw an IYUV texture before its first successful upload
	ULONGLONG m_videoRetryTick = 0;     // No texture creation or upload is retried before this
	SDL_Rect m_displayRect = {};        // Where to display the video (centered with letterbox)
	volatile LONG m_rotationAngle = 0;  // Video rotation in degrees (0, 90, 180, 270), written by the UI thread
	LONG m_appliedRotation = 0;         // Rotation the current display rect was computed for
	float m_zoomLevel = 1.0f;           // View zoom: 1.0 = fit to window
	float m_zoomPanX = 0.0f;            // Normalized horizontal focal offset (-1.0 to 1.0)
	float m_zoomPanY = 0.0f;            // Normalized vertical focal offset (-1.0 to 1.0)
	bool m_bPanning = false;            // Left-button pan interaction is active
	bool m_bLeftButtonDown = false;     // Tracks a click through button-up
	bool m_bPanMoved = false;           // Movement exceeded the double-click drag threshold
	float m_panStartX = 0.0f;           // Pan/click start in renderer pixels
	float m_panStartY = 0.0f;
	float m_panLastX = 0.0f;            // Previous pan position in renderer pixels
	float m_panLastY = 0.0f;
	Uint8 m_leftClickCount = 0;         // Click count captured on button-down
	bool m_releasingCapture = false;    // The view gives up the mouse capture itself
	bool m_gestureCancelPending = false;  // The mouse capture was taken away mid-gesture
	volatile LONG m_zoomResetPending = 0;  // Resets rotation and zoom on the render thread
	volatile LONG m_capturePrivacyActive = 0;  // Clean feed shows black while set

	// Size of the video texture, which follows the staged frames
	int m_videoWidth = 0;
	int m_videoHeight = 0;

	// Child window dimensions
	int m_windowWidth = 0;
	int m_windowHeight = 0;

	// Session as the render thread has applied it. It follows the record the
	// network threads publish under m_mutexVideo.
	bool m_bConnected = false;
	bool m_senderPaused = false;
	LONG m_sessionSerial = 0;
	char m_connectedDeviceName[256] = {};
	bool m_videoShown = false;          // A frame was uploaded since the session began or resumed
	bool m_videoReadyPending = false;   // Announce the next uploaded frame (new session, resume or size)
	bool m_screenSaverDisabled = false;
	ULONGLONG m_connectionStartTick = 0;
	unsigned int m_perfLogSession = 0;

	// Session record, written by the network threads
	HANDLE m_mutexVideo = NULL;
	bool m_netConnected = false;        // Between connected() and disconnected()
	LONG m_netSessionSerial = 0;        // Counts connected()
	bool m_netVideoPaused = false;
	char m_netDeviceName[256] = {};
	volatile LONG m_badFrameLogged = 0; // An unusable frame is logged once per session

	// Staged frame: the latest decoded picture, tightly packed YUV 4:2:0.
	// outputVideo copies into it and the render thread uploads from it, each
	// holding m_mutexVideo for the whole copy.
	uint8_t* m_yuvPlane[3] = {};
	int m_yuvWidth = 0;
	int m_yuvHeight = 0;
	bool m_yuvHasFrame = false;         // The planes hold a complete frame of the open session
	volatile LONG m_yuvReady = 0;       // That frame has not been uploaded yet; changed under m_mutexVideo
	LONGLONG m_qpcFrameArrival = 0;     // QPC when the frame was staged; 0 once it has been uploaded
	LONGLONG m_qpcFrameLate = 0;        // A staged frame replaced from this QPC time on counts as dropped; 0 if any does

	// Video counters, written by outputVideo under m_mutexVideo
	unsigned long long m_totalFrames = 0;    // Frames received
	unsigned long long m_droppedFrames = 0;  // Frames replaced before the renderer got to them
	unsigned long long m_totalBytes = 0;     // H.264 payload bytes received

	// Render thread copies of the counters and what is derived from them
	unsigned long long m_statTotalFrames = 0;
	unsigned long long m_statDroppedFrames = 0;
	unsigned long long m_statTotalBytes = 0;
	unsigned long long m_lastSampleFrames = 0;
	unsigned long long m_lastSampleBytes = 0;
	float m_currentFPS = 0.0f;               // Frames received per second
	float m_currentBitrateMbps = 0.0f;
	float m_displayFPS = 0.0f;               // New frames uploaded to the GPU per second
	unsigned int m_displayFrameCount = 0;    // Uploads since the last sample
	float m_frameTimeMs = 0.0f;              // Render time per frame, averaged over the last second
	float m_latencyMs = 0.0f;                // Decode-to-display latency, averaged over the last second

	// Frame pacing (absorbs bursty TCP/WiFi delivery)
	int m_appliedQualityPreset = -1;
	double m_frameIntervalMs = 1000.0 / 60.0;  // Least time between two new frames; 0 shows every frame
	float m_targetFps = 60.0f;
	LARGE_INTEGER m_qpcLastNewFrame = {};    // QPC when the upload of the last frame began

	// Audio device, stream format and resampler; m_mutexAudioDevice
	HANDLE m_mutexAudioDevice = NULL;
	bool m_audioSessionOpen = false;         // Audio is only taken while a session is open
	LONG m_audioEpoch = 0;                   // Counts whatever makes queued audio stale: session, flush, new format
	SDL_AudioDeviceID m_audioDeviceID = 0;
	unsigned int m_streamSampleRate = 0;     // Format the device was opened for
	unsigned int m_audioChannels = 0;
	unsigned int m_deviceSampleRate = 0;     // Rate the device plays at
	bool m_needsResampling = false;
	double m_resamplePhase = 0.0;            // Position of the next output sample in the next packet; -1 is the last sample of the previous one
	Sint16 m_resampleLast[2] = {};           // That last sample, per channel
	double m_resampleCorrection = 0.0;       // Learned sender/device clock correction
	ULONGLONG m_audioOpenRetryTick = 0;      // The device is not reopened before this
	volatile LONG m_statAudioStreamRate = 0; // Copies of the two rates for the statistics
	volatile LONG m_statAudioDeviceRate = 0;

	// Audio queue; m_mutexAudio
	HANDLE m_mutexAudio = NULL;
	SAudioFrameQueue m_queueAudio;
	LONG m_audioQueueEpoch = 0;              // Epoch of the queued packets
	bool m_audioBuffering = true;            // Silence until the queue reaches the start threshold
	int m_audioUnderrunCount = 0;            // Times playback ran out of audio
	int m_audioDroppedFrames = 0;            // Packets dropped from a full queue
	float m_peakLevel = 0.0f;                // Peak level for UI display (0.0 to 1.0)

	static constexpr float AIRPLAY_MIN_DB = -30.0f;  // Bottom of the sender's volume slider
	volatile float m_senderGain = 1.0f;      // Amplitude from the sender's volume (0.0-1.0)
	volatile int m_localVolume = SDL_MIX_MAXVOLUME;  // Local volume from UI slider (0-128, SDL scale)
	volatile float m_deviceVolumeNormalized = 0.5f;  // Sender volume normalized to 0.0-1.0 for UI

	// A packet is 352 to 480 samples, 8 to 11 ms at 44.1 kHz.
	static const int AUDIO_BUFFER_SAMPLES = 1024;   // Device buffer, about 21 ms at 48 kHz
	static const int AUDIO_QUEUE_MAX_FRAMES = 20;   // Packets queued before the oldest is dropped (160 to 220 ms)
	static const int AUDIO_QUEUE_TARGET_FRAMES = 8; // Queue depth the resampler steers to (65 to 90 ms)
	static const int AUDIO_QUEUE_START_THRESHOLD = AUDIO_QUEUE_TARGET_FRAMES;
	// The correction below only applies while resampling, that is when the
	// stream and device rates differ; otherwise the queue is not steered.
	static constexpr double AUDIO_RESAMPLE_PROPORTIONAL_GAIN = 0.001; // 1000 ppm per packet of queue error
	static constexpr double AUDIO_RESAMPLE_INTEGRAL_GAIN = 0.0000005; // 0.5 ppm per packet of error, per packet
	static constexpr double AUDIO_RESAMPLE_MAX_CORRECTION = 0.005; // Never alter pitch by more than 0.5%

	// Performance CSV log (a row per rendered frame while connected)
	FILE* m_filePerfLog = NULL;
	LARGE_INTEGER m_qpcPerfLogStart = {};    // QPC at first logged frame (t=0 reference)

	CAirServer m_server;                // Server thread only
	char m_serverName[256] = {};        // Receiver name in use; empty for the host name
	CVideoStream m_videoStream;
	CCleanFeedOutput m_cleanFeed;       // Video-only surface for OBS/Display Capture
	char m_sessionAirPlayPin[5] = {};   // Temporary 4-digit PIN; never persisted

	// PIN prompt; m_mutexPinApproval
	HANDLE m_mutexPinApproval = NULL;
	HANDLE m_eventPinApproval = NULL;   // The current request was answered or ended
	LONG m_pinApprovalState = 0;
	LONG m_pinApprovalGeneration = 0;
	LONG m_pinAnnouncingGeneration = 0; // Request whose pinRequest callback has not returned yet
	bool m_pinRequestsBlocked = false;  // The receiver is stopping or restarting
	ULONGLONG m_pinShownTick = 0;       // When the PIN on screen was allowed
	ULONGLONG m_idleSince = GetTickCount64();  // Zero throughout a session

	// Receiver restart debounce. Name, PIN-policy and display changes restart
	// the service only after they settle, and never during an active session
	// or while a PIN prompt is up.
	char m_pendingServerName[256] = {};
	bool m_pendingPinEnabled = false;
	unsigned int m_pendingDisplayWidth = 0;
	unsigned int m_pendingDisplayHeight = 0;
	bool m_pendingVideoStreaming = false;
	ULONGLONG m_receiverSettingsChangeTick = 0;
	bool m_receiverSettingsPendingRestart = false;
	bool m_activePinEnabled = false;
	unsigned int m_activeDisplayWidth = 0;
	unsigned int m_activeDisplayHeight = 0;
	bool m_activeVideoStreaming = false;
	volatile LONG m_restartRequested = 0;
	ULONGLONG m_housekeepingTick = 0;   // Last pass that checked the receiver settings
	unsigned int m_monitorWidth = 0;    // Monitor size, refreshed about once a second
	unsigned int m_monitorHeight = 0;
	ULONGLONG m_monitorSizeTick = 0;

	// Receiver start/stop runs on its own thread (see serverThread).
	static const DWORD SERVER_STOP_TIMEOUT_MS = 5000;
	static const DWORD SERVER_RETRY_INTERVAL_MS = 10000;
	HANDLE m_serverThread = NULL;
	HANDLE m_serverWake = NULL;
	HANDLE m_mutexServer = NULL;
	SServerRequest m_serverRequest = {};
	bool m_serverStartRequested = false;
	bool m_serverStopRequested = false;
	bool m_serverStopTimedOut = false;
	bool m_disconnectRequested = false;
	bool m_pinRevokeRequested = false;
	HANDLE m_eventPinRevokeDone = NULL;  // Signaled while no PIN approval withdrawal is outstanding
	std::queue<std::string> m_remoteCommands;  // Guarded by m_mutexServer
	volatile LONG m_remoteControlAvailable = 0;
	volatile LONG m_serverStatus = 0;    // AP_SERVER_* in the low byte, AP_SERVER_ERROR_* above it
	ULONGLONG m_serverStartRequestTick = 0;  // Render thread only

	// Cursor auto-hide after inactivity
	ULONGLONG m_lastMouseMoveTime = 0;  // Time of last mouse movement
	bool m_bCursorHidden = false;       // Whether cursor is currently hidden
	SDL_Cursor* m_panCursor = NULL;     // Move cursor while an active drag owns the view
	static const DWORD CURSOR_HIDE_DELAY_MS = 5000;  // Hide after 5 seconds

	// Performance monitoring
	LARGE_INTEGER m_qpcFreq = {};              // QueryPerformanceCounter frequency
	LARGE_INTEGER m_qpcFrameStart = {};        // QPC at the start of the current pass
	static const int PERF_HISTORY = AP_HISTORY_SIZE;   // 30 seconds of history (1 sample/sec)
	float m_perfFps[PERF_HISTORY] = {};          // Source FPS history (avg per second)
	float m_perfDisplayFps[PERF_HISTORY] = {};   // Display FPS history (actual GPU uploads per second)
	float m_perfFrameTime[PERF_HISTORY] = {};    // Render frame time in ms (avg per second)
	float m_perfLatency[PERF_HISTORY] = {};      // Decode-to-display latency in ms (avg per second)
	float m_perfBitrate[PERF_HISTORY] = {};      // Bitrate in Mbps (per second)
	float m_perfAudioQueue[PERF_HISTORY] = {};   // Audio queue depth in packets (sampled per second)
	int m_perfIdx = 0;                           // Current write index in circular buffers

	// 1-second accumulators for perf graph sampling
	LARGE_INTEGER m_qpcPerfLastUpdate = {};  // QPC when last perf sample was written
	float m_perfAccumFrameTime = 0.0f;       // Accumulated frame times this second
	float m_perfAccumLatency = 0.0f;         // Accumulated latency this second
	int m_perfAccumLatencyCount = 0;         // Number of latency samples accumulated this second
	int m_perfAccumCount = 0;                // Number of frames rendered this second
};
